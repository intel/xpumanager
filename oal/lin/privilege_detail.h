/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef OAL_LIN_PRIVILEGE_DETAIL_H
#define OAL_LIN_PRIVILEGE_DETAIL_H

#include "privilege.h"
#include <cstdint>
#include <istream>
#include <optional>
#include <string_view>
#include <vector>

/// The policy behind currentPrivileges(), split from the I/O so tests can drive it directly.
namespace privilege_detail {

/// What the kernel checks for this process, gathered once.
struct Credentials
{
	std::uint32_t euid{};
	std::vector<std::uint32_t> groups;	  ///< effective gid and supplementary groups of this process
	std::optional<std::uint64_t> capEff;  ///< effective capability mask; nullopt when unreadable
	std::optional<std::uint32_t> xpumGid; ///< gid of the 'xpum' group, if it exists
	std::optional<int> xeObservation;	  ///< dev.xe.observation_paranoid, if present
	std::optional<int> i915PerfStream;	  ///< dev.i915.perf_stream_paranoid, if present
	std::optional<int> perfEventParanoid; ///< kernel.perf_event_paranoid, if readable
};

/**
 * @brief Maps credentials to the capabilities they grant.
 *
 * @param[in] c  Credentials of the process to evaluate.
 * @return The capabilities held.
 */
[[nodiscard]] Privilege evaluate(const Credentials &c);

/**
 * @brief Whether credentials allow an observation stream on a device driven by @p driver.
 *
 * @param[in] c      Credentials of the process.
 * @param[in] driver The kernel driver bound to the device, e.g. "xe" or "i915".
 *
 * @retval true  perfmon_capable(), or @p driver's paranoid knob is 0.
 * @retval false Otherwise, including a driver with no observation knob.
 */
[[nodiscard]] bool canObserve(const Credentials &c, std::string_view driver);

/**
 * @brief Reads the CapEff mask from /proc/<pid>/status content.
 *
 * @param[in] status  Stream positioned at the start of the status text.
 * @retval mask       The hexadecimal CapEff value.
 * @retval nullopt    No CapEff line, or its value is not hexadecimal.
 */
[[nodiscard]] std::optional<std::uint64_t> parseCapEff(std::istream &status);

} // namespace privilege_detail

#endif // OAL_LIN_PRIVILEGE_DETAIL_H
