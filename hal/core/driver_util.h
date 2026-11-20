/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "device.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace xpum::detail {

/**
 * @brief Parse a decimal uint32 from a string_view.
 *
 * Uses std::from_chars — locale-independent and non-throwing.
 *
 * @param[in] sv The string_view to parse.
 * @return The parsed value, or std::nullopt if @p sv is not a complete
 *         decimal representation of a value in [0, UINT32_MAX].
 */
inline std::optional<uint32_t> parseUint32(std::string_view sv) noexcept
{
	uint32_t val{};
	// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
	// from_chars takes raw pointer pairs — no alternative API exists.
	const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
	// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
	if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
		return std::nullopt;
	}
	return val;
}

/**
 * @brief Remove duplicate entries from @p devList, keeping the first occurrence of each index.
 *
 * Preserves insertion order. Used after resolving comma-separated device tokens to
 * eliminate duplicates arising from repeated indices (e.g. "0,0").
 *
 * @param[in,out] devList The device list to deduplicate in place.
 */
inline void deduplicateByIndex(std::vector<devInfo> &devList)
{
	std::unordered_set<uint32_t> seen;
	std::erase_if(devList, [&](const devInfo &d) { return !seen.insert(d.index).second; });
}

/**
 * @brief Pick the handle that describes the device as a whole.
 *
 * A device lists its scheduler or standby domains once for itself and, on a multi-tile device,
 * again for each tile. The first one that is not on a sub-device is the device's own; a device
 * that lists only sub-device domains is described by the first of them.
 *
 * @param[in] onSubdevice One flag per handle, in handle order: nonzero when the handle is on a sub-device.
 *
 * @retval index   Position of the first handle that is not on a sub-device, else 0.
 * @retval nullopt There are no handles.
 */
[[nodiscard]] inline std::optional<std::size_t> deviceLevelIndex(std::span<const ze_bool_t> onSubdevice) noexcept
{
	const auto device = std::ranges::find(onSubdevice, ze_bool_t{0});
	if (device != onSubdevice.end()) {
		return static_cast<std::size_t>(device - onSubdevice.begin());
	}
	if (!onSubdevice.empty()) {
		return std::size_t{0};
	}
	return std::nullopt;
}

/**
 * @brief Pick the handle that describes the device as a whole, when some handles could not be identified.
 *
 * As deviceLevelIndex(), for handles whose properties may have failed to read. A readable handle that is
 * not on a sub-device is the device's own, whatever the others are. Without one, an unreadable handle may
 * be the device's own, so no handle is chosen rather than taking a sub-device one in its place.
 *
 * @param[in] onSubdevice One entry per handle, in handle order: nonzero when the handle is on a sub-device,
 *                        nullopt when its properties could not be read.
 *
 * @retval index   Position of the first readable handle not on a sub-device; else 0 when every handle was
 *                 read (all are on a sub-device).
 * @retval nullopt There are no handles, or none readable is device-level and at least one could not be read.
 */
[[nodiscard]] inline std::optional<std::size_t>
deviceLevelIndexOfReadable(std::span<const std::optional<ze_bool_t>> onSubdevice) noexcept
{
	const auto device = std::ranges::find(onSubdevice, std::optional<ze_bool_t>{ze_bool_t{0}});
	if (device != onSubdevice.end()) {
		return static_cast<std::size_t>(device - onSubdevice.begin());
	}
	if (onSubdevice.empty() || std::ranges::any_of(onSubdevice, [](const auto &flag) { return !flag.has_value(); })) {
		return std::nullopt;
	}
	return std::size_t{0};
}

/**
 * @brief Reads the result of zesDeviceGetState() with a zes_device_ext_state_t chained.
 *
 * On Linux the xe Sysman always answers, with exactly one known set of flags. A driver that has no device
 * state at all (ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, as on Windows) says nothing about a device either way,
 * so a device xpu-smi lists as usable is then taken to be normal, as before the device state was read. Any
 * other failure, or flags of 0, leaves the state unknown.
 *
 * @param[in] result Result of zesDeviceGetState().
 * @param[in] flags  zes_device_ext_state_t::flags it returned, ZES_DEVICE_STATE_EXT_FLAG_* values.
 * @param[in] usable The device is listed as a usable device: the compute runtime reports it, or it was
 *                   enumerated through Sysman alone (see driver::smOnlyEnumerate()).
 *
 * @return The flags, or std::nullopt when the state is unknown.
 */
[[nodiscard]] constexpr std::optional<zes_device_state_ext_flags_t>
knownDevState(ze_result_t result, zes_device_state_ext_flags_t flags, bool usable) noexcept
{
	if (result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE && usable) {
		return ZES_DEVICE_STATE_EXT_FLAG_NORMAL;
	}
	if (result != ZE_RESULT_SUCCESS || flags == 0) {
		return std::nullopt;
	}
	return flags;
}

/// ZES_INTEL_DEVICE_STATE_EXP_FLAG_POWER_OFF_PENDING: the device is about to be powered off. An Intel experimental
/// device state flag (bit 6, next to the standard ones) that the Level Zero headers in use may not define yet.
inline constexpr zes_device_state_ext_flags_t DEVICE_STATE_FLAG_POWER_OFF_PENDING = ZE_BIT(6);

/** @brief A device state as shown to the user, with what the device needs to recover from it. */
struct DeviceCondition
{
	std::string_view state;			 ///< e.g. "normal" or "survivability mode"
	std::string_view recoveryAction; ///< e.g. "None" or "Firmware update and GPU reset"
	bool normal;					 ///< the device is operating normally
};

/**
 * @brief Names the state the device state extension reports, and what the device needs to recover.
 *
 * The xe Sysman reports one of these sets of flags, and the first match below is shown: flash override
 * mode (WEDGED | SURVIVABILITY | FLASH_OVERRIDE), survivability mode (WEDGED | SURVIVABILITY), a lost GPU, a
 * missing kernel driver, a pending power-off (WEDGED | POWER_OFF_PENDING), a wedged device, and normal.
 *
 * @param[in] flags ZES_DEVICE_STATE_EXT_FLAG_* values of the device.
 *
 * @return The state and its recovery action. A device is normal only when ZES_DEVICE_STATE_EXT_FLAG_NORMAL
 *         is set and no other state applies; flags of 0 are an "unknown" state.
 */
[[nodiscard]] constexpr DeviceCondition deviceConditionOf(zes_device_state_ext_flags_t flags) noexcept
{
	// Flash override (FDO) mode is a survivability mode in which only the FDO image can be flashed.
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE) != 0U) {
		return {"survivability mode (FDO)", "FDO firmware update and GPU reset", false};
	}
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY) != 0U) {
		return {"survivability mode", "Firmware update and GPU reset", false};
	}
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_GPU_LOST) != 0U) {
		return {"GPU lost", "Reboot", false};
	}
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_DRIVER_NOT_LOADED) != 0U) {
		return {"driver not loaded", "Load the kernel driver", false};
	}
	if ((flags & DEVICE_STATE_FLAG_POWER_OFF_PENDING) != 0U) {
		return {"power off pending", "Check the power-off reason", false};
	}
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_WEDGED) != 0U) {
		return {"wedged", "Reset", false};
	}
	if ((flags & ZES_DEVICE_STATE_EXT_FLAG_NORMAL) != 0U) {
		return {"normal", "None", true};
	}
	return {"unknown", "N/A", false};
}

/**
 * @brief Says what the reset reasons the driver reports call for.
 *
 * @param[in] reasons Reset reason flags from the device state.
 *
 * @return "None" when no reset is needed, "Reset to repair" when a repair is waiting on one,
 *         and "Reset" for any other reason, such as a wedged device.
 */
[[nodiscard]] constexpr std::string_view resetRecoveryActionOf(zes_reset_reason_flags_t reasons) noexcept
{
	if (reasons == 0) {
		return "None";
	}
	if ((reasons & ZES_RESET_REASON_FLAG_REPAIR) != 0U) {
		return "Reset to repair";
	}
	return "Reset";
}

/**
 * @brief Says what a device needs to keep working, from its state and its reset reasons.
 *
 * A known state that is not normal, e.g. survivability mode, needs the action deviceConditionOf() gives for
 * it. Otherwise, for a normal or an unknown state, the reset reasons decide, see resetRecoveryActionOf().
 *
 * @param[in] state   ZES_DEVICE_STATE_EXT_FLAG_* values of the device, 0 when unknown.
 * @param[in] reasons Reset reason flags of the device, std::nullopt when they cannot be read.
 *
 * @return The action, or std::nullopt when the state is normal or unknown and the reset reasons cannot be read.
 */
[[nodiscard]] constexpr std::optional<std::string_view>
deviceRecoveryActionOf(zes_device_state_ext_flags_t state, std::optional<zes_reset_reason_flags_t> reasons) noexcept
{
	if (state != 0) {
		const DeviceCondition condition = deviceConditionOf(state);
		if (!condition.normal) {
			return condition.recoveryAction;
		}
	}
	if (reasons.has_value()) {
		return resetRecoveryActionOf(*reasons);
	}
	return std::nullopt;
}

/**
 * @brief Says what @p dev needs to keep working, from its state and the reset reasons the driver reports.
 *
 * @param[in] dev The device.
 *
 * @return See deviceRecoveryActionOf(zes_device_state_ext_flags_t, std::optional<zes_reset_reason_flags_t>).
 */
[[nodiscard]] inline std::optional<std::string_view> deviceRecoveryActionOf(device &dev)
{
	zes_reset_reason_flags_t reasons = 0;
	const bool known = dev.getResetReasons(reasons) == ZE_RESULT_SUCCESS;
	return deviceRecoveryActionOf(dev.getDevState(), known ? std::optional{reasons} : std::nullopt);
}

} // namespace xpum::detail
