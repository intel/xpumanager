/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_dump.h"
#include "printer.h"
#include "cmds.h"
#include "utility/logger/logger.h"
#include "device.h"
#include "metrics_registry.h"
#include "table_builder.h"
#include "ze_api.h"
#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include "utility/compat/format.h"
#include <functional>
#include <ios>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <variant>
#include <utility>
#include <vector>
#include "utility/watchdog/watchdog.h"

namespace {

// Parsing utilities

/**
 * @brief Parse an integer from a string_view using std::from_chars.
 *
 * @tparam T      Integral type to parse into.
 * @param[in] str Input string; must consist solely of the integer representation
 *                with no leading or trailing whitespace.
 * @retval std::optional<T>  The parsed value on success.
 * @retval std::nullopt      When the string is not a valid integer or contains
 *         unconsumed trailing characters after the number.
 */
template <typename T> [[nodiscard]] std::optional<T> parseInteger(std::string_view str) noexcept
{
	T value{};
	const auto result = std::from_chars(str.data(), str.data() + str.size(), value);
	if (result.ec == std::errc{} && result.ptr == str.data() + str.size()) {
		return value;
	}
	return std::nullopt;
}

/**
 * @brief Extract a named flag and its value from an argv span in a single pass.
 *
 * Supports two syntactic forms:
 *  - @c "--flag=value" / @c "-flag=value"  (equals-delimited)
 *  - @c "--flag value" / @c "-flag value"  (space-separated)
 *
 * @param[in] argv       Span of raw argv pointers (not including @c argv[0]).
 * @param[in] flagShort  Short form of the flag (e.g. @c "-lms"); pass an empty
 *                       string_view to ignore the short form.
 * @param[in] flagLong   Long form of the flag (e.g. @c "--loop-ms"); pass an empty
 *                       string_view to ignore the long form.
 * @return A pair where:
 *   - @c first:  The remaining argument strings with the matched flag and its value removed.
 *   - @c second: The flag's value if found; std::nullopt otherwise.
 */
[[nodiscard]] std::pair<std::vector<std::string>, std::optional<std::string>>
filterArgvAndExtract(std::span<char *const> argv, std::string_view flagShort, std::string_view flagLong)
{
	std::vector<std::string> result;
	std::optional<std::string> extracted;

	for (std::size_t i = 0; i < argv.size(); ++i) {
		const std::string_view arg{argv[i]};
		bool skip = false;

		// Check --flag=value or -flag=value
		for (const auto flag : {flagLong, flagShort}) {
			if (!flag.empty() && arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=') {
				extracted = std::string{arg.substr(flag.size() + 1)};
				skip = true;
				break;
			}
		}
		if (skip) {
			continue;
		}

		// Check --flag value or -flag value (space-separated)
		if (arg == flagLong || arg == flagShort) {
			if (i + 1 < argv.size()) {
				extracted = std::string{argv[++i]};
			}
			continue;
		}

		result.emplace_back(arg);
	}

	return {result, extracted};
}

/**
 * @brief Map from legacy numeric metric ID to canonical registry field name.
 *
 * Preserved for backward compatibility so that @c "dump -m 0,1,2" continues to work.
 * Unsupported legacy IDs (21, 27, 28) are absent from the map and produce an error log
 * entry in translateMetricQuery().
 */
const std::unordered_map<int, std::string_view> LEGACY_METRIC_NAMES = {
	{0, "utilization.gpu"},					// GPU Utilization (%)
	{1, "power.draw"},						// GPU Power (W)
	{2, "clocks.current.graphics"},			// GPU Frequency (MHz)
	{3, "temperature.gpu"},					// GPU Core Temperature (C)
	{4, "temperature.memory"},				// GPU Memory Temperature (C)
	{5, "utilization.memory"},				// GPU Memory Utilization (%)
	{6, "memory.read.bandwidth"},			// GPU Memory Read (kB/s)
	{7, "memory.write.bandwidth"},			// GPU Memory Write (kB/s)
	{8, "energy.consumed"},					// GPU Energy Consumed (J)
	{9, "eu.active"},						// EU Array Active (%)
	{10, "eu.stall"},						// EU Array Stall (%)
	{11, "eu.idle"},						// EU Array Idle (%)
	{12, "ras.reset"},						// Reset Counter
	{13, "ras.programming.errors"},			// Programming Errors
	{14, "ras.driver.errors"},				// Driver Errors
	{15, "ras.cache.errors.correctable"},	// Cache Errors Correctable
	{16, "ras.cache.errors.uncorrectable"}, // Cache Errors Uncorrectable
	{17, "memory.bandwidth.utilization"},	// Memory Bandwidth Utilization (%)
	{18, "memory.used"},					// Memory Used (MiB)
	{19, "pcie.rx.throughput.kbs"},			// PCIe Read (kB/s)
	{20, "pcie.tx.throughput.kbs"},			// PCIe Write (kB/s)
	// 21: Xe Link Throughput -- not supported
	{22, "utilization.compute"}, // Compute Engine Utilization (%)
	{23, "utilization.render"},	 // Render Engine Utilization (%)
	{24, "utilization.media"},	 // Media Decoder Engine Utilization (%)
	{25, "utilization.media"},	 // Media Encoder Engine Utilization (%)
	{26, "utilization.copy"},	 // Copy Engine Utilization (%)
	// 27: Media Enhancement Engine -- not supported
	// 28: 3D Engine Utilization -- not supported
	{29, "ras.non_compute.errors.correctable"},	  // Memory Errors Correctable
	{30, "ras.non_compute.errors.uncorrectable"}, // Memory Errors Uncorrectable
	{31, "utilization.compute"},				  // Compute Engine Group Utilization (%)
	{32, "utilization.render"},					  // Render Engine Group Utilization (%)
	{33, "utilization.media"},					  // Media Engine Group Utilization (%)
	{34, "utilization.copy"},					  // Copy Engine Group Utilization (%)
	{35, "clocks.throttle.reason"},				  // Throttle Reason
	{36, "clocks.current.media"},				  // Media Engine Frequency (MHz)
	{37, "clocks.current.memory"},				  // Memory Engine Frequency (MHz)
	{38, "clocks.current.memory.voltage"},		  // Memory Voltage (V)
	{39, "temperature.composite"},				  // GPU Composite Temperature (C)
};

/// A --metrics value with legacy numeric IDs replaced by field names.
struct TranslatedQuery
{
	std::string query;			  ///< For metrics::resolveQuery()
	std::vector<int> unsupported; ///< Legacy IDs with no field, dropped from @c query
};

/**
 * @brief Translate a user-supplied metric query string into canonical registry field names.
 *
 * The input is a comma-separated list of tokens, each of which may be:
 *  - A legacy numeric ID (0–39): mapped via LEGACY_METRIC_NAMES.
 *  - Any other token: passed through unchanged for metrics::resolveQuery() to handle
 *    (group names, single- and multi-character shortcuts via parseGroupMask).
 *
 * Single/multi-character shortcuts follow the registry's GROUP_TABLE:
 *  @c p = POWER+TEMPERATURE, @c u = UTILIZATION, @c t = PCI, etc.
 *
 * Unsupported legacy IDs are dropped and returned for the caller to report.
 *
 * @param[in] query  Comma-separated metric query string supplied by the user.
 * @return           The translated query, suitable for metrics::resolveQuery() and empty if
 *                   every token was dropped, plus the unsupported legacy IDs.
 */
TranslatedQuery translateMetricQuery(const std::string &query)
{
	TranslatedQuery result;
	for (auto &&rng : std::string_view{query} | std::views::split(',')) {
		std::string_view sv{rng.begin(), rng.end()};
		const auto b = sv.find_first_not_of(" \t");
		if (b == std::string_view::npos) {
			continue;
		}
		sv = sv.substr(b, sv.find_last_not_of(" \t") - b + 1);

		std::string token;
		if (const auto n = parseInteger<int>(sv); n.has_value()) {
			const auto it = LEGACY_METRIC_NAMES.find(*n);
			if (it == LEGACY_METRIC_NAMES.end()) {
				result.unsupported.push_back(*n);
				continue;
			}
			token = it->second;
		} else {
			token = std::string{sv}; // group names, shortcuts, and multi-char combos handled by resolveQuery
		}

		if (!result.query.empty()) {
			result.query += ',';
		}
		result.query += token;
	}
	return result;
}

// Target terminal width used for all help-text line wrapping.
constexpr int FIELD_HELP_TARGET_WIDTH = 120;

std::vector<std::string> buildGroupAliasLines()
{
	constexpr std::string_view LABEL_GROUP = "Group:";
	constexpr std::string_view LABEL_ALIAS = "Alias:";
	constexpr std::size_t LABEL_GAP = 2; // spaces between label and first column
	constexpr std::size_t COL_GAP = 2;	 // spaces between group columns
	constexpr std::size_t MAX_LINE = static_cast<std::size_t>(FIELD_HELP_TARGET_WIDTH - static_cast<int>(SUB_HEADING));

	using Entry = std::pair<std::string_view, std::string_view>;
	std::vector<Entry> groups;
	for (const auto &e : metrics::detail::GROUP_TABLE) {
		if (e.group != metrics::MetricGroup::IDENTITY) {
			groups.emplace_back(e.name, e.shortcut);
		}
	}

	// Per-group column width: aligned to the wider of name and alias.
	std::vector<std::size_t> colWidths;
	colWidths.reserve(groups.size());
	for (const auto &[name, alias] : groups) {
		colWidths.push_back(std::max(name.size(), alias.size()));
	}

	// Greedily pack groups into sections that each fit within MAX_LINE chars.
	std::vector<std::string> lines;
	std::size_t start = 0;
	while (start < groups.size()) {
		std::size_t lineWidth = LABEL_GROUP.size() + LABEL_GAP;
		std::size_t end = start;
		while (end < groups.size()) {
			std::size_t needed = colWidths[end] + (end > start ? COL_GAP : std::size_t{0});
			if (lineWidth + needed > MAX_LINE)
				break;
			lineWidth += needed;
			++end;
		}
		if (end == start)
			++end; // always include at least one column

		std::string groupLine{LABEL_GROUP};
		std::string aliasLine{LABEL_ALIAS};
		groupLine.append(LABEL_GAP, ' ');
		aliasLine.append(LABEL_GAP, ' ');

		for (std::size_t i = start; i < end; ++i) {
			if (i > start) {
				groupLine.append(COL_GAP, ' ');
				aliasLine.append(COL_GAP, ' ');
			}
			groupLine += xpum::compat::format("{:<{}}", groups[i].first, colWidths[i]);
			aliasLine += xpum::compat::format("{:<{}}", groups[i].second, colWidths[i]);
		}

		lines.push_back(std::move(groupLine));
		lines.push_back(std::move(aliasLine));
		start = end;
	}

	return lines;
}

/**
 * @brief Parsed command-line options for the @c dump / @c dmon command.
 *
 * All @c std::optional fields are absent (@c std::nullopt) when the corresponding
 * flag was not supplied on the command line.
 */
struct DumpOpts
{
	bool json = false;
	bool date = false;
	bool csvFormat = false; /**< --format=csv: force CSV output even on a TTY */
	bool noheader = false;	/**< --format=...,noheader: suppress the header row */
	bool nounits = false;	/**< --format=...,nounits: strip unit suffixes from column headers */
	std::string device;
	std::optional<std::string> metrics;
	std::optional<std::string> file;
	std::optional<std::string> time;
	std::optional<std::string> interval;
	std::optional<std::string> number;
};

/**
 * @brief Resolved sampling-timing parameters produced by parseSamplingTiming().
 *
 * Fields with a sentinel value of @c -1 indicate "unlimited / not specified".
 */
struct SamplingTiming
{
	std::chrono::milliseconds interval{DEFAULT_INTERVAL};
	int64_t totalTimeSeconds = -1; // -1 = unlimited
	int iterations = -1;		   // -1 = unlimited
};

/**
 * @brief Translate and resolve a --metrics argument.
 *
 * Accepts group names, single/multi-character shortcuts, individual dot-notation field names,
 * and legacy numeric IDs. Delegates to translateMetricQuery() then metrics::resolveQuery().
 *
 * @pre   @p metricsArg must not be empty.
 * @param[in] metricsArg  Raw value of the --metrics option.
 * @return  Non-owning pointers to the resolved QueryMetric descriptors, in query order.
 *          Returns an empty vector on any resolution failure (error already logged).
 */
std::vector<const metrics::QueryMetric *> resolveMetricsArg(const std::string &metricsArg)
{
	const auto [translated, unsupported] = translateMetricQuery(metricsArg);
	for (const int id : unsupported) {
		ERR("Legacy metric {} is not supported; skipping.\n", id);
	}
	if (translated.empty()) {
		return {};
	}
	auto fields = metrics::resolveQuery(translated);
	if (fields.empty()) {
		ERR("No valid metrics matched: '{}'\n", metricsArg.c_str());
		ERR("Use group names ('POWER', 'pu'), field names ('temperature.gpu'), or legacy IDs. Run with --help for "
			"details.\n");
	}
	return fields;
}

/**
 * @brief Parse and validate the sampling-timing options from DumpOpts.
 *
 * Validation rules applied in order:
 *  - @c --number: positive integer.
 *  - @c --interval: positive integer, at most MAX_INTERVAL seconds.
 *  - @c --loop-ms (@p loopMs): positive integer in ms; overrides @c --interval when present.
 *  - @c --time: total wall-clock duration in seconds; may not be combined with @c --number.
 *
 * @param[in] opts    Fully-parsed DumpOpts from parseDumpCLI().
 * @param[in] loopMs  Optional value of the @c --loop-ms flag, pre-extracted
 *                    by filterArgvAndExtract() before CLI11 parsing.
 * @retval std::optional<SamplingTiming>  Populated timing struct on success.
 * @retval std::nullopt  If any validation error is detected (error already logged).
 */
std::optional<SamplingTiming> parseSamplingTiming(const DumpOpts &opts, const std::optional<std::string> &loopMs)
{
	SamplingTiming t;
	if (opts.number.has_value()) {
		if (const auto n = parseInteger<int>(*opts.number); n && *n > 0) {
			t.iterations = *n;
		} else {
			ERR("Invalid value for --number: '{}'", opts.number->c_str());
			return std::nullopt;
		}
	}

	if (opts.interval.has_value()) {
		if (const auto sec = parseInteger<int>(*opts.interval);
			sec && *sec > 0 && std::chrono::seconds{*sec} <= MAX_INTERVAL) {
			t.interval = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds{*sec});
		} else {
			ERR("Invalid value for --interval: '{}'", opts.interval->c_str());
			return std::nullopt;
		}
	}

	if (loopMs.has_value()) {
		if (const auto ms = parseInteger<int>(*loopMs); ms && *ms > 0) {
			t.interval = std::chrono::milliseconds{*ms};
		} else {
			ERR("Invalid value for --loop-ms: '{}'", *loopMs);
			return std::nullopt;
		}
	}

	if (opts.time.has_value()) {
		if (opts.number.has_value()) {
			ERR("--time and --number cannot be used together.\n");
			return std::nullopt;
		}
		if (const auto parsed = parseInteger<int64_t>(*opts.time);
			parsed && *parsed >= 1 && *parsed <= MAX_DUMP_TIME_SECONDS) {
			t.totalTimeSeconds = *parsed;
		} else {
			ERR("Invalid value for --time: '{}'", opts.time->c_str());
			return std::nullopt;
		}
	}

	return t;
}

/**
 * @brief Aggregate return type for parseDumpCLI() on a successful parse.
 */
struct ParsedArgs
{
	DumpOpts opts;
	std::optional<std::string> loopMs;
};

/// Parsing stopped without options: a help request, or a CLI11 error to report.
struct ParseStopped
{
	std::optional<std::string> error; ///< nullopt: help was requested
};

/**
 * @brief Parse the @c dump / @c dmon arguments with CLI11, printing nothing.
 *
 * run() and needs() both parse through here, so the plan reads exactly the
 * options run() acts on. @c --loop-ms is pre-extracted before CLI11 parsing,
 * to avoid ambiguity with @c --loop, and stored in ParsedArgs::loopMs.
 *
 * @param[in] cmdName  The canonical command name, used as the CLI11 app name.
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 * @retval ParsedArgs    On a successful parse.
 * @retval ParseStopped  On -h / --help, or a CLI11 parse error.
 */
std::variant<ParsedArgs, ParseStopped> parseDumpArgs(std::string_view cmdName, std::span<char *const> cmdArgs)
{
	ParsedArgs parsed;

	CLI::App sub{std::string{cmdName}};
	sub.set_help_flag("-h,--help", "Display help");
	sub.add_flag("-j,--json", parsed.opts.json, "Output in JSON format");
	sub.add_option("-d,--device,--id", parsed.opts.device,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1); -1 for all");
	sub.add_option("--metrics,--select", parsed.opts.metrics, "Metric query");
	sub.add_option("-f,--file,--filename", parsed.opts.file, "Output file path");
	sub.add_option("--time", parsed.opts.time, "Total dump duration in seconds");
	sub.add_flag("--date", parsed.opts.date, "Include date in timestamp");
	sub.add_option("--interval,--delay,--loop", parsed.opts.interval, "Sampling interval in seconds (default: 1)");
	sub.add_option("--number,--count", parsed.opts.number, "Number of samples");
	std::string formatStr;
	sub.add_option("--format", formatStr, "Output format: [csv][,noheader][,nounits]");

	auto [filteredArgs, loopMsValue] = filterArgvAndExtract(cmdArgs, "", "--loop-ms");
	parsed.loopMs = loopMsValue;

	// CLI11's vector form takes the arguments in reverse order.
	std::ranges::reverse(filteredArgs);
	try {
		sub.parse(filteredArgs);
	} catch (const CLI::CallForHelp &) {
		return ParseStopped{};
	} catch (const CLI::ParseError &e) {
		return ParseStopped{e.what()};
	}

	if (parsed.opts.device == "-1") {
		parsed.opts.device.clear();
	}

	for (const auto tok : std::string_view{formatStr} | std::views::split(',')) {
		const std::string_view t{tok.begin(), tok.end()};
		if (t == "csv") {
			parsed.opts.csvFormat = true;
		} else if (t == "noheader") {
			parsed.opts.noheader = true;
		} else if (t == "nounits" || t == "nounit") {
			parsed.opts.nounits = true;
		}
	}

	return parsed;
}

/**
 * @brief parseDumpArgs(), reporting a stop: help is shown, an error is logged.
 *
 * @param[in] cmdName   The canonical command name (@c "dump" or @c "dmon").
 * @param[in] showHelp  Callable invoked to display help text on @c -h / @c --help.
 * @param[in] args      Raw argument vector from the command dispatcher.
 * @retval std::variant<ParsedArgs, int>
 *         - ParsedArgs                           on a successful parse.
 *         - int (ZE_RESULT_SUCCESS)              when help was displayed.
 *         - int (ZE_RESULT_ERROR_INVALID_ARGUMENT) on a CLI11 parse error.
 */
std::variant<ParsedArgs, int> parseDumpCLI(std::string_view cmdName, const std::function<void()> &showHelp,
										   arg_struct *args)
{
	auto parsed = parseDumpArgs(cmdName, subcommandArgs(*args));
	if (const auto *stopped = std::get_if<ParseStopped>(&parsed)) {
		if (!stopped->error) {
			showHelp();
			return static_cast<int>(ZE_RESULT_SUCCESS);
		}
		ERR("{}\n", *stopped->error);
		return static_cast<int>(ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	return std::get<ParsedArgs>(std::move(parsed));
}

/**
 * @brief Format the current wall-clock time as a CSV-ready timestamp string.
 *
 * The time point is floored to millisecond precision before formatting.
 *
 * @param[in] showDate  When @c true, prefix the time component with @c "YYYY/MM/DD ".
 * @return  Formatted string: @c "HH:MM:SS.mmm" or @c "YYYY/MM/DD HH:MM:SS.mmm".
 */
std::string getTimestamp(bool showDate)
{
	auto now = std::chrono::system_clock::now();
	auto nowMs = std::chrono::floor<std::chrono::milliseconds>(now);
	return showDate ? xpum::compat::format("{:%Y/%m/%d %H:%M:%S}", nowMs) : xpum::compat::format("{:%H:%M:%S}", nowMs);
}

/**
 * @brief MetricOutput sink that formats and writes one CSV line per device per sample.
 *
 * Implements the MetricOutput concept expected by metrics::runMetricsWithCaches():
 * @c onBegin, @c onBeginDevice, @c onMetric, @c onEndDevice, @c onEnd.
 *
 * Each row is flushed to disk immediately after @c onEndDevice() to support live file
 * tailing. When @c useFile is @c false, output is sent to stdout via @c PRINT.
 *
 * @note  Set @c prependTimestamp = @c false and @c prependDeviceId = @c false when
 *        those columns are provided as explicit metric fields (e.g. @c --query-gpu).
 */
struct DumpOutput
{
	bool showDate;
	bool useFile;
	std::ofstream *dumpFile;
	bool json{false};					  // emit JSON Lines instead of CSV
	bool prependTimestamp{true};		  // false for --query-gpu (timestamp is an explicit field)
	bool prependDeviceId{true};			  // false for --query-gpu (index is an explicit field)
	bool aligned{false};				  // true when stdout is a TTY: use space-padded columns instead of CSV
	bool noheader{false};				  // suppress header row entirely
	bool nounits{false};				  // strip unit suffixes from column headers
	std::vector<int> alignedColumnWidths; // maximum observed width for each aligned output column

	DumpOutput(bool date, bool toFile, std::ofstream *file) : showDate{date}, useFile{toFile}, dumpFile{file} {}

	void onBegin(std::span<const metrics::QueryMetric *> fields)
	{
		fieldDefs.assign(fields.begin(), fields.end());
		if (aligned) {
			alignedLabels.clear();
			alignedLabelViews.clear();
			alignedMinWidths.clear();
			alignedLabels.reserve((prependTimestamp ? 1u : 0u) + (prependDeviceId ? 1u : 0u) + fieldDefs.size());
			alignedLabelViews.reserve(alignedLabels.capacity());
			alignedMinWidths.reserve(alignedLabels.capacity());
			if (prependTimestamp) {
				alignedLabels.emplace_back("Timestamp");
				alignedMinWidths.push_back(0);
			}
			if (prependDeviceId) {
				alignedLabels.emplace_back("DeviceId");
				alignedMinWidths.push_back(0);
			}
		}

		// Build the column formatter for use in onEndDevice() regardless of header suppression.
		if (!json) {
			alignedFormatter.emplace();
			// TableBuilder defaults to autoSize=true, which would reset our explicit widths
			// to header-text widths in lockWidths(). Disable it to preserve them.
			alignedFormatter->disableAutoSizing();
			if (prependTimestamp) {
				alignedFormatter->addColumn("Timestamp", showDate ? 23 : 12, Align::Left);
			}
			if (prependDeviceId) {
				alignedFormatter->addColumn("DeviceId", 8, Align::Right);
			}
			for (const auto *f : fieldDefs) {
				const std::string label = (!nounits && !f->unit.empty())
											  ? xpum::compat::format("{} ({})", f->name, f->unit)
											  : std::string{f->name};
				// Widen past the header text for fields whose value is longer than their name
				// (e.g. pci.bus_id), otherwise the value is truncated with an ellipsis.
				const int width = getDumpColumnWidth(label, f->minWidth);
				alignedFormatter->addColumn(label, width, Align::Right);
				if (aligned) {
					alignedLabels.push_back(label);
					alignedMinWidths.push_back(f->minWidth);
				}
			}
			alignedFormatter->lockWidths();
		}
		if (aligned) {
			for (const auto &label : alignedLabels) {
				alignedLabelViews.emplace_back(label);
			}
		}

		// Emit header unless suppressed (file headers written by run(); JSON has none).
		if (json || noheader || headerEmitted || useFile) {
			headerEmitted = true;
			return;
		}
		if (aligned) {
			// Keep the aligned header until the first row so column widths can expand to
			// the current value lengths; otherwise the header-only width estimate would
			// still allow later field truncation.
			return;
		}
		headerEmitted = true;
		emit(alignedFormatter->headerLine(TableBuilder::LineStyle::Csv));
	}

	void onBeginDevice(devInfo &dev)
	{
		currentDev = &dev;
		row.clear();
	}

	void onMetric([[maybe_unused]] const metrics::QueryMetric &f, const std::string &val) { row.push_back(val); }

	void onEndDevice([[maybe_unused]] devInfo & /*unused*/)
	{
		if (json) {
			nlohmann::ordered_json obj;
			if (prependTimestamp) {
				obj["timestamp"] = getTimestamp(showDate);
			}
			if (prependDeviceId) {
				obj["device"] = currentDev->index;
			}

			const bool hasEnvelope = prependTimestamp || prependDeviceId;
			nlohmann::ordered_json metricsHolder;
			nlohmann::ordered_json &metricsTarget = hasEnvelope ? metricsHolder : obj;

			for (auto i : std::views::iota(std::size_t{0}, std::min(row.size(), fieldDefs.size()))) {
				metricsTarget[std::string{fieldDefs[i]->name}] = row[i];
			}
			if (hasEnvelope) {
				obj["metrics"] = std::move(metricsHolder);
			}
			emit(jsonText(obj));
			return;
		}

		std::vector<std::string> rowValues;
		if (prependTimestamp) {
			rowValues.push_back(getTimestamp(showDate));
		}
		if (prependDeviceId) {
			rowValues.push_back(std::to_string(currentDev->index));
		}
		for (const auto &v : row) {
			rowValues.push_back(v);
		}
		if (aligned) {
			const auto currentWidths = getDumpColumnWidths(alignedLabelViews, rowValues, alignedMinWidths);
			if (alignedColumnWidths.empty()) {
				alignedColumnWidths = currentWidths;
			} else {
				for (std::size_t i = 0; i < currentWidths.size(); ++i) {
					alignedColumnWidths[i] = std::max(alignedColumnWidths[i], currentWidths[i]);
				}
			}
			for (std::size_t i = 0; i < alignedColumnWidths.size(); ++i) {
				alignedFormatter->setColumnWidth(i, alignedColumnWidths[i]);
			}
			if (!headerEmitted) {
				emit(alignedFormatter->headerLine());
				headerEmitted = true;
			}
			emit(alignedFormatter->rowLine(rowValues));
			return;
		}
		emit(alignedFormatter->rowLine(rowValues, TableBuilder::LineStyle::Csv));
	}

	void onEnd()
	{
		// For aligned stdout output, header emission is deferred until the first row.
		// If there are no devices/rows, emit a header-only line here.
		if (aligned && !json && !noheader && !headerEmitted && alignedFormatter.has_value()) {
			emit(alignedFormatter->headerLine());
			headerEmitted = true;
		}
	}

private:
	void emit(const std::string &line) const
	{
		if (useFile && (dumpFile != nullptr)) {
			*dumpFile << line << "\n";
			dumpFile->flush();
		} else {
			PRINT("{}", line);
		}
	}

	std::vector<std::string> row;
	std::vector<const metrics::QueryMetric *> fieldDefs;
	std::vector<std::string> alignedLabels;
	std::vector<std::string_view> alignedLabelViews;
	std::vector<int> alignedMinWidths;
	std::optional<TableBuilder> alignedFormatter;
	bool headerEmitted{false};
	devInfo *currentDev{nullptr};
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> gQueryQuit{false};

/**
 * @brief Continuously re-sample metrics in loop mode for @c --query-gpu.
 *
 * The first sample has already been emitted by cmdDump::runQuery() before this function
 * is called.  This function emits the second and subsequent samples at @p loopInterval
 * intervals until @p count samples have been emitted in total, or the user presses
 * @c q / @c Q / ESC / Ctrl-C.
 *
 * @pre   @p fields must be non-empty.
 * @pre   @p deviceList and @p caches must have equal size and be pre-populated by the caller.
 * @pre   @p count must be 0 (infinite) or a positive integer.
 *
 * @param[in]     out           Metric output sink (taken by value; owned by this function).
 * @param[in]     fields        Span of resolved QueryMetric descriptors to sample.
 * @param[in,out] deviceList    Device handles; mutated by populateMetricCacheContinuous().
 * @param[in]     caches        Initial metric caches from the first sample (moved in).
 * @param[in]     loopInterval  Delay between consecutive sample collections.
 * @param[in]     count         Total number of samples to emit (0 = unlimited).
 * @retval ZE_RESULT_SUCCESS  Always; per-metric errors are logged by the metric layer.
 *
 * @note  The keyboard-input thread is started only for unlimited runs (@p count == 0)
 *        in interactive terminals. Finite-count runs skip the input thread so completion
 *        does not depend on keyboard input.
 * @note  SIGINT and SIGTERM end the loop and return normally instead of killing the process,
 *        so device teardown still runs (e.g. restoring the standby mode set at init).
 */
ze_result_t runQueryLoopMode(DumpOutput out, std::span<const metrics::QueryMetric *> fields,
							 std::vector<devInfo> &deviceList, std::vector<metrics::MetricCache> caches,
							 std::chrono::milliseconds loopInterval, int count)
{
	int remaining = count; // 0 = infinite
	if (remaining == 1) {
		return ZE_RESULT_SUCCESS; // already emitted the only sample
	}
	if (remaining > 1) {
		--remaining; // first sample was already emitted
	}

	std::stop_source quitSource;
	auto quitToken = quitSource.get_token();
	const bool shouldStartInputThread = (count == 0) && STDIN_IS_FOREGROUND();

	std::jthread inputThread;
	if (shouldStartInputThread) {
		inputThread = std::jthread([quitSource](const std::stop_token &ownStop) mutable {
			char ch = 0;
			while (!ownStop.stop_requested()) {
				ch = GETCH();
				if (ch == 'q' || ch == 'Q' || ch == 27 || ch == 3) {
					quitSource.request_stop();
					return;
				}
			}
		});
	}

	// Ctrl-C reaches us as SIGINT (getch() leaves ISIG on), so catch it rather than let the
	// default action kill the process before device teardown runs.
	gQueryQuit.store(false, std::memory_order_relaxed);
	const auto sigHandler = [](int) { gQueryQuit.store(true, std::memory_order_relaxed); };
	auto prevSigint = std::signal(SIGINT, sigHandler);
	auto prevSigterm = std::signal(SIGTERM, sigHandler);
	const auto quitRequested = [&quitToken] {
		return quitToken.stop_requested() || gQueryQuit.load(std::memory_order_relaxed);
	};

	const std::size_t numDevices = deviceList.size();
	const metrics::MetricInput inputs = metrics::inputsOf(fields);
	constexpr auto pollSlice = std::chrono::milliseconds{100};

	while (!quitRequested()) {
		xpum::watchdog::keepalive();
		// Sleep in pollSlice chunks so SIGINT/SIGTERM is noticed promptly. watchdog::sleepFor
		// keeps a long interval from counting as a stall.
		const auto deadline = std::chrono::steady_clock::now() + loopInterval;
		while (!quitRequested() && std::chrono::steady_clock::now() < deadline) {
			const auto untilDeadline =
				std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			xpum::watchdog::sleepFor(std::min(untilDeadline, pollSlice));
		}
		if (quitRequested()) {
			break;
		}

		const fdinfo::DeviceSnapshots fdNow = metrics::captureFdinfo(deviceList, inputs);
		for (std::size_t i = 0; i < numDevices; ++i) {
			caches[i] = metrics::populateMetricCacheContinuous(deviceList[i], caches[i], inputs, &fdNow);
		}

		metrics::runMetricsWithCaches(out, fields, std::span<devInfo>(deviceList),
									  std::span<const metrics::MetricCache>(caches));

		if (remaining > 0 && --remaining == 0) {
			break;
		}
	}

	std::signal(SIGINT, prevSigint);
	std::signal(SIGTERM, prevSigterm);

	// Join before restoring the terminal: getch() calls tcsetattr on both entry and exit,
	// so RESTORE_TERMINAL must not race with the input thread's own tcsetattr cleanup.
	// After a signal the thread is still blocked in getch() waiting for a key, so joining
	// would hang; detach it instead and let process exit reclaim it.
	if (inputThread.joinable()) {
		if (quitToken.stop_requested()) {
			inputThread.join();
		} else {
			inputThread.detach();
		}
	}
	if (shouldStartInputThread) {
		RESTORE_TERMINAL();
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Main continuous-sampling loop for the @c dump command.
 *
 * Initialises metric caches, emits the first sample after one @p timing.interval window,
 * then loops until a stop condition is met:
 *  - @p timing.iterations samples have been emitted, or
 *  - @p timing.totalTimeSeconds wall-clock seconds have elapsed, or
 *  - The user presses @c q / @c Q / ESC / Ctrl-C (interactive TTY only).
 *
 * A keyboard-input thread is spawned only when appropriate: stdin is a TTY, no fixed
 * sample count was requested, and no fixed total duration was set.
 *
 * @pre   @p fields must be non-empty.
 * @pre   If @p useFile is @c true, @p dumpFile must already be open for writing.
 *
 * @param[in]     out        Metric output sink (taken by value; owned by this function).
 * @param[in]     fields     Span of resolved QueryMetric descriptors to sample.
 * @param[in,out] deviceList Device handles; mutated each iteration by the metric layer.
 * @param[in]     timing     Resolved sampling-timing parameters (interval, count, duration).
 * @param[in]     useFile    @c true when output is directed to @p dumpFile instead of stdout.
 * @param[in,out] dumpFile   Output file stream; closed on function exit when @p useFile is @c true.
 * @retval ZE_RESULT_SUCCESS  Always; per-metric errors are logged by the metric layer.
 *
 * @note  A keyboard-input thread is spawned only for interactive TTY sessions without a
 *        fixed sample count or duration. The thread is detached rather than joined because
 *        GETCH() blocks indefinitely; cooperative cancellation uses @c std::stop_source /
 *        @c std::stop_token so the main loop and input thread share a single quit signal.
 */
ze_result_t runOutputLoop(DumpOutput out, std::span<const metrics::QueryMetric *> fields,
						  std::vector<devInfo> &deviceList, const SamplingTiming &timing, bool useFile,
						  std::ofstream &dumpFile)
{
	// Shared quit signal: either the user presses q/ESC/Ctrl-C or the main loop
	// exhausts its iteration/time budget. Both sides write to the same stop_source.
	std::stop_source quitSource;
	auto quitToken = quitSource.get_token();

	int iter = timing.iterations;
	const bool shouldStartInputThread =
		STDIN_IS_FOREGROUND() && ((iter < 0 && !useFile) || (useFile && timing.totalTimeSeconds < 0));

	std::jthread inputThread;
	if (shouldStartInputThread) {
		inputThread = std::jthread([quitSource](const std::stop_token &ownStop) mutable {
			char ch = 0;
			while (!ownStop.stop_requested()) {
				ch = GETCH();
				if (ch == 'q' || ch == 'Q' || ch == 27 || ch == 3) {
					quitSource.request_stop();
					return;
				}
			}
		});
	}

	const auto startTime = std::chrono::steady_clock::now();
	const std::size_t numDevices = deviceList.size();
	std::vector<metrics::MetricCache> caches(numDevices);

	const metrics::MetricInput inputs = metrics::inputsOf(fields);

	const auto firstSampleDeadline = startTime + timing.interval;
	const fdinfo::DeviceSnapshots fdBefore = metrics::captureFdinfo(deviceList, inputs);
	for (std::size_t i = 0; i < numDevices; ++i) {
		caches[i] = metrics::populateMetricCacheBegin(deviceList[i], inputs, &fdBefore);
	}
	xpum::watchdog::sleepUntil(firstSampleDeadline);
	const fdinfo::DeviceSnapshots fdAfter = metrics::captureFdinfo(deviceList, inputs);
	for (std::size_t i = 0; i < numDevices; ++i) {
		metrics::populateMetricCacheEnd(deviceList[i], caches[i], &fdAfter);
	}
	metrics::discardMemBandwidthSpike(std::span<devInfo>(deviceList), std::span<metrics::MetricCache>(caches));

	metrics::runMetricsWithCaches(out, std::span<const metrics::QueryMetric *>{fields}, std::span<devInfo>(deviceList),
								  std::span<const metrics::MetricCache>{caches});
	if (iter > 0 && --iter == 0) {
		quitSource.request_stop();
	}

	if (!quitToken.stop_requested() && iter != 0) {
		xpum::watchdog::sleepFor(timing.interval);
	}

	while (!quitToken.stop_requested()) {
		xpum::watchdog::keepalive();
		const auto cycleStartTime = std::chrono::steady_clock::now();

		const fdinfo::DeviceSnapshots fdNow = metrics::captureFdinfo(deviceList, inputs);
		for (std::size_t i = 0; i < numDevices; ++i) {
			caches[i] = metrics::populateMetricCacheContinuous(deviceList[i], caches[i], inputs, &fdNow);
		}
		metrics::runMetricsWithCaches(out, std::span<const metrics::QueryMetric *>{fields},
									  std::span<devInfo>(deviceList), std::span<const metrics::MetricCache>{caches});

		const auto collectionTimeMs =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - cycleStartTime);
		const auto remainingSleep = timing.interval - collectionTimeMs;
		if (remainingSleep.count() > 0) {
			xpum::watchdog::sleepFor(remainingSleep);
		}

		if (iter > 0 && --iter == 0) {
			quitSource.request_stop();
			break;
		}

		if (timing.totalTimeSeconds > 0) {
			const auto elapsedMs =
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
					.count();
			if (elapsedMs >= timing.totalTimeSeconds * 1000LL) {
				quitSource.request_stop();
				break;
			}
		}
	}

	if (useFile) {
		dumpFile.close();
		PRINT("\nDumping is stopped.\n");
	}

	if (inputThread.joinable()) {
		inputThread.detach();
	}
	if (shouldStartInputThread) {
		RESTORE_TERMINAL();
	}
	return ZE_RESULT_SUCCESS;
}

constexpr int FIELD_NAME_WIDTH = 40;
// Description column: SUB_HEADING indent + field-name column + separator space.
constexpr int DESC_COL = static_cast<int>(SUB_HEADING) + FIELD_NAME_WIDTH + 1;
constexpr int DESC_WIDTH = FIELD_HELP_TARGET_WIDTH - DESC_COL;

// Add a field-help entry that word-wraps long descriptions so they never
// overflow the terminal, with continuation lines aligned to the description column.
void addFieldHelp(std::vector<helpCmd> &list, const std::string &fieldName, std::string_view description,
				  std::string_view unit)
{
	std::string full = unit.empty() ? std::string{description} : xpum::compat::format("{} ({})", description, unit);

	// Greedily pack words into lines of at most `width` chars, breaking at word boundaries.
	auto wrapLines = [](std::string_view text, std::size_t width) {
		std::vector<std::string> out;
		std::string current;
		for (auto word_range : text | std::views::split(' ')) {
			std::string_view word{word_range.begin(), word_range.end()};
			if (word.empty())
				continue;
			if (current.empty()) {
				current = word;
			} else if (current.size() + 1 + word.size() <= width) {
				current += ' ';
				current += word;
			} else {
				out.push_back(std::move(current));
				current = std::string{word};
			}
		}
		if (!current.empty())
			out.push_back(std::move(current));
		if (out.empty())
			out.emplace_back("");
		return out;
	};

	auto chunks = wrapLines(full, static_cast<std::size_t>(DESC_WIDTH));

	auto firstLine = xpum::compat::format("{:<{}} {}", fieldName, FIELD_NAME_WIDTH, chunks[0]);
	list.emplace_back(SUB_HEADING, "%s", firstLine.c_str());

	for (std::size_t i = 1; i < chunks.size(); ++i) {
		helpCmd cont;
		cont.char_gap = DESC_COL;
		snprintf(cont.line, sizeof(cont.line), "%s", chunks[i].c_str());
		list.push_back(cont);
	}
}

/**
 * @brief Spells the top-level flag a runQuery() selector came from, for diagnostics that name it.
 *
 * @param selector  Which flag supplied the metrics string.
 * @return          The flag as the user would have typed it, e.g. "--metrics".
 */
[[nodiscard]] const char *selectorFlagName(QuerySelector selector)
{
	switch (selector) {
	case QuerySelector::Display:
		return "--display";
	case QuerySelector::Metrics:
		return "--metrics";
	case QuerySelector::QueryGpu:
		break;
	}
	return "--query-gpu";
}

/**
 * @brief Whether @p selector's flag is documented in terms of display sections.
 *
 * @param selector  Which flag supplied the metrics string.
 * @return          True for --display and its --metrics alias; false for --query-gpu.
 */
[[nodiscard]] bool selectorNamesSections(QuerySelector selector) { return selector != QuerySelector::QueryGpu; }

// Width budget for the section-name list below. ERR() prefixes "[Error] " and the list is
// indented two more spaces, so 68 keeps the emitted lines within 78 columns.
constexpr std::size_t QUERY_ERROR_WRAP_WIDTH = 68;

/**
 * @brief Tell the user what @p selector's flag *will* accept, after rejecting what they typed.
 *
 * Both of runQuery()'s selector-rejection paths — a numeric metric ID, and a value that resolves
 * to no fields — route through here, so a --display (or --metrics) mistake is always answered with
 * the section names and a --query-gpu mistake with field names (XPUM-1480). Later failures such as
 * an unknown device return without guidance, since the metrics string was not the problem.
 *
 * @param selector  Which flag supplied the rejected metrics string.
 */
void printSelectorGuidance(QuerySelector selector)
{
	if (selectorNamesSections(selector)) {
		ERR("Valid sections are:\n");
		for (const auto &line : metrics::formatSectionNames(QUERY_ERROR_WRAP_WIDTH)) {
			ERR("  {}\n", line.c_str());
		}
		ERR("Individual field names like 'temperature.gpu' are also accepted.\n");
	} else {
		ERR("Use field names like 'temperature.gpu,power.draw', section names like 'POWER', or "
			"aliases like 'pu' (POWER+TEMPERATURE+UTILIZATION).\n");
	}
}

// `dump` and `dump help` print help without touching a device;
// run() and needs() both use this so they cannot disagree.
[[nodiscard]] bool printsHelpOnly(std::span<char *const> cmdArgs)
{
	return cmdArgs.empty() || (cmdArgs.size() == 1 && std::string_view{cmdArgs.front()} == "help");
}

} // namespace

// -- runQuery ---------------------------------------------------------

int cmdDump::runQuery(const std::string &metrics, const std::string &deviceSpec, arg_struct *args, QueryFormat fmt,
					  QuerySelector selector)
{
	// Neither --query-gpu nor --display takes the legacy numeric metric IDs that
	// `dump --metrics` still accepts; both want dot-notation fields or section names.
	for (auto &&rng : std::string_view{metrics} | std::views::split(',')) {
		std::string_view sv{rng.begin(), rng.end()};
		const auto b = sv.find_first_not_of(" \t");
		if (b == std::string_view::npos) {
			continue;
		}
		if (parseInteger<int>(sv.substr(b, sv.find_last_not_of(" \t") - b + 1)).has_value()) {
			ERR("Numeric metric IDs are not supported by {}.\n", selectorFlagName(selector));
			printSelectorGuidance(selector);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	auto fields = metrics::resolveQuery(metrics);
	if (fields.empty()) {
		if (selectorNamesSections(selector)) {
			ERR("No valid display section matched: '{}'\n", metrics.c_str());
		} else {
			ERR("No valid metrics matched: '{}'\n", metrics.c_str());
		}
		printSelectorGuidance(selector);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::vector<devInfo> deviceList;
	ze_result_t const result = args->sm.findDevice(deviceSpec.c_str(), &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'\n", deviceSpec.c_str());
		return result;
	}

	DumpOutput out{false, false, nullptr};
	out.json = fmt.json;
	out.noheader = fmt.noheader;
	out.nounits = fmt.nounits;
	out.prependTimestamp = false;
	out.prependDeviceId = false;

	const std::size_t numDevices = deviceList.size();
	std::vector<metrics::MetricCache> caches(numDevices);
	// Only sample what the selected fields read: a query of nothing but static identity or
	// direct-HAL fields then skips the measurement window and the OA streamer entirely.
	const metrics::MetricInput inputs = metrics::inputsOf(fields);
	if (inputs != metrics::MetricInput::NONE) {
		const auto sampleDeadline = std::chrono::steady_clock::now() + metrics::detail::SAMPLE_WINDOW;
		// One fdinfo snapshot per time point serves every device: each reads every process's fds.
		const fdinfo::DeviceSnapshots fdBefore = metrics::captureFdinfo(deviceList, inputs);
		for (std::size_t i = 0; i < numDevices; ++i) {
			caches[i] = metrics::populateMetricCacheBegin(deviceList[i], inputs, &fdBefore);
		}
		xpum::watchdog::sleepUntil(sampleDeadline);
		const fdinfo::DeviceSnapshots fdAfter = metrics::captureFdinfo(deviceList, inputs);
		for (std::size_t i = 0; i < numDevices; ++i) {
			metrics::populateMetricCacheEnd(deviceList[i], caches[i], &fdAfter);
		}
		metrics::discardMemBandwidthSpike(std::span<devInfo>(deviceList), std::span<metrics::MetricCache>(caches));
	}
	metrics::runMetricsWithCaches(out, std::span<const metrics::QueryMetric *>(fields), std::span<devInfo>(deviceList),
								  std::span<const metrics::MetricCache>(caches));

	if (fmt.loopMs > 0) {
		return runQueryLoopMode(std::move(out), fields, deviceList, std::move(caches),
								std::chrono::milliseconds{fmt.loopMs}, fmt.count);
	}

	return ZE_RESULT_SUCCESS;
}

// -- printQueryHelp -----------------------------------------------------------

void cmdDump::printQueryHelp()
{
	std::vector<helpCmd> helpList;

	helpList.emplace_back(TITLE, "Query individual per-GPU metric fields");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Usage: %s --query-gpu=<fields> [Options]", progName.c_str());
	helpList.emplace_back(HEADING, "%s --query-gpu=temperature.gpu,power.draw --id=0 --loop=5", progName.c_str());
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Options:");
	helpList.emplace_back(HEADING, "--id=<n>                    Device index or PCI BDF (default: all)");
	helpList.emplace_back(HEADING, "--loop[=<sec>]              Repeat every N seconds (default: 1)");
	helpList.emplace_back(HEADING, "--loop-ms=<ms>              Repeat every N milliseconds");
	helpList.emplace_back(HEADING, "--count=<n>                 Number of iterations (default: infinite)");
	helpList.emplace_back(HEADING, "--format=csv[,noheader][,nounits]  Output format");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Available fields: (legacy ID in brackets)");
	for (const metrics::QueryMetric &f : metrics::getQueryMetrics()) {
		std::optional<int> legacyId;
		for (const auto &[id, metricName] : LEGACY_METRIC_NAMES) {
			if (metricName == f.name && (!legacyId.has_value() || id < *legacyId)) {
				legacyId = id;
			}
		}
		std::string fieldName = std::string(f.name);
		if (legacyId.has_value()) {
			fieldName += xpum::compat::format(" [{}]", *legacyId);
		}
		addFieldHelp(helpList, fieldName, f.description, f.unit);
	}
	helpList.emplace_back(BLANK);

	for (const auto &entry : helpList) {
		PRINT("{0:<{1}}{2}\n", "", entry.char_gap, entry.line);
	}
}

// -- listGpus ─────────────────────────────────────────────────────────────────

int cmdDump::listGpus(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;
	const ze_result_t result = args->sm.findDevice("", &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to enumerate GPU devices\n");
		return result;
	}
	metrics::MetricCache const dummy{};
	const auto nameMetric = metrics::findMetric("name");
	const auto uuidMetric = metrics::findMetric("uuid");
	const auto indexMetric = metrics::findMetric("index");
	for (auto &dev : deviceList) {
		std::string gpuName = "N/A";
		std::string gpuUuid = "N/A";
		std::string gpuIdx = "N/A";
		if (nameMetric) {
			nameMetric->getter(dev, gpuName, dummy);
		}
		if (uuidMetric) {
			uuidMetric->getter(dev, gpuUuid, dummy);
		}
		if (indexMetric) {
			indexMetric->getter(dev, gpuIdx, dummy);
		}
		PRINT("GPU {}: {} (UUID: GPU-{})\n", gpuIdx.c_str(), gpuName.c_str(), gpuUuid.c_str());
	}
	return ZE_RESULT_SUCCESS;
}

// -- help
// ---------------------------------------------------------

void cmdDump::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.emplace_back(TITLE, "Dump device statistics data");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Usage: %s dump [Options]", progName.c_str());
	helpList.emplace_back(HEADING, "%s dump --device [id] --metrics [metrics] --interval [secs] --number [count]",
						  progName.c_str());
	helpList.emplace_back(HEADING,
						  "%s dump --device [id] --metrics [metrics] -f [filename] --loop-ms [ms] --time [secs]",
						  progName.c_str());
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Options:");
	helpList.emplace_back(HEADING, "-h,--help                   Print this help message and exit");
	helpList.emplace_back(HEADING, "-j,--json                   Print result in JSON format");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(HEADING, "--device,--id               Device index or PCI BDF address (-1 = all)");
	helpList.emplace_back(HEADING, "--metrics,--select          Comma-separated group names or aliases:");
	for (const auto &line : buildGroupAliasLines()) {
		helpList.emplace_back(SUB_HEADING, "%s", line.c_str());
	}
	helpList.emplace_back(SUB_HEADING, "Multi-char aliases: e.g. \"pu\" = POWER+TEMPERATURE+UTILIZATION");
	helpList.emplace_back(SUB_HEADING, "Individual field names also accepted: e.g. \"temperature.gpu,power.draw\"");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Available fields: (legacy ID in brackets)");
	for (const metrics::QueryMetric &f : metrics::getQueryMetrics()) {
		// Find the lowest legacy numeric ID for this field, if any
		std::optional<int> legacyId;
		for (const auto &[id, metricName] : LEGACY_METRIC_NAMES) {
			if (metricName == f.name && (!legacyId.has_value() || id < *legacyId)) {
				legacyId = id;
			}
		}

		std::string fieldName = std::string(f.name);
		if (legacyId.has_value()) {
			fieldName += xpum::compat::format(" [{}]", *legacyId);
		}

		addFieldHelp(helpList, fieldName, f.description, f.unit);
	}
	helpList.emplace_back(BLANK);
	helpList.emplace_back(HEADING, "--interval,--delay          Sampling interval in seconds (default: 1)");
	helpList.emplace_back(HEADING, "--number,--count            Number of samples (default: unlimited)");
	helpList.emplace_back(HEADING,
						  "--loop-ms                   Sampling interval in milliseconds (overrides --interval)");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(HEADING, "-f,--file,--filename        Write output to a file instead of stdout");
	helpList.emplace_back(HEADING, "--time                      Total dump duration in seconds");
	helpList.emplace_back(HEADING, "--date                      Prefix timestamps with date");
	helpList.emplace_back(HEADING, "--format=csv[,noheader][,nounits]  Force CSV output; suppress header or units");
	helpList.emplace_back(BLANK);

	printHelp(helpList, helpType);
}

/**
 * @brief What a query over @p fields needs.
 *
 * @param[in] fields  Resolved metrics.
 *
 * @retval {.driver = DriverMode::None}  @p fields is empty; the caller rejects the query first.
 * @retval {.driver = DriverMode::NoEngines}  A field reads the OA EU metrics or the core API.
 * @retval {}                                 Otherwise: Sysman serves every field.
 */
CommandPlan cmdDump::queryPlan(std::span<const metrics::QueryMetric *const> fields)
{
	if (fields.empty()) {
		return {.driver = DriverMode::None};
	}
	const bool needsComputeRuntime = std::ranges::any_of(fields, [](const metrics::QueryMetric *field) {
		return metrics::hasInput(field->inputs, metrics::MetricInput::EU) || field->readsCoreApi;
	});
	return needsComputeRuntime ? CommandPlan{.driver = DriverMode::NoEngines} : CommandPlan{};
}

/**
 * @brief The plan for a top-level --query-gpu or --display value.
 *
 * @param[in] query  Field or section names, as runQuery() takes them.
 * @return queryPlan() of the resolved fields.
 */
CommandPlan cmdDump::queryPlan(const std::string &query) { return queryPlan(metrics::resolveQuery(query)); }

/**
 * @brief The selected fields decide; `dump` and `dump help` only print help.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  Help, no --metrics, or arguments run() rejects
 *                                       before touching a device.
 * @retval queryPlan(fields)             Otherwise.
 */
CommandPlan cmdDump::needs(std::span<char *const> cmdArgs) const
{
	if (printsHelpOnly(cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	const auto parsed = parseDumpArgs(name, cmdArgs);
	const auto *args = std::get_if<ParsedArgs>(&parsed);
	if (args == nullptr || !args->opts.metrics) {
		return {.driver = DriverMode::None};
	}
	return queryPlan(metrics::resolveQuery(translateMetricQuery(*args->opts.metrics).query));
}

// -- run
// -----------------------------------------------------------

int cmdDump::run(arg_struct *args)
{
	TRACING();

	if (printsHelpOnly(subcommandArgs(*args))) {
		help();
		return ZE_RESULT_SUCCESS;
	}

	auto parseResult = parseDumpCLI(name, [this] { help(); }, args);
	if (const int *code = std::get_if<int>(&parseResult)) {
		return *code;
	}
	auto &[opts, loopMs] = std::get<ParsedArgs>(parseResult);

	if (opts.file.has_value() && !opts.metrics.has_value()) {
		ERR("--file requires --metrics\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (!opts.metrics.has_value()) {
		help();
		return ZE_RESULT_SUCCESS;
	}

	// dump -m accepts group names, aliases, and legacy numeric IDs only.
	// Dot-notation field names (e.g. "temperature.gpu") belong to --query-gpu.
	auto fields = resolveMetricsArg(*opts.metrics);
	if (fields.empty()) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	const bool hasPowerMetrics = std::ranges::any_of(
		fields, [](const metrics::QueryMetric *f) { return f->name == "power.draw" || f->name == "power.draw.gpu"; });

	const auto timing = parseSamplingTiming(opts, loopMs);
	if (!timing) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (hasPowerMetrics && timing->interval.count() < 50) {
		PRINT("Warning: Power metrics are unreliable with sample windows < 50ms.\n");
		PRINT("Recommend using at least 50ms (--loop-ms=50) for stable power.draw readings.\n");
	}

	std::vector<devInfo> deviceList;
	ze_result_t const result = args->sm.findDevice(opts.device.c_str(), &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'", opts.device.c_str());
		return result;
	}

	std::ofstream dumpFile;
	const bool useFile = opts.file.has_value();
	if (useFile) {
		dumpFile.open(*opts.file, std::ios::out | std::ios::trunc);
		if (!dumpFile.is_open()) {
			ERR("Failed to open file '{}'", opts.file->c_str());
			return ZE_RESULT_ERROR_UNKNOWN;
		}
		if (!opts.json && !opts.noheader) {
			std::string header = "Timestamp, DeviceId";
			for (const metrics::QueryMetric *const f : fields) {
				header += (!opts.nounits && !f->unit.empty()) ? xpum::compat::format(", {} ({})", f->name, f->unit)
															  : xpum::compat::format(", {}", f->name);
			}
			dumpFile << header << "\n";
		}
		if (!opts.time.has_value() && STDIN_IS_FOREGROUND()) {
			PRINT("Dump data to file {}. Press q or ESC to stop.\n", opts.file->c_str());
		} else {
			PRINT("Dump data to file {}.\n", opts.file->c_str());
		}
	} else if (!opts.json) {
		// TTY: aligned header deferred to DumpOutput::onEndDevice() / onEnd().
	}

	DumpOutput out{opts.date, useFile, useFile ? &dumpFile : nullptr};
	out.json = opts.json;
	out.noheader = opts.noheader;
	out.nounits = opts.nounits;
	out.aligned = !useFile && !opts.json && !opts.csvFormat && STDIN_IS_FOREGROUND();
	return runOutputLoop(out, fields, deviceList, *timing, useFile, dumpFile);
}
