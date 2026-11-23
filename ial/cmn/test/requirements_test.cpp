/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "absent.h"
#include "requirements.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr auto ADMIN = Privilege::Admin;
constexpr auto PERF = Privilege::PerfObserve;

constexpr std::array FEATURES{
	OptionalFeature{"EU columns", PERF, DriverMode::Full},
	OptionalFeature{"cold reset", ADMIN | PERF, DriverMode::None},
};

constexpr CommandPlan PLAN{.driver = DriverMode::SysmanOnly, .optional = FEATURES};

} // namespace

TEST_CASE("a missing required capability refuses the plan")
{
	const CommandPlan plan{.required = ADMIN};
	CHECK_FALSE(resolve(plan, PERF).permitted());
	CHECK(resolve(plan, PERF).missing == ADMIN);
	CHECK(resolve(plan, ADMIN | PERF).permitted());
	CHECK(resolve(CommandPlan{}, Privilege::NONE).permitted());
}

TEST_CASE("an available optional feature raises the driver; a missing one is skipped")
{
	const auto none = resolve(PLAN, Privilege::NONE);
	CHECK(none.driver == DriverMode::SysmanOnly);
	REQUIRE(none.skipped.size() == 2);
	CHECK(none.skipped[0].name == "EU columns");
	CHECK(none.skipped[1].name == "cold reset");

	const auto perf = resolve(PLAN, PERF);
	CHECK(perf.driver == DriverMode::Full);
	REQUIRE(perf.skipped.size() == 1);
	CHECK(perf.skipped[0].name == "cold reset");
}

TEST_CASE("a feature that needs two capabilities needs both")
{
	CHECK(resolve(PLAN, ADMIN).skipped.size() == 2);
	CHECK(resolve(PLAN, ADMIN | PERF).skipped.empty());
}

TEST_CASE("the driver is never lowered below the baseline")
{
	const CommandPlan plan{.driver = DriverMode::Full, .optional = FEATURES};
	CHECK(resolve(plan, Privilege::ALL).driver == DriverMode::Full);
}

TEST_CASE("a feature with a fallback is still skipped, but marked silent")
{
	constexpr std::array silent{
		OptionalFeature{.name = "x", .capability = PERF, .driver = DriverMode::Full, .announce = false}};
	const auto r = resolve(CommandPlan{.optional = silent}, Privilege::NONE);
	REQUIRE(r.skipped.size() == 1);
	CHECK_FALSE(r.skipped.front().announce);
	CHECK(resolve(CommandPlan{.optional = silent}, PERF).driver == DriverMode::Full);
}

TEST_CASE("describeAll names each capability once, lowest bit first")
{
	CHECK(describeAll(Privilege::NONE).empty());
	const std::string admin = "root or membership of the 'xpum' group";
	CHECK(describeAll(ADMIN) == admin);
	CHECK(describeAll(PERF).starts_with("root, CAP_PERFMON, or sysctl dev.xe.observation_paranoid=0"));
	CHECK(describeAll(PERF | ADMIN) == admin + "; and " + describeAll(PERF));
}

TEST_CASE("without zeInit the driver is capped at sysman and the plan says what it lost")
{
	const CommandPlan full{.driver = DriverMode::Full};
	const auto capped = resolve(full, Privilege::NONE, DriverMode::SysmanOnly);
	CHECK(capped.driver == DriverMode::SysmanOnly);
	CHECK(capped.baselineWithheld);

	const auto allowed = resolve(full, Privilege::NONE, DriverMode::Full);
	CHECK(allowed.driver == DriverMode::Full);
	CHECK_FALSE(allowed.baselineWithheld);

	// A held feature that needs the compute runtime is withheld by the cap, not skipped.
	const auto feature = resolve(PLAN, PERF, DriverMode::SysmanOnly);
	CHECK(feature.driver == DriverMode::SysmanOnly);
	CHECK_FALSE(feature.baselineWithheld);
	REQUIRE(feature.withheld.size() == 1);
	CHECK(feature.withheld[0].name == "EU columns");
	REQUIRE(feature.skipped.size() == 1);
	CHECK(feature.skipped[0].name == "cold reset");

	// A plan that never wanted it loses nothing.
	const auto sysman = resolve(CommandPlan{.driver = DriverMode::SysmanOnly}, Privilege::NONE, DriverMode::SysmanOnly);
	CHECK_FALSE(sysman.baselineWithheld);
	CHECK(sysman.withheld.empty());
	CHECK(resolve(CommandPlan{.driver = DriverMode::None}, Privilege::NONE, DriverMode::SysmanOnly).driver ==
		  DriverMode::None);
}

TEST_CASE("XPU_SMI_DISABLE_ZE turns the compute runtime off only when it says so")
{
	for (const char *on : {"true", "TRUE", "True", "1", "yes", "on"}) {
		CAPTURE(on);
		CHECK(zeInitDisabledBy(std::string{on}));
	}
	for (const char *off : {"false", "0", "no", "off", "", "truthy"}) {
		CAPTURE(off);
		CHECK_FALSE(zeInitDisabledBy(std::string{off}));
	}
	CHECK_FALSE(zeInitDisabledBy(std::nullopt));
}

TEST_CASE("an absent value carries its reason to text output only")
{
	CHECK(absent("") == "N/A");
	const std::string zeInit = absent(NEEDS_ZEINIT);
	CHECK(absentReason(zeInit) == NEEDS_ZEINIT);
	CHECK(forText(zeInit) == "N/A (needs zeInit)");
	CHECK(forData(zeInit) == "N/A");
	// Real values, even ones that look like a reason, pass unchanged.
	for (const char *value : {"16", "N/A", "N/A (requires CAP_SYS_ADMIN)", ""}) {
		CAPTURE(value);
		CHECK_FALSE(absentReason(value));
		CHECK(forText(value) == value);
		CHECK(forData(value) == value);
	}
}

TEST_CASE("JSON output says a value is absent, not why")
{
	const nlohmann::ordered_json withReasons = {{"number_of_eus", absent(NEEDS_ZEINIT)},
												{"tiles", {1, nullptr, absent("Requires Root")}},
												{"count", 3},
												{"missing", nullptr},
												{"name", "N/A (looks like a reason)"}};
	const auto plain = jsonForData(withReasons);
	CHECK(plain["number_of_eus"] == "N/A");
	CHECK(plain["tiles"] == nlohmann::ordered_json{1, nullptr, "N/A"});
	CHECK(plain["count"] == 3);
	CHECK(plain["missing"].is_null());
	CHECK(plain["name"] == "N/A (looks like a reason)");
}

TEST_CASE("needs zeInit follows from the result, only when the environment withheld zeInit")
{
	const RunAccess saved = runAccess();
	setRunAccess({.held = Privilege::NONE, .zeInitAllowed = true});
	CHECK_FALSE(computeRuntimeWithheld());
	// zeInit allowed but no compute handle, e.g. it failed: absent for a reason the run cannot name.
	CHECK(absentFor(ZE_RESULT_ERROR_UNINITIALIZED) == "N/A");
	setRunAccess({.held = Privilege::NONE, .zeInitAllowed = false});
	CHECK(computeRuntimeWithheld());
	CHECK(withheldByZeInit(ZE_RESULT_ERROR_UNINITIALIZED));
	CHECK(forText(absentFor(ZE_RESULT_ERROR_UNINITIALIZED)) == "N/A (needs zeInit)");
	// Any other failure is not the environment's doing.
	CHECK_FALSE(withheldByZeInit(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE));
	CHECK(absentFor(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) == "N/A");
	setRunAccess(saved);
}

TEST_CASE("a missing MEI node is not an access problem")
{
	CHECK_FALSE(missingAccess(Requirement::MeiDevice, "/nonexistent/mei9"));
	CHECK_FALSE(missingAccess(Requirement::MeiDevice, ""));
	CHECK_FALSE(missingAccess(Requirement::None));
}
