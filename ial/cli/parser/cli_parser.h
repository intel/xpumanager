/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef _CLI_PARSER_H
#define _CLI_PARSER_H

#include "../cli.h"
#include "absent.h"
#include <dynload.h>
#include <debug.h>
#include <algorithm>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Forward-declare shared utilities defined in cli.cpp.
void printSubCommands(const std::vector<std::unique_ptr<cmds>> &cmdList);
std::vector<function_entry> defaultCommandTable();
[[nodiscard]] std::optional<int> requireDriver(arg_struct *arg, DriverMode mode, bool recoverable = false);

template <typename T> std::unique_ptr<cmds> createInstance() { return std::make_unique<T>(); }

/**
 * @brief Runs @p body once @p plan is admitted for the user and its driver is up.
 *
 * The one path every invocation takes, subcommand or top-level form. A missing
 * required capability is refused before any driver call. The compute runtime
 * (zeInit) is not initialized when DISABLE_ZE_ENV turns it off. Each skipped
 * optional feature, and a plan the missing option cut short, gets one notice
 * after @p body has printed its output and restored the normal screen.
 *
 * @param[in,out] args     Receives the driver. The privileges in effect come from runAccess().
 * @param[in]     command  Name used in diagnostics, e.g. "vgpu" or "--query-gpu".
 * @param[in]     plan     What the invocation needs.
 * @param[in]     body     Runs the command.
 * @param[in]     recoverable  Whether @p body can still act when the driver fails to initialize.
 *
 * @retval 1       A required capability is missing; the error has been printed.
 * @retval -1      The driver failed to initialize.
 * @retval body()  Otherwise.
 */
template <std::invocable Body>
[[nodiscard]] int runPlanned(arg_struct *args, std::string_view command, const CommandPlan &plan, Body &&body,
							 bool recoverable = false)
{
	const RunAccess &access = runAccess();
	const DriverMode ceiling = access.zeInitAllowed ? DriverMode::Full : DriverMode::SysmanOnly;
	// Where the OS cannot read the UMD version from the driver library, only zeInit reports it.
	CommandPlan effective = plan;
	if (!loadedGpuDriverVersionSupported() && effective.driver == DriverMode::SysmanOnly) {
		effective.driver = DriverMode::Full;
	}
	const Resolution admitted = resolve(effective, access.held, ceiling);
	if (!admitted.permitted()) {
		ERR("{} requires {}. Re-run with sudo.\n", command, describeAll(admitted.missing));
		return 1;
	}
	if (auto rc = requireDriver(args, admitted.driver, recoverable); rc.has_value()) {
		return *rc;
	}
	const int rc = std::invoke(std::forward<Body>(body));
	// A command that failed has already said why; what it would have left out is beside the point.
	if (rc != 0) {
		return rc;
	}
	for (const OptionalFeature &f : admitted.skipped | std::views::filter(&OptionalFeature::announce)) {
		const bool alsoZeInit = f.driver > ceiling;
		INFO("{}: {} omitted: needs {}. Re-run with sudo{}{} for the full output.\n", command, f.name,
			 describeAll(f.capability), alsoZeInit ? " and without " : "",
			 alsoZeInit ? DISABLE_ZE_ENV : std::string_view{});
	}
	for (const OptionalFeature &f : admitted.withheld) {
		INFO("{}: {} omitted: {} is set.\n", command, f.name, DISABLE_ZE_ENV);
	}
	if (admitted.baselineWithheld) {
		INFO("{}: {} is set, so values that need the compute runtime read \"N/A ({})\".\n", command, DISABLE_ZE_ENV,
			 NEEDS_ZEINIT);
	}
	return rc;
}

// ---- CliParser concept --------------------------------------------------
// Defines the minimal interface each CLI parser variant must satisfy.
// Parsers are independent types — no inheritance required.
//
// Prefer concepts over CRTP here: parsers are open/independent structs;
// the interface is visible in one place; misimplementations produce clean
// static_assert messages rather than deep template instantiation noise.
template <typename P>
concept CliParser = requires(P &parser, arg_struct *args, const std::vector<std::unique_ptr<cmds>> &cmdList) {
	// Display name forwarded to the global progName (used by command help text)
	{ parser.progName() } -> std::convertible_to<std::string_view>;
	// Banner paragraph printed at the top of full --help output
	{ parser.printBanner() } -> std::same_as<void>;
	// Ordered list of commands this parser exposes (may differ per parser)
	{ parser.commandTable() } -> std::same_as<std::vector<function_entry>>;
	// Handle args that are not subcommand names (-h, --help, -v, "help", no-arg default).
	// Returns exit code if the argument was consumed; std::nullopt to fall through to dispatch.
	{ parser.handleTopLevel(args, cmdList) } -> std::same_as<std::optional<int>>;
	// Extra option lines appended to the Options section of full help output.
	{ parser.printExtraOptions() } -> std::same_as<void>;
};

// ---- Shared: build cmdList + dispatchMap --------------------------------
template <CliParser P> auto buildDispatch(P &parser, OSTYPE currentOS)
{
	std::vector<std::unique_ptr<cmds>> cmdList;
	std::unordered_map<std::string_view, cmds *> dispatchMap;
	const auto table = parser.commandTable();
	dispatchMap.reserve(table.size() * 2);

	for (const auto &entry : table) {
		if (entry.osType == OSTYPE::BOTH || entry.osType == currentOS) {
			auto cmd = entry.createFunc();
			dispatchMap.emplace(cmd->getName(), cmd.get());
			cmdList.push_back(std::move(cmd));
		}
	}
	return std::pair{std::move(cmdList), std::move(dispatchMap)};
}

// ---- Shared: full help output -------------------------------------------
// Called by handleTopLevel implementations and by runCli on unknown subcommands.
template <CliParser P> void printFullHelp(P &parser, const std::vector<std::unique_ptr<cmds>> &cmdList)
{
	parser.printBanner();
	PRINT("Supported devices:\n");
	PRINT(" - Intel Arc B series GPU\n\n");

	const std::string name{parser.progName()};
	PRINT("Usage: {} [Options]\n", name);
	PRINT("  {} -v\n", name);
	PRINT("  {} -h\n", name);
	PRINT("  {} help\n", name);
	PRINT("  {} discovery\n\n", name);

	PRINT("Options:\n");
	PRINT("  -h,--help                   Print this help message and exit\n");
	parser.printExtraOptions();
	PRINT("\n");

	PRINT("Subcommands:\n");
	printSubCommands(cmdList);
}

// ---- Shared: full dispatch loop -----------------------------------------
// All parser variants share this loop. The only runtime variation is in
// handleTopLevel() and commandTable(), which each parser implements itself.
template <CliParser P> int runCli(P &parser, arg_struct *args, OSTYPE currentOS)
{
	// Keep the global in sync so command help text uses the right name.
	progName = std::string{parser.progName()};

	auto [cmdList, dispatchMap] = buildDispatch(parser, currentOS);

	// Let the parser handle flags, "help" keyword, and no-arg default.
	if (auto rc = parser.handleTopLevel(args, cmdList); rc.has_value()) {
		return *rc;
	}

	// Normalize to lowercase; alias keys are stored lowercase.
	std::string subcmd{args->argv[1]};
	std::ranges::transform(subcmd, subcmd.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	if (auto match = dispatchMap.find(subcmd); match != dispatchMap.end()) {
		cmds &cmd = *match->second;
		// A known subcommand ran but failed: rc 1 (runtime/command error).
		const auto cmdArgs = subcommandArgs(*args);
		return runPlanned(
			args, cmd.getName(), cmd.plan(cmdArgs), [&] { return (cmd.run(args) != 0) ? 1 : 0; },
			cmd.recoversWithoutDriver(cmdArgs));
	}

	// Unknown subcommand — emit a clear diagnostic, then show the full help so
	// removed or mistyped subcommands fail loudly with a non-zero exit code
	// instead of silently printing help with a success-ish exit code.
	//
	// This uses PRINT (stdout), not ERR (stderr), on purpose: the diagnostic is
	// printed immediately above the full usage help, which is user-facing stdout
	// output, so the two belong on the same stream.
	//
	// rc 2 (not 1) distinguishes a *usage* error — the input was never a valid
	// command — from rc 1 above, where a valid command ran and failed. This
	// matches the conventional shell meaning of exit code 2 (misuse / bad
	// invocation, as used by CLI11, argparse, getopt) and lets scripts tell the
	// two apart.
	PRINT("'{}' is not a valid subcommand.\n\n", subcmd);
	printFullHelp(parser, cmdList);
	return 2;
}

#endif // _CLI_PARSER_H
