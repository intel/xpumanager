/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Unit tests for the temperature query fields that read the temperature HAL, on the fake device of
 * hal/core/test/fake_temperature_sysman.h, so the test needs no GPU.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#ifdef INFO
#undef INFO
#endif

#include "device.h"
#include "hal/core/test/fake_temperature_sysman.h"
#include "metrics_registry.h"

#include <optional>
#include <string>
#include <vector>

using namespace metrics;

namespace {

/** @brief What a field reads on the fake device: its result and value. */
struct Reading
{
	ze_result_t result;
	std::string value;
};

/**
 * @brief Reads field @p name on a fake device with @p sensors, each reporting @p maxTemperature.
 *
 * @param [in] name           The query field.
 * @param [in] sensors        The sensors of the fake device.
 * @param [in] maxTemperature The maximum every sensor reports; negative for none.
 * @return The getter's result and the value it wrote, "untouched" where it wrote none.
 */
Reading read(std::string_view name, const std::vector<fake_sysman::TemperatureSensor> &sensors, double maxTemperature)
{
	fake_sysman::setTemperatureSensors(sensors);
	fake_sysman::setMaxTemperature(maxTemperature);
	device dev;
	REQUIRE(dev.getTemperature()->init(fake_sysman::device()) == ZE_RESULT_SUCCESS);
	devInfo info{0, &dev, nullptr, fake_sysman::device()};

	const auto field = findMetric(name);
	REQUIRE(field.has_value());
	const MetricCache cache;
	MetricValue out = "untouched";
	const auto result = field->getter(info, out, cache);
	return {result, out};
}

} // namespace

TEST_CASE("temperature.gpu.tlimit is a Live TEMPERATURE field in degrees Celsius")
{
	const auto field = findMetric("temperature.gpu.tlimit");
	REQUIRE(field.has_value());
	CHECK(field->unit == "C");
	CHECK(field->source == MetricSource::Live);
	CHECK(field->groups == MetricGroup::TEMPERATURE);
	CHECK(field->inputs == MetricInput::NONE);
}

// The fake device has no configured thresholds, so xpu-smi's default throttle threshold applies:
// 105 C, as configured for CRI.

TEST_CASE("temperature.gpu.tlimit is the throttle threshold minus the current GPU temperature")
{
	SUBCASE("below the limit, as on a CRI at 82.5 C")
	{
		const auto r = read("temperature.gpu.tlimit", {{ZES_TEMP_SENSORS_GPU, ZE_RESULT_SUCCESS, 82.5}}, 125.0);
		CHECK(r.result == ZE_RESULT_SUCCESS);
		CHECK(r.value == "22.50");
	}
	SUBCASE("above the limit reads negative")
	{
		const auto r = read("temperature.gpu.tlimit", {{ZES_TEMP_SENSORS_GPU, ZE_RESULT_SUCCESS, 107.0}}, 125.0);
		CHECK(r.result == ZE_RESULT_SUCCESS);
		CHECK(r.value == "-2.00");
	}
	SUBCASE("only the GPU sensor counts")
	{
		const auto r =
			read("temperature.gpu.tlimit",
				 {{ZES_TEMP_SENSORS_MEMORY, ZE_RESULT_SUCCESS, 90.0}, {ZES_TEMP_SENSORS_GPU, ZE_RESULT_SUCCESS, 30.5}},
				 125.0);
		CHECK(r.result == ZE_RESULT_SUCCESS);
		CHECK(r.value == "74.50");
	}
	SUBCASE("the driver's maximum is not the limit")
	{
		for (const double maxTemperature : {125.0, 135.0, -1.0}) {
			const auto r =
				read("temperature.gpu.tlimit", {{ZES_TEMP_SENSORS_GPU, ZE_RESULT_SUCCESS, 82.5}}, maxTemperature);
			CHECK(r.result == ZE_RESULT_SUCCESS);
			CHECK(r.value == "22.50");
		}
	}
}

TEST_CASE("temperature.gpu.tlimit has no value without a reading")
{
	SUBCASE("the sensor cannot be read, as without root")
	{
		const auto r = read("temperature.gpu.tlimit",
							{{ZES_TEMP_SENSORS_GPU, ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS, 99.0}}, 125.0);
		CHECK(r.result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS);
		CHECK(r.value == "untouched");
	}
	SUBCASE("the device has no GPU sensor")
	{
		const auto r = read("temperature.gpu.tlimit", {{ZES_TEMP_SENSORS_GLOBAL, ZE_RESULT_SUCCESS, 50.0}}, 125.0);
		CHECK(r.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK(r.value == "untouched");
	}
}
