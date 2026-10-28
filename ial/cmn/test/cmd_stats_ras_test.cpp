/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

/**
 * @file cmd_stats_ras_test.cpp
 * @brief Unit tests for the RAS error counters of `xpu-smi stats -r` (cmd_stats.cpp).
 *
 * A default-constructed device has a RAS HAL without error sets, so collectRasCounters() takes
 * the path of a device without RAS support with no GPU or Level Zero handle.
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

#ifdef INFO
#undef INFO
#endif

#include <memory>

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
	void emit(const LogRecord &record) override
	{
		captured += std::string(record.prefix);
		captured += std::string(record.msg);
	}

	void sync() noexcept override {}

	[[nodiscard]] const std::string &str() const noexcept { return captured; }
};

/// What collectRasCounters() returned and logged.
struct RasCollection
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	DeviceMetrics metrics;
	std::string log;
};

/**
 * @brief Collects the RAS counters of @p d at log level @p level, capturing the log.
 *
 * Restores the previous log level and the default sinks afterwards, so tests stay independent.
 */
RasCollection collectAt(devInfo &d, LogLevel level)
{
	const LogLevel saved = Logger::getLevel();
	auto sink = std::make_shared<CaptureSink>();
	Logger::setLevel(level);
	Logger::instance().setSink(sink);

	RasCollection out;
	out.result = cmdStats::collectRasCounters(&d, out.metrics);

	Logger::instance().setSink(nullptr);
	Logger::setLevel(saved);
	out.log = sink->str();
	return out;
}

} // namespace

TEST_CASE("collectRasCounters: a device without RAS error sets adds no counters and logs no error")
{
	device dev; // default-constructed; safe without calling device::init()
	devInfo di{0, &dev, nullptr, nullptr};

	// At xpu-smi's default level the stats YAML suite fails a stats -r case on the ZE_RESULT_ name,
	// and a device without RAS error sets should log no [Error] line either.
	const auto atDefault = collectAt(di, LogLevel::INFO);
	CHECK(atDefault.result == ZE_RESULT_SUCCESS);
	CHECK(atDefault.metrics.rasCounters.empty());
	CHECK(atDefault.log.find("[Error]") == std::string::npos);
	CHECK(atDefault.log.find("ZE_RESULT_") == std::string::npos);

	// The reason is still logged, at debug level.
	const auto atDebug = collectAt(di, LogLevel::DBG);
	CHECK(atDebug.result == ZE_RESULT_SUCCESS);
	CHECK(atDebug.metrics.rasCounters.empty());
	CHECK(atDebug.log.find("[Error]") == std::string::npos);
	CHECK(atDebug.log.find("[DBG] RAS error state not supported for device 0.") != std::string::npos);
}

#else

int main() { return 0; }

#endif
