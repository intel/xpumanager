/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
// doctest defines INFO(expr) for test context; undef it so logger.h
// (pulled in via driver_util.h → device.h) can define INFO(fmt, ...).
#undef INFO

#include "driver_util.h"

#include <array>
#include <string_view>

using xpum::detail::deduplicateByIndex;
using xpum::detail::deviceConditionOf;
using xpum::detail::deviceLevelIndex;
using xpum::detail::deviceLevelIndexOfReadable;
using xpum::detail::deviceRecoveryActionOf;
using xpum::detail::knownDevState;
using xpum::detail::parseUint32;
using xpum::detail::resetRecoveryActionOf;

// ---------------------------------------------------------------------------
// parseUint32
// ---------------------------------------------------------------------------

TEST_CASE("parseUint32: valid decimal integers")
{
	CHECK(parseUint32("0") == std::optional<uint32_t>{0});
	CHECK(parseUint32("1") == std::optional<uint32_t>{1});
	CHECK(parseUint32("42") == std::optional<uint32_t>{42});
	CHECK(parseUint32("4294967295") == std::optional<uint32_t>{4294967295u}); // UINT32_MAX
}

TEST_CASE("parseUint32: empty or non-numeric input returns nullopt")
{
	CHECK(!parseUint32(""));
	CHECK(!parseUint32("abc"));
	CHECK(!parseUint32("0000:03:00.0")); // BDF address
	CHECK(!parseUint32("-1"));			 // negative
}

TEST_CASE("parseUint32: partial-numeric input returns nullopt")
{
	CHECK(!parseUint32("1abc")); // trailing non-digit
	CHECK(!parseUint32("1 "));	 // trailing space
	CHECK(!parseUint32(" 1"));	 // leading space
}

TEST_CASE("parseUint32: overflow returns nullopt")
{
	CHECK(!parseUint32("4294967296")); // UINT32_MAX + 1
	CHECK(!parseUint32("99999999999"));
}

// ---------------------------------------------------------------------------
// deduplicateByIndex
// ---------------------------------------------------------------------------

static devInfo makeDevInfo(uint32_t index)
{
	devInfo d{};
	d.index = index;
	return d;
}

TEST_CASE("deduplicateByIndex: no duplicates — list unchanged")
{
	std::vector<devInfo> list = {makeDevInfo(0), makeDevInfo(1), makeDevInfo(2)};
	deduplicateByIndex(list);
	REQUIRE(list.size() == 3);
	CHECK(list[0].index == 0);
	CHECK(list[1].index == 1);
	CHECK(list[2].index == 2);
}

TEST_CASE("deduplicateByIndex: duplicate removed, first occurrence kept")
{
	std::vector<devInfo> list = {makeDevInfo(0), makeDevInfo(0)};
	deduplicateByIndex(list);
	REQUIRE(list.size() == 1);
	CHECK(list[0].index == 0);
}

TEST_CASE("deduplicateByIndex: preserves insertion order")
{
	// "2,0,1,0" — second 0 removed, order 2-0-1 preserved
	std::vector<devInfo> list = {makeDevInfo(2), makeDevInfo(0), makeDevInfo(1), makeDevInfo(0)};
	deduplicateByIndex(list);
	REQUIRE(list.size() == 3);
	CHECK(list[0].index == 2);
	CHECK(list[1].index == 0);
	CHECK(list[2].index == 1);
}

TEST_CASE("deduplicateByIndex: empty list is a no-op")
{
	std::vector<devInfo> list;
	deduplicateByIndex(list);
	CHECK(list.empty());
}

// ---------------------------------------------------------------------------
// deviceLevelIndex
// ---------------------------------------------------------------------------

TEST_CASE("deviceLevelIndex: no handles gives nothing") { CHECK_FALSE(deviceLevelIndex({}).has_value()); }

TEST_CASE("deviceLevelIndex: the first handle that is not on a sub-device is chosen")
{
	const std::array<ze_bool_t, 4> flags{1, 1, 0, 0};
	CHECK(deviceLevelIndex(flags) == std::optional<std::size_t>{2});

	const std::array<ze_bool_t, 2> first{0, 1};
	CHECK(deviceLevelIndex(first) == std::optional<std::size_t>{0});
}

TEST_CASE("deviceLevelIndex: with only sub-device handles the first is chosen")
{
	const std::array<ze_bool_t, 3> flags{1, 1, 1};
	CHECK(deviceLevelIndex(flags) == std::optional<std::size_t>{0});
}

TEST_CASE("deviceLevelIndex: a single device-level handle is chosen")
{
	const std::array<ze_bool_t, 1> flags{0};
	CHECK(deviceLevelIndex(flags) == std::optional<std::size_t>{0});
}

// ---------------------------------------------------------------------------
// deviceLevelIndexOfReadable
// ---------------------------------------------------------------------------

namespace {
constexpr std::optional<ze_bool_t> DEVICE{ze_bool_t{0}};
constexpr std::optional<ze_bool_t> TILE{ze_bool_t{1}};
constexpr std::optional<ze_bool_t> UNREAD{std::nullopt};
} // namespace

TEST_CASE("deviceLevelIndexOfReadable: no handles gives nothing")
{
	CHECK_FALSE(deviceLevelIndexOfReadable({}).has_value());
}

TEST_CASE("deviceLevelIndexOfReadable: with every handle read it chooses as deviceLevelIndex does")
{
	const std::array flags{TILE, TILE, DEVICE, DEVICE};
	CHECK(deviceLevelIndexOfReadable(flags) == std::optional<std::size_t>{2});
	const std::array tiles{TILE, TILE};
	CHECK(deviceLevelIndexOfReadable(tiles) == std::optional<std::size_t>{0});
	const std::array single{DEVICE};
	CHECK(deviceLevelIndexOfReadable(single) == std::optional<std::size_t>{0});
}

TEST_CASE("deviceLevelIndexOfReadable: a readable device-level handle is chosen past unreadable ones")
{
	const std::array before{UNREAD, TILE, DEVICE};
	CHECK(deviceLevelIndexOfReadable(before) == std::optional<std::size_t>{2});
	const std::array after{DEVICE, UNREAD};
	CHECK(deviceLevelIndexOfReadable(after) == std::optional<std::size_t>{0});
}

TEST_CASE("deviceLevelIndexOfReadable: a tile is not taken for the device while a handle is unreadable")
{
	// The unreadable handle may be the device's own.
	const std::array tileFirst{TILE, UNREAD};
	CHECK_FALSE(deviceLevelIndexOfReadable(tileFirst).has_value());
	const std::array unreadFirst{UNREAD, TILE};
	CHECK_FALSE(deviceLevelIndexOfReadable(unreadFirst).has_value());
	const std::array none{UNREAD, UNREAD};
	CHECK_FALSE(deviceLevelIndexOfReadable(none).has_value());
}

// ---------------------------------------------------------------------------
// knownDevState
// ---------------------------------------------------------------------------

TEST_CASE("knownDevState: a successful call with flags gives the flags")
{
	for (const bool usable : {false, true}) {
		CHECK(knownDevState(ZE_RESULT_SUCCESS, ZES_DEVICE_STATE_EXT_FLAG_NORMAL, usable) ==
			  std::optional<zes_device_state_ext_flags_t>{ZES_DEVICE_STATE_EXT_FLAG_NORMAL});
		// xe reports a device in boot or runtime survivability mode as wedged and in survivability mode
		CHECK(knownDevState(ZE_RESULT_SUCCESS,
							ZES_DEVICE_STATE_EXT_FLAG_WEDGED | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY, usable) ==
			  std::optional<zes_device_state_ext_flags_t>{ZES_DEVICE_STATE_EXT_FLAG_WEDGED |
														  ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY});
	}
}

TEST_CASE("knownDevState: no flags means the state is unknown")
{
	CHECK_FALSE(knownDevState(ZE_RESULT_SUCCESS, 0, false).has_value());
	CHECK_FALSE(knownDevState(ZE_RESULT_SUCCESS, 0, true).has_value());
}

TEST_CASE("knownDevState: a driver without device state shows a usable device as normal")
{
	// zesDeviceGetState() is not supported on Windows
	CHECK(knownDevState(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, 0, true) ==
		  std::optional<zes_device_state_ext_flags_t>{ZES_DEVICE_STATE_EXT_FLAG_NORMAL});
	CHECK_FALSE(knownDevState(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, 0, false).has_value());
}

TEST_CASE("knownDevState: any other failed call means the state is unknown, whatever it returned")
{
	for (const bool usable : {false, true}) {
		CHECK_FALSE(knownDevState(ZE_RESULT_ERROR_UNKNOWN, ZES_DEVICE_STATE_EXT_FLAG_NORMAL, usable).has_value());
		CHECK_FALSE(
			knownDevState(ZE_RESULT_ERROR_SURVIVABILITY_MODE_DETECTED, ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY, usable)
				.has_value());
	}
}

// ---------------------------------------------------------------------------
// deviceConditionOf
// ---------------------------------------------------------------------------

TEST_CASE("deviceConditionOf: each state xe reports gets its name and recovery action")
{
	struct Expected
	{
		zes_device_state_ext_flags_t flags;
		std::string_view state;
		std::string_view action;
		bool normal;
	};
	constexpr zes_device_state_ext_flags_t wedged = ZES_DEVICE_STATE_EXT_FLAG_WEDGED;
	for (const Expected &e : {
			 Expected{ZES_DEVICE_STATE_EXT_FLAG_NORMAL, "normal", "None", true},
			 Expected{wedged | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY | ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE,
					  "survivability mode (FDO)", "FDO firmware update and GPU reset", false},
			 Expected{wedged | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY, "survivability mode",
					  "Firmware update and GPU reset", false},
			 Expected{ZES_DEVICE_STATE_EXT_FLAG_GPU_LOST, "GPU lost", "Reboot", false},
			 Expected{ZES_DEVICE_STATE_EXT_FLAG_DRIVER_NOT_LOADED, "driver not loaded", "Load the kernel driver",
					  false},
			 Expected{wedged | xpum::detail::DEVICE_STATE_FLAG_POWER_OFF_PENDING, "power off pending",
					  "Check the power-off reason", false},
			 Expected{wedged, "wedged", "Reset", false},
			 Expected{0, "unknown", "N/A", false},
		 }) {
		const auto condition = deviceConditionOf(e.flags);
		CHECK_MESSAGE(condition.state == e.state, e.flags);
		CHECK_MESSAGE(condition.recoveryAction == e.action, e.flags);
		CHECK_MESSAGE(condition.normal == e.normal, e.flags);
	}
}

TEST_CASE("deviceConditionOf: flash override is shown first, as FDO mode also sets wedged and survivability")
{
	CHECK(deviceConditionOf(ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE).state == "survivability mode (FDO)");
	CHECK(deviceConditionOf(ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY | ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE).state ==
		  "survivability mode (FDO)");
}

TEST_CASE("deviceConditionOf: a device is not normal when another state is set alongside the normal flag")
{
	const auto condition = deviceConditionOf(ZES_DEVICE_STATE_EXT_FLAG_NORMAL | ZES_DEVICE_STATE_EXT_FLAG_WEDGED);
	CHECK(condition.state == "wedged");
	CHECK_FALSE(condition.normal);
}

// ---------------------------------------------------------------------------
// resetRecoveryActionOf / deviceRecoveryActionOf
// ---------------------------------------------------------------------------

TEST_CASE("resetRecoveryActionOf: none, a repair, or any other reset reason")
{
	CHECK(resetRecoveryActionOf(0) == "None");
	CHECK(resetRecoveryActionOf(ZES_RESET_REASON_FLAG_WEDGED) == "Reset");
	CHECK(resetRecoveryActionOf(ZES_RESET_REASON_FLAG_REPAIR) == "Reset to repair");
	CHECK(resetRecoveryActionOf(ZES_RESET_REASON_FLAG_WEDGED | ZES_RESET_REASON_FLAG_REPAIR) == "Reset to repair");
}

TEST_CASE("deviceRecoveryActionOf: a state that is not normal needs its own action, whatever the reset reasons")
{
	using Action = std::optional<std::string_view>;
	CHECK(deviceRecoveryActionOf(ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY, 0) ==
		  Action{"Firmware update and GPU reset"});
	CHECK(deviceRecoveryActionOf(ZES_DEVICE_STATE_EXT_FLAG_WEDGED | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY,
								 std::nullopt) == Action{"Firmware update and GPU reset"});
	CHECK(deviceRecoveryActionOf(ZES_DEVICE_STATE_EXT_FLAG_WEDGED, ZES_RESET_REASON_FLAG_REPAIR) == Action{"Reset"});
}

TEST_CASE("deviceRecoveryActionOf: a normal or unknown state takes the action from the reset reasons")
{
	using Action = std::optional<std::string_view>;
	for (const zes_device_state_ext_flags_t state :
		 {zes_device_state_ext_flags_t{ZES_DEVICE_STATE_EXT_FLAG_NORMAL}, zes_device_state_ext_flags_t{0}}) {
		CHECK_MESSAGE(deviceRecoveryActionOf(state, 0) == Action{"None"}, state);
		CHECK_MESSAGE(deviceRecoveryActionOf(state, ZES_RESET_REASON_FLAG_WEDGED) == Action{"Reset"}, state);
		CHECK_MESSAGE(deviceRecoveryActionOf(state, ZES_RESET_REASON_FLAG_REPAIR) == Action{"Reset to repair"}, state);
	}
}

TEST_CASE("deviceRecoveryActionOf: nothing is known when the state does not tell and the reset reasons cannot be read")
{
	CHECK_FALSE(deviceRecoveryActionOf(ZES_DEVICE_STATE_EXT_FLAG_NORMAL, std::nullopt).has_value());
	CHECK_FALSE(deviceRecoveryActionOf(0, std::nullopt).has_value());
}
