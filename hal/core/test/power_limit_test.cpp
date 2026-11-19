/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Tests for the retry of Sysman calls that return ZE_RESULT_NOT_READY and for the choice of the
 * power limit xpu-smi reports.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
// doctest defines INFO(expr) for test context; undef it so debug.h (pulled in
// via power.h) can define INFO(fmt, ...) for log-level gating.
#undef INFO

#include "power.h"
#include "sysman_retry.h"

#include <chrono>
#include <vector>

namespace {

constexpr std::chrono::microseconds NO_PAUSE{0};

/** @brief A call that returns the given results in turn and counts how often it was made. */
struct ScriptedCall
{
	std::vector<ze_result_t> results;
	unsigned calls = 0;

	ze_result_t operator()()
	{
		const auto result = results.at(calls < results.size() ? calls : results.size() - 1);
		++calls;
		return result;
	}
};

PowerLimitExt card(zes_power_level_t level, uint32_t limitMw)
{
	return {.level = level, .limitMw = limitMw, .locked = false, .domain = ZES_POWER_DOMAIN_CARD};
}

PowerLimitExt package(zes_power_level_t level, uint32_t limitMw)
{
	return {.level = level, .limitMw = limitMw, .locked = false, .domain = ZES_POWER_DOMAIN_PACKAGE};
}

} // namespace

TEST_CASE("a call that succeeds at once is made once")
{
	ScriptedCall call{.results = {ZE_RESULT_SUCCESS}};
	CHECK(sysman_retry::callUntilReady(call, 3, NO_PAUSE) == ZE_RESULT_SUCCESS);
	CHECK(call.calls == 1);
}

TEST_CASE("a call is made again while the driver returns NOT_READY")
{
	ScriptedCall call{.results = {ZE_RESULT_NOT_READY, ZE_RESULT_NOT_READY, ZE_RESULT_SUCCESS}};
	CHECK(sysman_retry::callUntilReady(call, 3, NO_PAUSE) == ZE_RESULT_SUCCESS);
	CHECK(call.calls == 3);
}

TEST_CASE("NOT_READY on every attempt is returned after the last one")
{
	ScriptedCall call{.results = {ZE_RESULT_NOT_READY}};
	CHECK(sysman_retry::callUntilReady(call, 3, NO_PAUSE) == ZE_RESULT_NOT_READY);
	CHECK(call.calls == 3);
}

TEST_CASE("an error other than NOT_READY is returned without another call")
{
	ScriptedCall call{.results = {ZE_RESULT_NOT_READY, ZE_RESULT_ERROR_UNKNOWN, ZE_RESULT_SUCCESS}};
	CHECK(sysman_retry::callUntilReady(call, 3, NO_PAUSE) == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(call.calls == 2);
}

TEST_CASE("the card's sustained limit is the enforced one")
{
	const std::vector limits{package(ZES_POWER_LEVEL_SUSTAINED, 400'000), card(ZES_POWER_LEVEL_BURST, 600'000),
							 card(ZES_POWER_LEVEL_SUSTAINED, 450'000)};
	const auto *found = power::findReportedLimit(limits, std::nullopt);
	REQUIRE(found != nullptr);
	CHECK(found->domain == ZES_POWER_DOMAIN_CARD);
	CHECK(found->limitMw == 450'000);
}

TEST_CASE("without a card sustained limit, as on CRI, the card's burst limit is the enforced one")
{
	// Listed first, the package sustained limit was reported as power.limit before.
	const std::vector limits{package(ZES_POWER_LEVEL_SUSTAINED, 400'000), card(ZES_POWER_LEVEL_PEAK, 959'000),
							 card(ZES_POWER_LEVEL_BURST, 600'000)};
	const auto *found = power::findReportedLimit(limits, std::nullopt);
	REQUIRE(found != nullptr);
	CHECK(found->domain == ZES_POWER_DOMAIN_CARD);
	CHECK(found->level == ZES_POWER_LEVEL_BURST);
}

TEST_CASE("a card burst limit that reads 0 is not replaced by the critical limit")
{
	// xe reports a limit whose pcode mailbox read failed as 0; power.limit then showed 959 W,
	// the critical limit.
	const std::vector limits{card(ZES_POWER_LEVEL_BURST, 0), card(ZES_POWER_LEVEL_PEAK, 959'000),
							 package(ZES_POWER_LEVEL_SUSTAINED, 400'000)};
	const auto *found = power::findReportedLimit(limits, std::nullopt);
	REQUIRE(found != nullptr);
	CHECK(found->level == ZES_POWER_LEVEL_BURST);
	CHECK(found->limitMw == 0);
}

TEST_CASE("the peak limit is never the enforced one")
{
	const std::vector limits{card(ZES_POWER_LEVEL_PEAK, 959'000)};
	CHECK(power::findReportedLimit(limits, std::nullopt) == nullptr);
}

TEST_CASE("package limits are never reported, also without card limits")
{
	// A card domain whose read failed leaves only package limits; they must not stand in for it.
	const std::vector limits{package(ZES_POWER_LEVEL_BURST, 600'000), package(ZES_POWER_LEVEL_SUSTAINED, 400'000)};
	CHECK(power::findReportedLimit(limits, std::nullopt) == nullptr);
	CHECK(power::findReportedLimit(limits, ZES_POWER_LEVEL_SUSTAINED) == nullptr);
}

TEST_CASE("a limit of a given level comes from the card domain only")
{
	const std::vector limits{package(ZES_POWER_LEVEL_PEAK, 800'000), card(ZES_POWER_LEVEL_BURST, 600'000)};
	CHECK(power::findReportedLimit(limits, ZES_POWER_LEVEL_PEAK) == nullptr);
	const auto *burst = power::findReportedLimit(limits, ZES_POWER_LEVEL_BURST);
	REQUIRE(burst != nullptr);
	CHECK(burst->limitMw == 600'000);
}

TEST_CASE("no limits give no reported limit") { CHECK(power::findReportedLimit({}, std::nullopt) == nullptr); }
