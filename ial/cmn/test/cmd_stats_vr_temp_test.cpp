/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

/**
 * @file cmd_stats_vr_temp_test.cpp
 * @brief Unit tests for the voltage-regulator temperature output of `xpu-smi stats`.
 *
 * Covers:
 *  - addVrTemperatureJson(): the tile-level fields come from the VOLTAGE_REGULATOR (maximum)
 *    sensor only, never from the samples of the individual sensors
 *  - addVrTemperatureJson(): every individual sensor on a tile gets its own sensor_N entry,
 *    numbered from 1 in sensor order, per tile
 *  - addVrTemperatureJson(): a device with only the maximum sensor keeps the former output
 *  - StatsTextPrinter::print(): the tile row is followed by one row per sensor
 */

// The clang-tidy CI step builds its compilation database from a default-options
// build, which excludes test targets, so doctest's include path is absent there and
// the file would fail to parse. Guard the body so that configuration lints an empty
// translation unit instead of reporting a hard error.
#if __has_include(<doctest/doctest.h>)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

// INFO may be defined by ze_api / level-zero headers; doctest also defines it.
// Undefine before including project headers to avoid the macro clash.
#ifdef INFO
#undef INFO
#endif

// progName is an extern defined by the CLI executable; provide a stub for tests.
#include <string>
std::string progName = "test";

#include "cmd_stats.h"
#include "utility/logger/log_record.h"
#include "utility/logger/logger.h"
#include "utility/logger/sink_base.h"

#ifdef INFO
#undef INFO
#endif

#include <cmath>
#include <memory>
#include <nlohmann/json.hpp>

namespace {

/**
 * @brief In-memory sink capturing every message body.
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

/// Renders `json` through StatsTextPrinter and returns the output.
std::string render(nlohmann::ordered_json json)
{
	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setSink(sink);

	StatsTextPrinter printer;
	printer.print(&json);

	Logger::instance().setSink(nullptr);
	return sink->str();
}

/**
 * @brief Metrics of one tile with a VR maximum sensor and two individual VR sensors.
 *
 * The maximum sensor follows the hotter individual sensor, as a driver reports it. Pooling
 * all samples would give avg 48 and min 44; the maximum sensor alone gives avg 51 and min 50.
 */
DeviceMetrics twoSensorsOnTile0()
{
	DeviceMetrics metrics;
	metrics.vrTempPerTile[0] = {50.0, 52.0};
	metrics.vrTempPerSensor[8] = {44.0, 46.0};
	metrics.vrTempPerSensor[9] = {50.0, 52.0};
	metrics.vrSensorTileIds[8] = 0;
	metrics.vrSensorTileIds[9] = 0;
	return metrics;
}

nlohmann::ordered_json vrJson(const DeviceMetrics &metrics)
{
	nlohmann::ordered_json deviceJson;
	cmdStats::addVrTemperatureJson(metrics, deviceJson);
	return deviceJson;
}

} // namespace

// --- JSON --------------------------------------------------------------------

TEST_CASE("addVrTemperatureJson: tile-level fields come from the VR maximum sensor only")
{
	const auto tile = vrJson(twoSensorsOnTile0())["temperature"]["vr_celsius"]["tile_0"];

	CHECK(tile["avg"].get<double>() == doctest::Approx(51.0));
	CHECK(tile["min"].get<double>() == doctest::Approx(50.0));
	CHECK(tile["max"].get<double>() == doctest::Approx(52.0));
	CHECK(tile["current"].get<double>() == doctest::Approx(52.0));
}

TEST_CASE("addVrTemperatureJson: every VR sensor on a tile gets its own sensor_N entry")
{
	const auto tile = vrJson(twoSensorsOnTile0())["temperature"]["vr_celsius"]["tile_0"];

	REQUIRE(tile.contains("sensor_1"));
	REQUIRE(tile.contains("sensor_2"));
	CHECK_FALSE(tile.contains("sensor_3"));

	CHECK(tile["sensor_1"]["avg"].get<double>() == doctest::Approx(45.0));
	CHECK(tile["sensor_1"]["min"].get<double>() == doctest::Approx(44.0));
	CHECK(tile["sensor_1"]["max"].get<double>() == doctest::Approx(46.0));
	CHECK(tile["sensor_1"]["current"].get<double>() == doctest::Approx(46.0));
	CHECK(tile["sensor_2"]["avg"].get<double>() == doctest::Approx(51.0));
	CHECK(tile["sensor_2"]["current"].get<double>() == doctest::Approx(52.0));
}

TEST_CASE("addVrTemperatureJson: sensors are numbered from 1 per tile, in sensor order")
{
	DeviceMetrics metrics;
	metrics.vrTempPerSensor[7] = {41.0};
	metrics.vrTempPerSensor[3] = {40.0};
	metrics.vrTempPerSensor[5] = {60.0};
	metrics.vrSensorTileIds[7] = 0;
	metrics.vrSensorTileIds[3] = 0;
	metrics.vrSensorTileIds[5] = 1;

	const auto vr = vrJson(metrics)["temperature"]["vr_celsius"];

	CHECK(vr["tile_0"]["sensor_1"]["current"].get<double>() == doctest::Approx(40.0));
	CHECK(vr["tile_0"]["sensor_2"]["current"].get<double>() == doctest::Approx(41.0));
	CHECK(vr["tile_1"]["sensor_1"]["current"].get<double>() == doctest::Approx(60.0));
	CHECK_FALSE(vr["tile_1"].contains("sensor_2"));
}

TEST_CASE("addVrTemperatureJson: a sensor without valid samples is skipped without a gap")
{
	DeviceMetrics metrics = twoSensorsOnTile0();
	metrics.vrTempPerSensor[2] = {std::nan("")};
	metrics.vrSensorTileIds[2] = 0;

	const auto tile = vrJson(metrics)["temperature"]["vr_celsius"]["tile_0"];

	CHECK(tile["sensor_1"]["current"].get<double>() == doctest::Approx(46.0));
	CHECK(tile["sensor_2"]["current"].get<double>() == doctest::Approx(52.0));
	CHECK_FALSE(tile.contains("sensor_3"));
}

TEST_CASE("addVrTemperatureJson: only the VR maximum sensor keeps the former output")
{
	DeviceMetrics metrics;
	metrics.vrTempPerTile[0] = {41.0};

	const auto tile = vrJson(metrics)["temperature"]["vr_celsius"]["tile_0"];

	CHECK(tile.size() == 4);
	CHECK(tile["avg"].get<double>() == doctest::Approx(41.0));
	CHECK(tile["current"].get<double>() == doctest::Approx(41.0));
}

TEST_CASE("addVrTemperatureJson: no VR samples add no vr_celsius entry")
{
	CHECK_FALSE(vrJson(DeviceMetrics{}).contains("temperature"));
}

// --- Text --------------------------------------------------------------------

TEST_CASE("StatsTextPrinter: the VR tile row is followed by one row per sensor")
{
	const std::string out = render(vrJson(twoSensorsOnTile0()));

	const size_t tileRow = out.find("Tile 0: avg: 51, min: 50, max: 52, current: 52");
	const size_t sensor1 = out.find("Tile 0 Sensor 1: avg: 45, min: 44, max: 46, current: 46");
	const size_t sensor2 = out.find("Tile 0 Sensor 2: avg: 51, min: 50, max: 52, current: 52");

	REQUIRE(tileRow != std::string::npos);
	REQUIRE(sensor1 != std::string::npos);
	REQUIRE(sensor2 != std::string::npos);
	CHECK(tileRow < sensor1);
	CHECK(sensor1 < sensor2);
	CHECK(out.find("Tile 0 Sensor 3") == std::string::npos);
}

TEST_CASE("StatsTextPrinter: no VR data prints N/A")
{
	const std::string out = render(nlohmann::ordered_json::object());

	const size_t label = out.find("GPU VR Temperature");
	REQUIRE(label != std::string::npos);
	const std::string row = out.substr(label, out.find('\n', label) - label);
	CHECK(row.find("N/A") != std::string::npos);
}

#endif // __has_include(<doctest/doctest.h>)
