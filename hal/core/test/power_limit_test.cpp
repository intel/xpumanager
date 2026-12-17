/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Tests for the retry of Sysman calls that return ZE_RESULT_NOT_READY, for the choice of the
 * power limit xpu-smi reports, for the power domain energy is read from, for the milliwatt
 * power the power health check compares, for the power health threshold and its description, and
 * for the minimum and range of a settable power limit.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
// doctest defines INFO(expr) for test context; undef it so debug.h (pulled in
// via power.h) can define INFO(fmt, ...) for log-level gating.
#undef INFO

#include "power.h"
#include "sysman_retry.h"

#include <chrono>
#include <cstdint>
#include <string>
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

TEST_CASE("package energy is read from the package domain only")
{
	CHECK(power::energyDomainMatches(ZES_POWER_DOMAIN_PACKAGE, true, 3));
	CHECK(power::energyDomainMatches(ZES_POWER_DOMAIN_PACKAGE, true, 1));
	// power.draw.gpu reports N/A rather than falling back to another domain.
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_GPU, true, 3));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_GPU, true, 1));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_CARD, true, 3));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_CARD, true, 1));
}

TEST_CASE("card energy is read from the card domain, or from a lone package domain")
{
	CHECK(power::energyDomainMatches(ZES_POWER_DOMAIN_CARD, false, 3));
	CHECK(power::energyDomainMatches(ZES_POWER_DOMAIN_PACKAGE, false, 1));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_PACKAGE, false, 2));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_GPU, false, 3));
	CHECK_FALSE(power::energyDomainMatches(ZES_POWER_DOMAIN_GPU, false, 1));
}

TEST_CASE("power is measured in milliwatts, rounded down")
{
	CHECK(power::averagePowerMw(80'000, 1'000) == 80'000);		 // 80 W
	CHECK(power::averagePowerMw(20'048'000, 80'000) == 250'600); // 250.6 W over 80 ms
	CHECK(power::averagePowerMw(1, 3) == 333);
	CHECK(power::averagePowerMw(2, 3) == 666);
	CHECK(power::averagePowerMw(5, 0) == 0);
	// No overflow: scaling the energy by 1000 first would wrap.
	CHECK(power::averagePowerMw(UINT64_MAX, UINT64_MAX) == 1'000);
}

TEST_CASE("power near a PL2 that is not a whole number of watts is on the right side of it")
{
	constexpr uint64_t pl2Mw = 250'600;
	// In whole watts, 250.8 W measured (truncated to 250) against PL2 (rounded to 251) read as
	// below the limit.
	CHECK(power::averagePowerMw(20'032'000, 80'000) < pl2Mw);
	CHECK(power::averagePowerMw(20'064'000, 80'000) >= pl2Mw);
	CHECK(power::averagePowerMw(20'048'000, 80'000) >= pl2Mw);
	CHECK(power::averagePowerMw(20'047'999, 80'000) < pl2Mw);
}

TEST_CASE("a limit is ignored only when its enabled state is unlocked and it is disabled")
{
	zes_power_limit_ext_desc_t desc{};
	desc.enabledStateLocked = false;
	desc.enabled = false;
	CHECK(power::isLimitIgnored(desc));
	desc.enabled = true;
	CHECK_FALSE(power::isLimitIgnored(desc));
	// The Linux driver locks the enabled state and leaves enabled at 0: the limit is enforced.
	desc.enabledStateLocked = true;
	desc.enabled = false;
	CHECK_FALSE(power::isLimitIgnored(desc));
	desc.enabled = true;
	CHECK_FALSE(power::isLimitIgnored(desc));
}

TEST_CASE("only a plausible burst limit (PL2) is a power health threshold")
{
	CHECK(power::isPlausibleBurstLimitMw(375'000)); // CRI default burst limit (PL2)
	CHECK(power::isPlausibleBurstLimitMw(1));
	CHECK(power::isPlausibleBurstLimitMw(power::MAX_PLAUSIBLE_BURST_LIMIT_MW));
	CHECK_FALSE(power::isPlausibleBurstLimitMw(0));
	CHECK_FALSE(power::isPlausibleBurstLimitMw(power::MAX_PLAUSIBLE_BURST_LIMIT_MW + 1));
	CHECK_FALSE(power::isPlausibleBurstLimitMw(UINT32_MAX)); // 4.29 MW
}

TEST_CASE("a power in milliwatts is written as watts, never rounded")
{
	CHECK(power::formatMwAsWatts(300'000) == "300");
	CHECK(power::formatMwAsWatts(250'600) == "250.6");
	CHECK(power::formatMwAsWatts(250'060) == "250.06");
	CHECK(power::formatMwAsWatts(250'001) == "250.001");
	CHECK(power::formatMwAsWatts(999) == "0.999");
	CHECK(power::formatMwAsWatts(0) == "0");
}

TEST_CASE("each power health threshold source has a name for the health output")
{
	CHECK(std::string(power::throttlePowerSourceName(ThrottlePowerSource::BurstLimit)) == "power limit PL2");
	CHECK(std::string(power::throttlePowerSourceName(ThrottlePowerSource::AmcTdp)) == "TDP");
	// Kept as before, so output from the config file threshold does not change.
	CHECK(std::string(power::throttlePowerSourceName(ThrottlePowerSource::Config)) == "threshold");
}

TEST_CASE("the power health threshold from PL2 is PL2 plus a 5% guard band")
{
	CHECK(power::BURST_LIMIT_GUARD_BAND_PERCENT == 5);
	CHECK(power::burstLimitThresholdMw(100'000) == 105'000);
	// The threshold follows PL2 when the customer changes it.
	CHECK(power::burstLimitThresholdMw(350'000) == 367'500);
	CHECK(power::burstLimitThresholdMw(375'000) == 393'750);
	// 375.01 W x 1.05 is 393.7605 W: rounded up, so 393.760 W is below it and 393.761 W is not.
	CHECK(power::burstLimitThresholdMw(375'010) == 393'761);
	CHECK(power::burstLimitThresholdMw(1) == 2);
	CHECK(power::burstLimitThresholdMw(0) == 0);
	// No overflow for the largest PL2 the driver could report.
	CHECK(power::burstLimitThresholdMw(UINT32_MAX) == (uint64_t{UINT32_MAX} * 105 + 99) / 100);
}

TEST_CASE("power at or near a PL2 of 100 W is healthy, power above the guard band is not")
{
	const uint64_t thresholdMw = power::burstLimitThresholdMw(100'000);
	const auto warns = [thresholdMw](uint64_t powerMw) { return powerMw >= thresholdMw; };
	CHECK_FALSE(warns(92'000));	 // below PL2
	CHECK_FALSE(warns(99'000));	 // below PL2
	CHECK_FALSE(warns(100'000)); // exactly at PL2, the card held at its cap
	CHECK_FALSE(warns(104'000)); // inside the guard band
	CHECK_FALSE(warns(104'999)); // just below PL2 x 1.05
	CHECK(warns(105'000));		 // exactly at PL2 x 1.05
	CHECK(warns(112'000));		 // above the guard band
}

TEST_CASE("the power health Warning shows the threshold used and where it came from")
{
	CHECK(power::powerHealthWarning(112'000, 105'000, ThrottlePowerSource::BurstLimit, 100'000) ==
		  "Unhealthy power domain value, 112 >= 105 (power limit PL2 100 W + 5% guard band)");
	CHECK(power::powerHealthWarning(370'000, 367'500, ThrottlePowerSource::BurstLimit, 350'000) ==
		  "Unhealthy power domain value, 370 >= 367.5 (power limit PL2 350 W + 5% guard band)");
	// Other sources have no guard band, and the PL2 argument is not shown.
	CHECK(power::powerHealthWarning(310'000, 300'000, ThrottlePowerSource::AmcTdp, 0) ==
		  "Unhealthy power domain value, 310 >= 300 (TDP)");
	CHECK(power::powerHealthWarning(310'000, 300'000, ThrottlePowerSource::Config, 0) ==
		  "Unhealthy power domain value, 310 >= 300 (threshold)");
}

TEST_CASE("a power limit below the reported minimum is refused, one at or above it is not")
{
	// CRI reports half the default limit as the minimum: 187.5 W for a 375 W card.
	CHECK(power::isBelowMinLimit(10'000, 187'500));
	CHECK(power::isBelowMinLimit(187'000, 187'500));
	CHECK(power::isBelowMinLimit(187'499, 187'500));
	CHECK_FALSE(power::isBelowMinLimit(187'500, 187'500));
	CHECK_FALSE(power::isBelowMinLimit(188'000, 187'500));
	// Other products report -1: there is no minimum to enforce.
	CHECK_FALSE(power::isBelowMinLimit(0, -1));
	CHECK_FALSE(power::isBelowMinLimit(1'000, 0));
	CHECK_FALSE(power::isBelowMinLimit(UINT32_MAX, INT32_MAX));
	CHECK(power::isBelowMinLimit(0, INT32_MAX));
}

TEST_CASE("the settable power limit range is in whole watts that can be set")
{
	CHECK(power::limitRangeW(175'000, 350'000) == "175 to 350");
	// 187 W is below a 187.5 W minimum: the smallest settable whole watt is 188.
	CHECK(power::limitRangeW(187'500, 375'000) == "188 to 375");
	CHECK(power::limitRangeW(187'001, 375'999) == "188 to 375");
	// Without a minimum the range starts at 1 W, as before.
	CHECK(power::limitRangeW(-1, 660'000) == "1 to 660");
	CHECK(power::limitRangeW(0, 660'000) == "1 to 660");
}
