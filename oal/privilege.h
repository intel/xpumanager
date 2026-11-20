/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef OAL_PRIVILEGE_H
#define OAL_PRIVILEGE_H

#include "utility/bitmask_enum.h"
#include <cstdint>
#include <string>
#include <string_view>

/**
 * @brief A distinct kind of privilege a command may depend on; also a set of them.
 *
 * Each is granted by a different mechanism, so a user can hold one and not another; combine
 * with `|`. Capability below is a different thing: one kernel capability bit, for saying why a
 * single value could not be read. PerfObserve, for one, is held through CAP_PERFMON or through
 * a sysctl, while Capability::Perfmon is the bit alone.
 */
enum class Privilege : std::uint8_t
{
	NONE = 0,
	Admin = 1U << 0,	   ///< root or the 'xpum' group: sysman writes, VF create/remove, cold reset
	PerfObserve = 1U << 1, ///< GPU observation (OA) streams: EU metrics
	PerfEvents = 1U << 2,  ///< system-wide perf events: the GPU PMU behind VF engine utilisation
	ALL = Admin | PerfObserve | PerfEvents,
};

consteval bool enableBitmaskOperators(Privilege) { return true; }

/**
 * @brief The privileges in @p need that @p held does not include.
 *
 * @param[in] held What the user holds.
 * @param[in] need What an invocation needs.
 *
 * @retval missing The difference; Privilege::NONE when @p held covers @p need.
 */
[[nodiscard]] constexpr Privilege missing(Privilege held, Privilege need) noexcept { return need & ~held; }

/**
 * @brief Reports which capabilities the calling process holds.
 *
 * Makes no driver calls, so it is safe to call before any Level Zero
 * initialisation. A source that cannot be read counts as "not held". This is
 * a pre-check: the kernel can still deny an operation the result says is
 * permitted (LSMs, device node permissions).
 *
 * On Windows every capability is reported as held.
 *
 * @return The capabilities held.
 */
[[nodiscard]] Privilege currentPrivileges();

/** A Linux capability a read can need, for saying why a value is missing. */
enum class Capability : std::uint8_t
{
	SysAdmin, ///< CAP_SYS_ADMIN: PCI configuration space past its first 64 bytes, among others
	Perfmon,  ///< CAP_PERFMON: the engine busyness counters
};

/**
 * @brief The capability's name as the kernel spells it, e.g. "CAP_SYS_ADMIN".
 *
 * @param[in] cap The capability.
 *
 * @retval name The name.
 */
[[nodiscard]] constexpr std::string_view capabilityName(Capability cap) noexcept
{
	return cap == Capability::SysAdmin ? "CAP_SYS_ADMIN" : "CAP_PERFMON";
}

/**
 * @brief Whether the process holds @p cap in its effective set.
 *
 * As the kernel does, CAP_SYS_ADMIN also grants what CAP_PERFMON does.
 *
 * @param[in] cap The capability.
 *
 * @retval true  The process holds it, or the OS has no such capability (Windows).
 * @retval false The process lacks it.
 */
[[nodiscard]] bool hasCapability(Capability cap) noexcept;

/**
 * @brief Whether the process may open @p path for reading and writing, as a device node needs.
 *
 * @param[in] path The file.
 *
 * @retval true  It may, or the check does not apply (Windows).
 * @retval false It may not, or the file does not exist.
 */
[[nodiscard]] bool canReadWrite(const std::string &path) noexcept;

/**
 * @brief Whether the process may open a GPU observation (OA) stream on the device at @p bdf.
 *
 * Unlike Privilege::PerfObserve, which any loaded driver's knob grants before the devices are
 * known, this asks the knob of the driver bound to @p bdf.
 *
 * @param[in] bdf PCI address of the device, "dddd:bb:dd.f".
 *
 * @retval true  CAP_PERFMON (or CAP_SYS_ADMIN), or its driver's paranoid knob is 0; always on Windows.
 * @retval false Otherwise.
 */
[[nodiscard]] bool canObserve(std::string_view bdf) noexcept;

#endif // OAL_PRIVILEGE_H
