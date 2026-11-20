/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Mode metrics: how the device is configured to schedule work and whether it may enter standby.
 */

#pragma once

#include "metrics_registry.h"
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

[[nodiscard]] std::span<const QueryMetric> getModeMetrics() noexcept;

} // namespace metrics::mode
