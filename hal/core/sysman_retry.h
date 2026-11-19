/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Retry of Sysman calls that report ZE_RESULT_NOT_READY.
 *
 * Sysman returns ZE_RESULT_NOT_READY when a sysfs read fails with EAGAIN: the kernel declined
 * the read for now, for example because the xe pcode mailbox was busy, rather than reporting a
 * fault. The call is expected to be made again.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <concepts>
#include <functional>
#include <thread>
#include <type_traits>
#include <ze_api.h>

namespace sysman_retry {

/** Calls made before a result of ZE_RESULT_NOT_READY is returned to the caller. */
inline constexpr unsigned NOT_READY_ATTEMPTS = 3;

/** Pause before each repeated call, so it does not land in the access that was declined. */
inline constexpr auto NOT_READY_PAUSE = std::chrono::milliseconds{10};

/**
 * @brief Makes a Sysman call again while it returns ZE_RESULT_NOT_READY.
 *
 * @param[in] call     The call; makes one Sysman request and returns its result.
 * @param[in] attempts Most calls made; 0 is taken as 1.
 * @param[in] pause    Wait before each repeated call; zero in unit tests.
 *
 * @return The first result other than ZE_RESULT_NOT_READY, or ZE_RESULT_NOT_READY when every
 *         call returned it.
 */
template <typename F>
	requires std::invocable<F &> && std::same_as<std::invoke_result_t<F &>, ze_result_t>
ze_result_t callUntilReady(F &&call, unsigned attempts = NOT_READY_ATTEMPTS,
						   std::chrono::microseconds pause = NOT_READY_PAUSE)
{
	attempts = std::max(attempts, 1U);
	ze_result_t result = ZE_RESULT_NOT_READY;
	for (unsigned attempt = 0; attempt < attempts; ++attempt) {
		if (attempt > 0 && pause.count() > 0) {
			std::this_thread::sleep_for(pause);
		}
		result = std::invoke(call);
		if (result != ZE_RESULT_NOT_READY) {
			break;
		}
	}
	return result;
}

} // namespace sysman_retry
