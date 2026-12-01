/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "default_parser.h"
#include "../version.h"
#include "utility/logger/logger.h"
#include "utility/logger/filestream_sink.h"
#include "cli.h"
#include "parser/cli_parser.h"
#include "cmds.h"
#include "os.h"
#include <CLI/CLI.hpp>
#include <algorithm>
#include <chrono>
#include <cmd_smi.h>
#include <frame_loop.h>
#include <cmd_dump.h>
#include <metrics_registry.h>
#include <version_report.h>
#include <array>
#include <charconv>
#include <exception>
#include "utility/compat/format.h"
#include <ios>
#include <optional>
#include <memory>
#include <ranges>
#include "terminal.h"
#include "utility/watchdog/watchdog.h"
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// ---- Implementation helpers -----------------------------------------------

namespace {

// Pre-extracted top-level arguments (stripped before CLI11 parsing).
struct PreArgs
{
	bool queryGpuFlag = false;
	std::string queryGpu;
	std::string deviceSpec;
	std::string displayType;
	// Which of --display / --metrics supplied displayType, so a rejection can name the flag the
	// user actually typed. Points at a FlagSpec::longName literal, or empty if neither was given.
	std::string_view displayFlag;
	std::string loopStr;
	std::string countStr;
	std::string logFilePath;
	bool loopInMs = false;
	bool showAll = false; // --all: keep idle runtime contexts in the default view's process table
};

// Declarative flag specification for pre-extraction.
struct FlagSpec
{
	std::string_view longName;	// "--flag"; equals form ("--flag=value") is derived at match time
	std::string_view shortFlag; // "-f" short alias, or empty to disable
	std::string *value;			// receives the extracted value (always non-null)
	std::optional<std::reference_wrapper<bool>> matchedFlag; // set to true when matched; nullopt = unused
	std::string_view defaultIfBare; // stored when flag has no trailing argument; empty = disallow bare
	// Receives longName when this flag matches, so aliases writing one `value` can be told apart.
	// Assigned on every match, so it always agrees with whichever flag wrote `value` last.
	std::string_view *matchedName = nullptr;
};

// Try to extract one flag from argv[i], advancing i if the value is space-separated.
bool tryExtractFlag(const FlagSpec &spec, std::string_view a, int &i, int argc, char **argv)
{
	// --flag=value inline form (equals sign immediately after the flag name)
	if (a.size() > spec.longName.size() && a.starts_with(spec.longName) && a[spec.longName.size()] == '=') {
		*spec.value = a.substr(spec.longName.size() + 1);
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	// -fVALUE or -f=VALUE short-flag inline form
	if (!spec.shortFlag.empty() && a.starts_with(spec.shortFlag) && a.size() > spec.shortFlag.size()) {
		auto val = a.substr(spec.shortFlag.size());
		if (val.starts_with('=')) {
			val.remove_prefix(1);
		}
		*spec.value = std::string{val};
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	// --flag value or -f value (space-separated next token), or bare --flag
	if (a == spec.longName || (!spec.shortFlag.empty() && a == spec.shortFlag)) {
		if (i + 1 < argc && (spec.defaultIfBare.empty() || argv[i + 1][0] != '-')) {
			*spec.value = argv[++i];
		} else if (!spec.defaultIfBare.empty()) {
			*spec.value = std::string{spec.defaultIfBare};
		} else {
			return false;
		}
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	return false;
}

// Scan argv and extract flags that CLI11 can't handle cleanly, returning the
// remaining arguments for CLI11 to parse.
//
// Pre-extraction is needed for:
//   - --loop-ms: multi-char short flag that CLI11 rejects
//   - --query-gpu: optional-value flag (bare --query-gpu + -d POWER is valid)
//   - top-level flags that share names with subcommand flags (--id, --display, --all, etc.)
//
// Only long-form options are supported in v2.0 (short aliases removed except -f).
std::pair<PreArgs, std::vector<std::string>> extractPreArgs(arg_struct *args)
{
	PreArgs pre;
	const auto flagSpecs = std::to_array<FlagSpec>({
		{.longName = "--id",
		 .shortFlag = "",
		 .value = &pre.deviceSpec,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--device",
		 .shortFlag = "",
		 .value = &pre.deviceSpec,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--display",
		 .shortFlag = "",
		 .value = &pre.displayType,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "",
		 .matchedName = &pre.displayFlag},
		{.longName = "--metrics",
		 .shortFlag = "",
		 .value = &pre.displayType,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "",
		 .matchedName = &pre.displayFlag},
		{.longName = "--loop-ms",
		 .shortFlag = "",
		 .value = &pre.loopStr,
		 .matchedFlag = std::ref(pre.loopInMs),
		 .defaultIfBare = ""},
		{.longName = "--loop",
		 .shortFlag = "",
		 .value = &pre.loopStr,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "1"},
		{.longName = "--count",
		 .shortFlag = "",
		 .value = &pre.countStr,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--file",
		 .shortFlag = "-f",
		 .value = &pre.logFilePath,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
	});

	std::vector<std::string> argvVec;
	constexpr std::string_view queryGpuEqPrefix = "--query-gpu=";
	for (int i = 1; i < args->argc; ++i) {
		const std::string_view a{args->argv[i]};
		if (a.starts_with(queryGpuEqPrefix)) {
			pre.queryGpuFlag = true;
			pre.queryGpu = std::string{a.substr(queryGpuEqPrefix.size())};
			continue;
		}
		if (a == "--query-gpu") {
			pre.queryGpuFlag = true;
			if (i + 1 < args->argc && args->argv[i + 1][0] != '-') {
				pre.queryGpu = args->argv[++i];
			}
			continue;
		}
		// After a subcommand name, --all belongs to that subcommand (ps --all).
		if (a == "--all" && std::ranges::none_of(argvVec, [](const std::string &s) { return !s.starts_with('-'); })) {
			pre.showAll = true;
			continue;
		}
		if (std::ranges::any_of(flagSpecs, [&](const FlagSpec &spec) {
				if (!tryExtractFlag(spec, a, i, args->argc, args->argv)) {
					return false;
				}
				if (spec.matchedName != nullptr) {
					*spec.matchedName = spec.longName;
				}
				return true;
			})) {
			continue;
		}
		argvVec.emplace_back(a);
	}
	return {pre, argvVec};
}

// Configure file logging from the given path. Noop if path is empty.
void configureFileLogging(const std::string &logFilePath)
{
	if (logFilePath.empty()) {
		return;
	}
	try {
		auto fileSink =
			std::make_shared<FileStreamSink>(logFilePath, FileStreamSinkConfig{.openMode = std::ios::trunc});
		Logger::instance().setSink(fileSink);
	} catch (const std::exception &) {
		PRINT("Warning: Failed to open log file '{}'", logFilePath);
	}
}

/**
 * @brief Describe a failure to parse the top-level options by the argument actually at fault.
 *
 * An unexpected argument keeps the "was not expected" wording and names the first one CLI11
 * rejected. When @p rejected starts with the "--" that ended the options, which CLI11 accepts,
 * the argument after that "--" is named. Any other failure, such as --format without its value,
 * gets CLI11's own text, which names the option.
 *
 * @param [in] error    What CLI::App::parse() threw.
 * @param [in] rejected The arguments CLI11 did not consume (CLI::App::remaining()), in command-line order,
 *                      including a "--" that ended the options.
 * @return The diagnostic, without a trailing newline.
 */
[[nodiscard]] std::string describeParseError(const CLI::ParseError &error, const std::vector<std::string> &rejected)
{
	if (dynamic_cast<const CLI::ExtrasError *>(&error) == nullptr || rejected.empty()) {
		return error.what();
	}
	// A leading "--" is the one that ended the options, which CLI11 accepts; what it rejected comes next.
	const std::string &first = (rejected.size() > 1 && rejected.front() == "--") ? rejected[1] : rejected.front();
	return xpum::compat::format("The following argument was not expected: '{}'.", first);
}

// Build a QueryFormat from pre-extracted arguments and the --format string.
QueryFormat buildQueryFormat(const PreArgs &pre, const std::string &formatStr)
{
	QueryFormat fmt{};
	for (const auto word : std::string_view{formatStr} | std::views::split(',')) {
		const std::string_view tok{word.begin(), word.end()};
		if (tok == "noheader") {
			fmt.noheader = true;
		}
		if (tok == "nounits" || tok == "nounit") {
			fmt.nounits = true;
		}
	}
	constexpr int msPerSecond = 1000;
	if (!pre.loopStr.empty()) {
		int intervalSec = 1;
		if (std::from_chars(pre.loopStr.data(), pre.loopStr.data() + pre.loopStr.size(), intervalSec).ec !=
				std::errc{} ||
			intervalSec <= 0) {
			intervalSec = 1;
		}
		fmt.loopMs = pre.loopInMs ? intervalSec : intervalSec * msPerSecond;
	}
	if (!pre.countStr.empty()) {
		int iterations = 0;
		if (std::from_chars(pre.countStr.data(), pre.countStr.data() + pre.countStr.size(), iterations).ec ==
			std::errc{}) {
			fmt.count = iterations;
		}
	}
	return fmt;
}

/**
 * @brief Run cmdSmi once or repeatedly at a fixed interval.
 *
 * When @p loopMs is zero, runs cmdSmi exactly once and returns its result
 * (@p count is ignored in single-shot mode).
 * When @p loopMs is positive, renders frames through runFrameLoop(), sleeping
 * @p loopMs milliseconds between frames, until a stop event arrives or
 * @p count frames have been produced.  With @p tty true, uses an alternate
 * screen buffer so each frame overwrites the previous cleanly; with @p tty
 * false, frames are appended without ANSI sequences.  The alternate screen is
 * always restored before returning, including on error and on a stop event.
 *
 * @param args   CLI arguments forwarded to cmdSmi.
 * @param loopMs Interval between frames in milliseconds; 0 = single-shot.
 * @param count  Maximum frames to produce; 0 = unlimited.  Ignored when
 *               @p loopMs is zero.
 * @param tty    True when stdout is an interactive terminal with ANSI support.
 * @param showAll  Keep idle runtime contexts in the process table (--all).
 *
 * @retval 0                          Success.
 * @retval ZE_RESULT_ERROR_DEVICE_LOST No GPU devices found.
 * @retval ZE_RESULT_ERROR_*          Propagated from cmdSmi.
 */
int runSmiWithLoop(arg_struct *args, int loopMs, int count, bool tty = true, bool showAll = false)
{
	cmdSmi smi;
	smi.showAll = showAll;
	if (loopMs <= 0) {
		return smi.run(args);
	}

	return runFrameLoop(
		[&smi, args] {
			auto [status, text] = smi.collectAndRender(args);
			return RenderedFrame{status, std::move(text)};
		},
		{.interval = std::chrono::milliseconds{loopMs}, .count = count, .tty = tty});
}

} // namespace

// ---- DefaultParser ----------------------------------------------------------

std::string_view DefaultParser::progName() { return "xpu-smi"; }

void DefaultParser::printBanner()
{
	const std::string shortVersion = xpum::compat::format("v{}.{}", MAJOR, MINOR);
	PRINT("Intel XPU System Management Interface -- {}\n", shortVersion.c_str());
	PRINT("Intel XPU System Management Interface provides the Intel data center GPU model."
		  " It can also be used to update the firmware.\n");
	PRINT("Intel XPU System Management Interface is based on Intel oneAPI Level Zero.\n");
	PRINT("Before using Intel XPU System Management Interface, the GPU driver and Intel "
		  "oneAPI Level Zero should be correctly installed.\n\n");
}

std::vector<function_entry> DefaultParser::commandTable() { return defaultCommandTable(); }

void DefaultParser::printExtraOptions()
{
	PRINT("  --list-gpus                 Print a list of GPUs and exit\n");
	PRINT("  --query-gpu=<fields>        Single-shot query of per-GPU metrics (comma-separated field names)\n");
	PRINT("                              Example: --query-gpu=temperature.gpu,power.draw --id=0\n");
	PRINT("  --id=<n>                    Select GPU by index or PCI BDF\n");
	PRINT("  --display=TYPE[,TYPE]       Query whole metric sections, or individual fields:\n");
	// Generated from the registry's GROUP_TABLE rather than written out here, so this can
	// never again advertise a section that --display does not actually accept (XPUM-1480).
	// The width leaves the wrapped lines inside the 30-column gutter used above, whose
	// widest existing description is 66 columns.
	for (const auto &line : metrics::formatSectionNames(metrics::SECTION_LIST_HELP_WIDTH)) {
		PRINT("                              {}\n", line.c_str());
	}
	PRINT("  --loop[=<sec>]              Repeat query every <sec> seconds (default: 1)\n");
	PRINT("  --loop-ms=<ms>              Repeat query every <ms> milliseconds\n");
	PRINT("  --count=<n>                 Number of loop iterations (default: infinite)\n");
	PRINT("  --all                       Also list idle runtime contexts a multi-GPU process holds on\n");
	PRINT("                              GPUs it is not using (default view only)\n");
	PRINT("  --format=csv[,noheader][,nounits]  Output format for --query-gpu\n");
	PRINT("  -f,--file=<path>            Log output to file instead of stdout\n");
	PRINT("  -v,--version                Build provenance and runtime versions\n");
	PRINT("  --timeout=<sec>             Abort with exit code 124 after <sec> seconds without progress\n");
	PRINT("                              (default: 60, plus 5 per GPU on Linux; 0 = off;\n");
	PRINT("                              any command, any position)\n");
	PRINT("\nEnvironment:\n");
	PRINT("  XPU_SMI_DISABLE_ZEINIT=true Never initialize the engines of the Level Zero compute runtime\n");
	PRINT("                              (zeInit), which opens a context on every GPU. Commands that\n");
	PRINT("                              need it for a value initialize it with no engines and submit no work\n");
}

namespace {

/// The default view's ECC column falls back to the core ECC flag, which needs no engine.
constexpr CommandPlan DEFAULT_VIEW_PLAN{.servedWithoutEngines = true};

} // namespace

std::optional<int> DefaultParser::handleTopLevel(arg_struct *args, const std::vector<std::unique_ptr<cmds>> &cmdList)
{
	if (args->argc == 1) {
		return runPlanned(args, progName(), DEFAULT_VIEW_PLAN, [&] { return runSmiWithLoop(args, 0, 0); });
	}

	if (!STRCASECMP(args->argv[1], "help")) {
		if (args->argc > 2) {
			PRINT("The following argument was not expected: '{}'.\n", args->argv[2]);
			printFullHelp(*this, cmdList);
			return 1;
		}
		printFullHelp(*this, cmdList);
		return 0;
	}

	if (args->argv[1][0] != '-') {
		return std::nullopt; // subcommand name — fall through to dispatch
	}

	// Top-level flags (-h/--help, -v/--version, --list-gpus, --query-gpu, ...).
	CLI::App topApp{"", std::string{DefaultParser::progName()}};
	topApp.set_help_flag("-h,--help", "Print this help message and exit");

	bool versionFlag = false;
	bool listGpusFlag = false;
	std::string formatStr;
	topApp.add_flag("-v,--version", versionFlag, "Display version information and exit");
	topApp.add_flag("--list-gpus", listGpusFlag, "Print a list of GPUs and exit");
	// An empty value ("--format ''") is as missing as in "--format=", so it fails with the same message.
	topApp.add_option("--format", formatStr, "Output format: csv[,noheader][,nounits]")
		->check([](const std::string &value) {
			return value.empty() ? std::string{"1 required TEXT missing"} : std::string{};
		});

	auto [pre, argvVec] = extractPreArgs(args);
	configureFileLogging(pre.logFilePath);

	// CLI11 consumes this vector from the back, so hand it over reversed. In typed order,
	// "--format csv" reaches "csv" before "--format" and fails to parse (XPUM-1626).
	std::ranges::reverse(argvVec);
	try {
		topApp.parse(argvVec);
	} catch (const CLI::CallForHelp &) {
		if (pre.queryGpuFlag) {
			cmdDump::printQueryHelp();
		} else {
			printFullHelp(*this, cmdList);
		}
		return 0;
	} catch (const CLI::ParseError &e) {
		// If argvVec is not empty, it contains unparsed tokens for a subcommand.
		if (!argvVec.empty()) {
			// Rebuild args->argv/argc so subcommand dispatch sees the stripped tokens.
			// Storage is kept alive in ownedArgv_ (a member of DefaultParser) which
			// outlives the entire runCli() call, so args->argv remains valid until
			// the subcommand's run() returns.
			ownedArgv_.args.clear();
			ownedArgv_.argv.clear();
			ownedArgv_.args.emplace_back(args->argv[0]);
			for (const auto &s : argvVec) {
				ownedArgv_.args.emplace_back(s);
			}
			for (auto &s : ownedArgv_.args) {
				ownedArgv_.argv.push_back(s.data());
			}
			args->argv = ownedArgv_.argv.data();
			args->argc = static_cast<int>(ownedArgv_.argv.size());
			return std::nullopt;
		}
		PRINT("{}\n", describeParseError(e, topApp.remaining()));
		printFullHelp(*this, cmdList);
		return 1;
	}

	if (versionFlag) {
		// Host half first: it needs no driver, so it still prints if sysman init fails
		// or crashes, which is exactly when -v is most likely to be run.
		VersionReport report = collectHostVersionReport();
		PRINT("{}", formatHostVersionReport(report));
		// The loader reports no component versions until zesInit has run. A failed
		// init shortens the report rather than failing it.
		if (!requireDriver(args, DriverMode::SysmanOnly).has_value()) {
			addDriverVersionInfo(report, args->sm);
		}
		PRINT("{}", formatDriverVersionReport(report));
		return 0;
	}
	if (listGpusFlag) {
		return runPlanned(args, "--list-gpus", CommandPlan{}, [&] { return cmdDump::listGpus(args); });
	}
	if (pre.queryGpuFlag || !pre.displayType.empty()) {
		// Bare --query-gpu with no fields: show available fields
		if (pre.queryGpuFlag && pre.queryGpu.empty() && pre.displayType.empty()) {
			cmdDump::printQueryHelp();
			return 0;
		}
		// If only --display was given (no --query-gpu), treat the display type as the
		// metric group selector — equivalent to --query-gpu=<displayType>.
		const bool fromDisplay = pre.queryGpu.empty();
		const std::string &effectiveQuery = fromDisplay ? pre.displayType : pre.queryGpu;
		// --metrics is an alias for --display, so pick the selector by the flag that was actually
		// typed; otherwise a rejected --metrics value would be blamed on --display (XPUM-1480).
		QuerySelector selector = QuerySelector::QueryGpu;
		if (fromDisplay) {
			selector = pre.displayFlag == "--metrics" ? QuerySelector::Metrics : QuerySelector::Display;
		}
		const std::string_view queryFlag = fromDisplay ? pre.displayFlag : std::string_view{"--query-gpu"};
		return runPlanned(args, queryFlag, cmdDump::queryPlan(effectiveQuery), [&] {
			return cmdDump::runQuery(effectiveQuery, pre.deviceSpec, args, buildQueryFormat(pre, formatStr), selector);
		});
	}

	// Checked before the remaining tokens: a trailing "--" ends the options, but CLI11 hands it
	// back, so "xpu-smi --format=csv --" would otherwise go on to subcommand dispatch.
	if (!formatStr.empty()) {
		ERR("--format is not supported without a subcommand; did you mean 'xpu-smi dump --format {}'?\n", formatStr);
		return 1;
	}
	// If no subcommand tokens remain, run the default smi view (possibly looped).
	// Otherwise fall through to subcommand dispatch (e.g., xpu-smi -f file.txt dump help).
	if (argvVec.empty()) {
		const auto fmt = buildQueryFormat(pre, formatStr);
		const int loopMs = (fmt.count > 0 && fmt.loopMs <= 0) ? 1000 : fmt.loopMs;
		return runPlanned(args, progName(), DEFAULT_VIEW_PLAN, [&] {
			return runSmiWithLoop(args, loopMs, fmt.count, stdoutIsTerminal() && pre.logFilePath.empty(), pre.showAll);
		});
	}
	return std::nullopt;
}
