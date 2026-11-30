/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Temperature metrics: GPU core, memory, and composite temperatures.
 * Getters call the HAL directly — no MetricCache involvement.
 */

#include "temperature_metrics.h"
#include "device.h"
#include "metrics_registry.h"
#include "ze_api.h"
#include <temperature.h>
#include <array>
#include "utility/compat/format.h"
#include <span>
#include <string>

namespace metrics::temperature {

namespace {

// Getter template: each specialization is a unique function pointer — no capture, no heap.
template <ze_result_t (::temperature::*Fn)(double *)>
ze_result_t tempGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *t = d.dev->getTemperature();
	if (t == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	auto val = 0.0;
	const auto r = (t->*Fn)(&val);
	if (r == ZE_RESULT_SUCCESS) {
		out = xpum::compat::format("{:.2f}", val);
	}
	return r;
}

constexpr auto gpu = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.gpu",
				.unit = "C",
				.description =
					"GPU core temperature per tile or device; device-level is the tile average for multi-tile GPUs",
				.source = MetricSource::Live,
				.groups = MetricGroup::TEMPERATURE,
				.getter = tempGetter<&::temperature::getCoreTemp>};

constexpr auto mem = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.memory",
				.unit = "C",
				.description =
					"GPU memory temperature per tile or device; device-level is the tile average for multi-tile GPUs",
				.source = MetricSource::Live,
				.groups = MetricGroup::TEMPERATURE,
				.getter = tempGetter<&::temperature::getMemoryTemp>};

constexpr auto composite = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.composite",
				.unit = "C",
				.description = "GPU composite temperature; reports the first matching sensor",
				.source = MetricSource::Live,
				.groups = MetricGroup::TEMPERATURE,
				.getter = tempGetter<&::temperature::getCompositeTemp>};

/** @brief Reads the GPU core throttle threshold, for thresholdGetter(). */
ze_result_t readGpuThrottle(::temperature &t, zes_device_handle_t device, uint32_t *degrees)
{
	uint32_t shutdown = 0;
	return t.getCoreThreshold(device, degrees, &shutdown);
}

/** @brief Reads the GPU core shutdown threshold, for thresholdGetter(). */
ze_result_t readGpuShutdown(::temperature &t, zes_device_handle_t device, uint32_t *degrees)
{
	uint32_t throttle = 0;
	return t.getCoreThreshold(device, &throttle, degrees);
}

/** @brief Reads the memory throttle threshold, for thresholdGetter(). Memory has no shutdown threshold. */
ze_result_t readMemoryThrottle(::temperature &t, zes_device_handle_t, uint32_t *degrees)
{
	return t.getMemoryThreshold(degrees);
}

/**
 * @brief Reads one of the temperature thresholds configured for the device.
 *
 * These come from the device's configured thresholds, the ones the health check compares
 * against, not from a sensor. A threshold that was not filled in reads as zero and is unsupported.
 *
 * @tparam READ Reads the threshold, in degrees Celsius, from the temperature HAL.
 *
 * @param[in]  d   Device to query.
 * @param[out] out Set to the threshold in degrees Celsius. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   The threshold is known.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No temperature HAL, or the threshold was not filled in.
 * @retval Other                               Any error from the temperature HAL.
 */
template <ze_result_t (*READ)(::temperature &, zes_device_handle_t, uint32_t *)>
ze_result_t thresholdGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *t = d.dev->getTemperature();
	if (t == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	uint32_t degrees = 0;
	if (const auto r = READ(*t, d.zesDeviceHdl, &degrees); r != ZE_RESULT_SUCCESS) {
		return r;
	}
	if (degrees == 0U) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	out = xpum::compat::format("{}", degrees);
	return ZE_RESULT_SUCCESS;
}

constexpr auto gpuThrottle = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.gpu.threshold.throttle",
				.unit = "C",
				.description = "Configured GPU core temperature at which the clock is throttled",
				.source = MetricSource::Static,
				.groups = MetricGroup::TEMPERATURE,
				.getter = thresholdGetter<readGpuThrottle>};

constexpr auto gpuShutdown = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.gpu.threshold.shutdown",
				.unit = "C",
				.description = "Configured GPU core temperature at which the device shuts down",
				.source = MetricSource::Static,
				.groups = MetricGroup::TEMPERATURE,
				.getter = thresholdGetter<readGpuShutdown>};

constexpr auto memThrottle = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.memory.threshold.throttle",
				.unit = "C",
				.description = "Configured GPU memory temperature at which the clock is throttled",
				.source = MetricSource::Static,
				.groups = MetricGroup::TEMPERATURE,
				.getter = thresholdGetter<readMemoryThrottle>};

/**
 * @brief Reads the maximum operating temperature of one sensor type.
 *
 * @tparam TYPE The sensor type.
 *
 * @retval ZE_RESULT_SUCCESS                   @p out holds the maximum in Celsius.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No temperature HAL, or no sensor of @p TYPE reports one.
 */
template <zes_temp_sensors_t TYPE> ze_result_t maxTempGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *t = d.dev->getTemperature();
	if (t == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	auto val = 0.0;
	const auto r = t->getMaxTemp(TYPE, &val);
	if (r == ZE_RESULT_SUCCESS) {
		out = xpum::compat::format("{:.0f}", val);
	}
	return r;
}

constexpr auto gpuMax = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.gpu.max",
				.unit = "C",
				.description = "Highest temperature the driver says the GPU sensor can operate at",
				.source = MetricSource::Static,
				.groups = MetricGroup::TEMPERATURE,
				.getter = maxTempGetter<ZES_TEMP_SENSORS_GPU>};

constexpr auto memMax = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.memory.max",
				.unit = "C",
				.description = "Highest temperature the driver says the memory sensor can operate at",
				.source = MetricSource::Static,
				.groups = MetricGroup::TEMPERATURE,
				.getter = maxTempGetter<ZES_TEMP_SENSORS_MEMORY>};

/**
 * @brief Reads how many degrees the GPU core is below the temperature at which its clock is throttled (T.Limit).
 *
 * The limit is the configured throttle threshold reported by the device, the one
 * temperature.gpu.threshold.throttle reads. Not the driver's maximum, temperature.gpu.max, which
 * may be the shutdown point. The result is negative once the GPU is above the limit.
 *
 * @param[in]  d   Device to query.
 * @param[out] out Set to the headroom in degrees Celsius. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   Both the threshold and the current temperature are known.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No temperature HAL, no GPU sensor, or the threshold was
 *                                             not filled in.
 * @retval Other                               As temperature::getCoreThreshold() or
 *                                             temperature::getCoreTemp(): the sensor could not be read.
 */
ze_result_t tLimitGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *t = d.dev->getTemperature();
	if (t == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	uint32_t throttle = 0;
	uint32_t shutdown = 0;
	if (const auto r = t->getCoreThreshold(d.zesDeviceHdl, &throttle, &shutdown); r != ZE_RESULT_SUCCESS) {
		return r;
	}
	if (throttle == 0U) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	auto current = 0.0;
	if (const auto r = t->getCoreTemp(&current); r != ZE_RESULT_SUCCESS) {
		return r;
	}
	out = xpum::compat::format("{:.2f}", static_cast<double>(throttle) - current);
	return ZE_RESULT_SUCCESS;
}

constexpr auto gpuTLimit = // NOLINT(readability-identifier-naming)
	QueryMetric{.name = "temperature.gpu.tlimit",
				.unit = "C",
				.description = "Degrees the GPU core is below the temperature at which its clock is throttled "
							   "(temperature.gpu.threshold.throttle minus temperature.gpu); negative above it",
				.source = MetricSource::Live,
				.groups = MetricGroup::TEMPERATURE,
				.getter = tLimitGetter};

constexpr auto ALL =
	std::to_array<QueryMetric>({gpu, mem, composite, gpuThrottle, gpuShutdown, memThrottle, gpuMax, memMax, gpuTLimit});

} // namespace

std::span<const QueryMetric> getTemperatureMetrics() noexcept { return ALL; }

} // namespace metrics::temperature
