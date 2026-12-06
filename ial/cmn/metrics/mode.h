/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Mode metrics: how the device is configured to schedule work, whether it may enter standby, and how
 * it addresses system memory.
 */

#pragma once

#include "metrics_registry.h"
#include "ze_api.h"
#include "zes_api.h"
#include <span>
#include <string_view>

namespace metrics::mode {

/**
 * @brief Name a scheduler mode for display, in the words the config command uses.
 *
 * @param[in] schedulerMode The mode the driver reported.
 *
 * @return "timeout", "timeslice" or "exclusive"; "unknown" for any other mode, including the deprecated one.
 */
[[nodiscard]] constexpr std::string_view schedulerModeName(zes_sched_mode_t schedulerMode) noexcept
{
	switch (schedulerMode) {
	case ZES_SCHED_MODE_TIMEOUT:
		return "timeout";
	case ZES_SCHED_MODE_TIMESLICE:
		return "timeslice";
	case ZES_SCHED_MODE_EXCLUSIVE:
		return "exclusive";
	default:
		return "unknown";
	}
}

/**
 * @brief Name the persistence mode a standby promotion mode stands for.
 *
 * A device that never enters standby stays in D0 (power/control "on") with no clients, which is
 * what persistence mode means; the default mode lets it drop to a lower power state when idle
 * (power/control "auto").
 *
 * @param[in] standbyMode The standby promotion mode the driver reported.
 *
 * @return "Enabled" for NEVER, "Disabled" for DEFAULT; "unknown" for any other mode.
 */
[[nodiscard]] constexpr std::string_view persistenceModeName(zes_standby_promo_mode_t standbyMode) noexcept
{
	switch (standbyMode) {
	case ZES_STANDBY_PROMO_MODE_NEVER:
		return "Enabled";
	case ZES_STANDBY_PROMO_MODE_DEFAULT:
		return "Disabled";
	default:
		return "unknown";
	}
}

/**
 * @brief Name the addressing mode the shared system allocation capabilities stand for.
 *
 * A device that can access memory from the system allocator (malloc, new, mmap) at all shares the
 * host's address space through heterogeneous memory management (HMM). Bits outside the four
 * capability flags the spec defines do not count.
 *
 * @param[in] sharedSystemCaps ze_device_memory_access_properties_t::sharedSystemAllocCapabilities.
 *
 * @return "HMM" when any of RW, ATOMIC, CONCURRENT or CONCURRENT_ATOMIC is set; "None" otherwise.
 */
[[nodiscard]] constexpr std::string_view addressingModeName(ze_memory_access_cap_flags_t sharedSystemCaps) noexcept
{
	constexpr ze_memory_access_cap_flags_t HMM_CAPS = ZE_MEMORY_ACCESS_CAP_FLAG_RW | ZE_MEMORY_ACCESS_CAP_FLAG_ATOMIC |
													  ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT |
													  ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT_ATOMIC;
	return (sharedSystemCaps & HMM_CAPS) != 0 ? "HMM" : "None";
}

[[nodiscard]] std::span<const QueryMetric> getModeMetrics() noexcept;

} // namespace metrics::mode
