/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

/**
 * @file cmd_stats_freq_range_test.cpp
 * @brief Unit tests for the sampling window and GPU frequency range of `xpu-smi stats` (cmd_stats.cpp).
 *
 * A steady GPU clock shows the same avg/min/max/current, which read as the configured frequency
 * limits. These tests cover the context stats prints for them: the JSON helpers, the HAL read on a
 * frequency instance without frequency domains (no GPU or Level Zero handle needed), and the table
 * rows, captured from StatsTextPrinter::print().
 */

#if __has_include(<doctest/doctest.h>)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include <string>
std::string progName = "test";

#include "cmd_stats.h"
#include "utility/logger/log_level.h"
#include "utility/logger/log_record.h"
#include "utility/logger/logger.h"
#include "utility/logger/sink_base.h"
#include "utility/scope_exit.h"

#ifdef INFO
#undef INFO
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string_view>
#include <vector>

namespace {

/**
 * @brief In-memory sink capturing every record, prefix included.
 *
 * emit() runs under Sink::mutex (via Sink::log()), so `captured` needs no additional
 * synchronization.
 */
class CaptureSink final : public Sink
{
	std::string captured;

public:
	/**
	 * @brief Appends the record's prefix and message to the captured text.
	 *
	 * @param [in] record The log record
	 */
	void emit(const LogRecord &record) override
	{
		captured += std::string(record.prefix);
		captured += std::string(record.msg);
	}

	/// @brief Nothing to flush: the text is kept in memory.
	void sync() noexcept override {}

	/**
	 * @brief Everything captured so far.
	 *
	 * @return The captured text
	 */
	[[nodiscard]] const std::string &str() const noexcept { return captured; }
};

/**
 * @brief Runs @p action at log level @p level and returns what it logged.
 *
 * The diagnostic and PRINT sinks and the log level are restored afterwards, also when
 * @p action throws, so tests stay independent.
 *
 * @param [in] level Log level to run at
 * @param [in] action Callable to run
 * @return Everything @p action logged
 */
template <typename Action> std::string captureLog(LogLevel level, Action &&action)
{
	const LogLevel saved = Logger::getLevel();
	auto sink = std::make_shared<CaptureSink>();
	Logger::setLevel(level);
	Logger::instance().setSink(sink);
	const ScopeExit restore{[saved] {
		Logger::instance().setSink(nullptr);
		Logger::setLevel(saved);
	}};
	std::forward<Action>(action)();
	return sink->str();
}

/**
 * @brief Strips leading and trailing spaces.
 *
 * @param [in] text Text to trim
 * @return @p text without leading and trailing spaces
 */
std::string_view trim(std::string_view text)
{
	const size_t first = text.find_first_not_of(' ');
	if (first == std::string_view::npos) {
		return {};
	}
	return text.substr(first, text.find_last_not_of(' ') - first + 1);
}

/**
 * @brief Prints @p deviceJson as a stats table and returns it line by line, trimmed.
 *
 * Only the PRINT sink is replaced, and it is reset to stdout afterwards.
 *
 * @param [in] deviceJson Device statistics JSON object to print
 * @return The table rows without their padding
 */
std::vector<std::string> printTable(nlohmann::ordered_json deviceJson)
{
	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setPrintSink(sink);
	{
		const ScopeExit restore{[] { Logger::instance().setPrintSink(nullptr); }};
		StatsTextPrinter printer;
		printer.print(&deviceJson);
	}

	std::vector<std::string> rows;
	std::istringstream in(sink->str());
	for (std::string line; std::getline(in, line);) {
		rows.emplace_back(trim(line));
	}
	return rows;
}

/**
 * @brief Finds the table row labelled @p label.
 *
 * @param [in] rows Table rows, as printTable() returns them
 * @param [in] label Row label, matched as a whole word at the start of the row
 * @return Index of the first such row, or rows.size() when there is none
 */
size_t findRow(const std::vector<std::string> &rows, std::string_view label)
{
	for (size_t i = 0; i < rows.size(); ++i) {
		if (rows[i].starts_with(label) && (rows[i].size() == label.size() || rows[i][label.size()] == ' ')) {
			return i;
		}
	}
	return rows.size();
}

/**
 * @brief Value column of the row labelled @p label.
 *
 * @param [in] rows Table rows, as printTable() returns them
 * @param [in] label Row label
 * @return The text after the label, or "<missing row>" when there is no such row
 */
std::string valueOf(const std::vector<std::string> &rows, std::string_view label)
{
	const size_t index = findRow(rows, label);
	return index == rows.size() ? "<missing row>"
								: std::string(trim(std::string_view(rows[index]).substr(label.size())));
}

/**
 * @brief One tile_<id> object of gpu_frequency_range_mhz.
 *
 * @param [in] lower Lower limit in MHz
 * @param [in] upper Upper limit in MHz
 * @return The tile object
 */
nlohmann::ordered_json rangeOf(double lower, double upper) { return {{"min", lower}, {"max", upper}}; }

} // namespace

TEST_CASE("populateGpuFrequencyRangeJson writes the min and max of each tile after the sampled GPU frequency")
{
	const nlohmann::ordered_json sampled = {{"avg", 2000.0}, {"min", 2000.0}, {"max", 2000.0}, {"current", 2000.0}};
	nlohmann::ordered_json deviceJson;
	deviceJson["frequency"]["gpu_frequency_mhz"]["tile_0"] = sampled;

	cmdStats::populateGpuFrequencyRangeJson({{0, {2000.0, 2200.0}}, {1, {1200.0, 2400.0}}}, deviceJson);

	const auto &frequencyJson = deviceJson["frequency"];
	CHECK(frequencyJson.begin().key() == "gpu_frequency_mhz");
	CHECK(frequencyJson["gpu_frequency_mhz"]["tile_0"] == sampled);
	REQUIRE(frequencyJson.contains("gpu_frequency_range_mhz"));
	const auto &rangeJson = frequencyJson["gpu_frequency_range_mhz"];
	CHECK(rangeJson.size() == 2);
	CHECK(rangeJson["tile_0"] == rangeOf(2000.0, 2200.0));
	CHECK(rangeJson["tile_1"] == rangeOf(1200.0, 2400.0));
}

TEST_CASE("populateGpuFrequencyRangeJson leaves out a tile without a usable limit, so no limit is made up")
{
	const std::map<uint32_t, FrequencyRange> ranges{
		{0, {-1.0, 2200.0}}, // Level Zero: no lower limit in effect
		{1, {400.0, -1.0}},	 // Level Zero: no upper limit in effect
		{2, {0.0, 0.0}},	 // nothing reported
		{3, {std::numeric_limits<double>::quiet_NaN(), 2000.0}},
		{4, {400.0, std::numeric_limits<double>::infinity()}},
		{5, {0.0, 2400.0}}, // a floor of 0 MHz is a real limit
		{6, {400.0, std::numeric_limits<double>::quiet_NaN()}},
		{7, {std::numeric_limits<double>::infinity(), 2400.0}},
	};
	nlohmann::ordered_json deviceJson;
	const std::string atDefault =
		captureLog(LogLevel::INFO, [&] { cmdStats::populateGpuFrequencyRangeJson(ranges, deviceJson); });
	CHECK(deviceJson["frequency"]["gpu_frequency_range_mhz"] ==
		  nlohmann::ordered_json{{"tile_5", rangeOf(0.0, 2400.0)}});
	CHECK(atDefault.empty()); // a left-out tile is no error

	nlohmann::ordered_json again;
	const std::string atDebug =
		captureLog(LogLevel::DBG, [&] { cmdStats::populateGpuFrequencyRangeJson(ranges, again); });
	CHECK(atDebug.find("[Error]") == std::string::npos);
	CHECK(atDebug.find("Tile 0 GPU frequency range -1-2200 MHz has no usable limit") != std::string::npos);

	// With no usable tile left, not even an empty object is added.
	nlohmann::ordered_json untouched = nlohmann::ordered_json::object();
	cmdStats::populateGpuFrequencyRangeJson({{0, {-1.0, -1.0}}}, untouched);
	cmdStats::populateGpuFrequencyRangeJson({}, untouched);
	CHECK(untouched.empty());
}

TEST_CASE("populateSamplingJson records the number of sampling rounds and the interval as integers")
{
	nlohmann::ordered_json deviceJson;
	cmdStats::populateSamplingJson(2, std::chrono::milliseconds{100}, deviceJson);

	REQUIRE(deviceJson.contains("sampling"));
	const auto &sampling = deviceJson["sampling"];
	CHECK(sampling.size() == 2);
	REQUIRE(sampling["samples"].is_number_unsigned());
	CHECK(sampling["samples"].get<size_t>() == 2);
	REQUIRE(sampling["interval_ms"].is_number_integer());
	CHECK(sampling["interval_ms"].get<int64_t>() == 100);
}

TEST_CASE("collectGpuFrequencyRanges reads no range it cannot get and logs that at debug level only")
{
	// Collects at the given level, starting from a stale entry that has to be cleared, capturing the log.
	auto collectAt = [](frequency *handler, const std::map<uint32_t, std::vector<double>> &tiles, LogLevel level) {
		std::map<uint32_t, FrequencyRange> ranges{{7, {1.0, 2.0}}};
		std::string logText = captureLog(level, [&] { cmdStats::collectGpuFrequencyRanges(handler, tiles, ranges); });
		return std::make_pair(ranges, logText);
	};
	frequency noDomains; // default-constructed: no frequency domains and no Level Zero handle
	const std::map<uint32_t, std::vector<double>> sampledTile0{{0, {1200.0, 1200.0}}};

	const auto [withoutHandler, withoutHandlerLog] = collectAt(nullptr, sampledTile0, LogLevel::INFO);
	CHECK(withoutHandler.empty());
	CHECK(withoutHandlerLog.empty());

	const auto [atDefault, atDefaultLog] = collectAt(&noDomains, sampledTile0, LogLevel::INFO);
	CHECK(atDefault.empty());
	CHECK(atDefaultLog.empty());

	const auto [atDebug, atDebugLog] = collectAt(&noDomains, sampledTile0, LogLevel::DBG);
	CHECK(atDebug.empty());
	CHECK(atDebugLog.find("[Error]") == std::string::npos);
	CHECK(atDebugLog.find("Tile 0 GPU frequency range not available") != std::string::npos);

	// Without GPU frequency samples no range is kept, and nothing is logged about one.
	const auto [unsampled, unsampledLog] = collectAt(&noDomains, {}, LogLevel::DBG);
	CHECK(unsampled.empty());
	CHECK(unsampledLog.find("GPU frequency range") == std::string::npos);

	// A tile without a frequency domain, e.g. a second tile the device does not map to a subdevice,
	// is left out quietly too: the ranges are keyed like the samples, so no tile mapping can fail.
	const auto [unmapped, unmappedLog] = collectAt(&noDomains, {{0, {1.0}}, {1, {1.0}}}, LogLevel::INFO);
	CHECK(unmapped.empty());
	CHECK(unmappedLog.empty());
}

TEST_CASE("stats table: Samples follows the elapsed time, the range follows the unchanged GPU Frequency row")
{
	nlohmann::ordered_json deviceJson;
	deviceJson["timestamps"] = {{"start", "s"}, {"end", "e"}, {"elapsed_seconds", 0.23}};
	deviceJson["sampling"] = {{"samples", 2U}, {"interval_ms", 100}};
	deviceJson["frequency"]["gpu_frequency_mhz"]["tile_0"] = {
		{"avg", 2000.0}, {"min", 2000.0}, {"max", 2000.0}, {"current", 2000.0}};
	deviceJson["frequency"]["gpu_frequency_range_mhz"]["tile_0"] = rangeOf(2000.0, 2200.0);

	const auto rows = printTable(deviceJson);
	CHECK(valueOf(rows, "Samples") == "2 (100 ms interval)");
	CHECK(findRow(rows, "Samples") == findRow(rows, "Elapsed Time (seconds)") + 1);
	CHECK(valueOf(rows, "GPU Frequency (MHz)") == "Tile 0: avg: 2000, min: 2000, max: 2000, current: 2000");
	CHECK(valueOf(rows, "GPU Frequency Range (MHz)") == "Tile 0: 2000 - 2200");
	CHECK(findRow(rows, "GPU Frequency Range (MHz)") == findRow(rows, "GPU Frequency (MHz)") + 1);
}

TEST_CASE("stats table: every tile gets a range row in numeric tile order, only the first one labelled")
{
	nlohmann::ordered_json deviceJson;
	auto &rangeJson = deviceJson["frequency"]["gpu_frequency_range_mhz"];
	rangeJson["tile_10"] = rangeOf(300.0, 1000.0);
	rangeJson["tile_2"] = rangeOf(1200.0, 2400.0);
	rangeJson["tile_0"] = rangeOf(2000.0, 2200.0);

	const auto rows = printTable(deviceJson);
	const size_t first = findRow(rows, "GPU Frequency Range (MHz)");
	REQUIRE(first + 3 < rows.size());
	CHECK(valueOf(rows, "GPU Frequency Range (MHz)") == "Tile 0: 2000 - 2200");
	CHECK(rows[first + 1] == "Tile 2: 1200 - 2400");
	CHECK(rows[first + 2] == "Tile 10: 300 - 1000");
	CHECK(rows[first + 3].starts_with("Media Frequency (MHz)"));
}

TEST_CASE("stats table: N/A without a window or range, and malformed range entries are skipped")
{
	const auto empty = printTable(nlohmann::ordered_json::object());
	CHECK(valueOf(empty, "Samples") == "N/A");
	CHECK(valueOf(empty, "GPU Frequency Range (MHz)") == "N/A");

	nlohmann::ordered_json deviceJson;
	deviceJson["sampling"] = {{"samples", "2"}, {"interval_ms", 100}};
	auto &rangeJson = deviceJson["frequency"]["gpu_frequency_range_mhz"];
	for (const char *key : {"tile_x", "tile_1x", "tile_", "tile_-1", "gpu"}) {
		rangeJson[key] = rangeOf(1.0, 2.0);
	}
	rangeJson["tile_2"] = "2000-2200";
	rangeJson["tile_3"] = {{"min", 2000.0}};
	rangeJson["tile_4"] = {{"min", "2000"}, {"max", "2200"}};
	const auto malformed = printTable(deviceJson);
	CHECK(valueOf(malformed, "Samples") == "N/A");
	CHECK(valueOf(malformed, "GPU Frequency Range (MHz)") == "N/A");

	rangeJson["tile_5"] = rangeOf(400.0, 2400.0);
	const auto rows = printTable(deviceJson);
	const size_t range = findRow(rows, "GPU Frequency Range (MHz)");
	CHECK(valueOf(rows, "GPU Frequency Range (MHz)") == "Tile 5: 400 - 2400");
	REQUIRE(range + 1 < rows.size());
	CHECK(rows[range + 1].starts_with("Media Frequency (MHz)"));
}

TEST_CASE("stats table reads back what the JSON helpers wrote")
{
	nlohmann::ordered_json deviceJson;
	cmdStats::populateSamplingJson(5, std::chrono::milliseconds{200}, deviceJson);
	cmdStats::populateGpuFrequencyRangeJson({{0, {2000.0, 2200.0}}}, deviceJson);

	const auto rows = printTable(deviceJson);
	CHECK(valueOf(rows, "Samples") == "5 (200 ms interval)");
	CHECK(valueOf(rows, "GPU Frequency Range (MHz)") == "Tile 0: 2000 - 2200");
}

#else

int main() { return 0; }

#endif
