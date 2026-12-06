/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Mode metrics: the scheduler, persistence and addressing modes, queried from the HAL at getter time with no
 * MetricCache.
 */

#include "mode.h"
#include "device.h"
#include "metrics_registry.h"
#include "ze_api.h"
#include "zes_api.h"
#include <array>
#include <span>
#include <string>

namespace metrics::mode {

namespace {

/**
 * @brief Reads the mode of the scheduler that describes the device as a whole.
 *
 * @param[in]  d   Device to query.
 * @param[out] out Set to the mode name. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   The mode was read.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The scheduler HAL is unavailable or the device exposes no scheduler.
 * @retval Other                               Any error from the scheduler HAL.
 */
ze_result_t schedulerModeGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *sched = d.dev->getScheduler();
	if (sched == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	zes_sched_mode_t current{};
	if (auto const result = sched->getDeviceMode(current); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	out = std::string{schedulerModeName(current)};
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Reads whether the device is kept out of standby, from its device-level standby domain.
 *
 * Reports the mode the user set: a NEVER this process forced for telemetry sampling is not shown.
 *
 * @param[in]  d   Device to query.
 * @param[out] out Set to the persistence mode name. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   The mode was read.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The standby HAL is unavailable or the device exposes no standby domain.
 * @retval Other                               Any error from the standby HAL.
 */
ze_result_t persistenceModeGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	auto *sb = d.dev->getStandby();
	if (sb == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	zes_standby_promo_mode_t current{};
	if (auto const result = sb->getDeviceMode(current); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	out = std::string{persistenceModeName(current)};
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Reads whether the device can access system allocator memory, from the compute runtime.
 *
 * @param[in]  d   Device to query.
 * @param[out] out Set to the addressing mode name. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS             The mode was read.
 * @retval ZE_RESULT_ERROR_UNINITIALIZED The run has no compute runtime for this device.
 * @retval Other                         Any error from zeDeviceGetMemoryAccessProperties().
 */
ze_result_t addressingModeGetter(devInfo &d, MetricValue &out, const MetricCache &)
{
	ze_device_memory_access_properties_t props{};
	if (auto const result = d.dev->getComputeMemAccessProps(d.deviceHdl, props); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	out = std::string{addressingModeName(props.sharedSystemAllocCapabilities)};
	return ZE_RESULT_SUCCESS;
}

constexpr auto MODE_METRICS = std::to_array<QueryMetric>({
	{
		.name = "scheduler.mode",
		.unit = "",
		.description = "Scheduler mode of the device (timeout/timeslice/exclusive)",
		.source = MetricSource::Static,
		.groups = MetricGroup::COMPUTE,
		.getter = schedulerModeGetter,
	},
	{
		.name = "persistence.mode",
		.unit = "",
		.description = "Whether the device is kept out of standby (enabled) or may enter it when idle (disabled)",
		.source = MetricSource::Static,
		.groups = MetricGroup::IDENTITY,
		.getter = persistenceModeGetter,
	},
	{
		.name = "addressing.mode",
		.unit = "",
		.description = "How the device addresses system memory: HMM when it can access system allocator memory, "
					   "None otherwise",
		.source = MetricSource::Static,
		.groups = MetricGroup::IDENTITY,
		.readsCoreApi = true,
		.getter = addressingModeGetter,
	},
});

} // namespace

std::span<const QueryMetric> getModeMetrics() noexcept { return MODE_METRICS; }

} // namespace metrics::mode
