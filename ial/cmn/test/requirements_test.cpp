/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "absent.h"
#include "requirements.h"

#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr auto ADMIN = Privilege::Admin;
constexpr auto PERF = Privilege::PerfObserve;

} // namespace

TEST_CASE("a missing required capability refuses the plan")
{
	const CommandPlan plan{.required = ADMIN};
	CHECK_FALSE(resolve(plan, PERF).permitted());
	CHECK(resolve(plan, PERF).missing == ADMIN);
	CHECK(resolve(plan, ADMIN | PERF).permitted());
	CHECK(resolve(CommandPlan{}, Privilege::NONE).permitted());
}

TEST_CASE("privilege never changes the driver mode")
{
	for (const Privilege held : {Privilege::NONE, PERF, Privilege::ALL}) {
		CHECK(resolve(CommandPlan{.driver = DriverMode::NoEngines}, held).driver == DriverMode::NoEngines);
		CHECK(resolve(CommandPlan{.driver = DriverMode::SysmanOnly}, held).driver == DriverMode::SysmanOnly);
	}
}

TEST_CASE("an unavailable kind is reported once and then cleared")
{
	static_cast<void>(takeUnavailable());
	noteUnavailable(Unavailable::VfEngineUtilization);
	noteUnavailable(Unavailable::EuMetrics);
	noteUnavailable(Unavailable::EuMetrics);
	CHECK(takeUnavailable() == std::vector{Unavailable::EuMetrics, Unavailable::VfEngineUtilization});
	CHECK(takeUnavailable().empty());
	CHECK(unavailableHint(Unavailable::EuMetrics).starts_with("EU metrics unavailable; reading them may need"));
}

TEST_CASE("describeAll names each capability once, lowest bit first")
{
	CHECK(describeAll(Privilege::NONE).empty());
	const std::string admin = "root or membership of the 'xpum' group";
	CHECK(describeAll(ADMIN) == admin);
	CHECK(describeAll(PERF).starts_with("root, CAP_PERFMON, or sysctl dev.xe.observation_paranoid=0"));
	CHECK(describeAll(PERF | ADMIN) == admin + "; and " + describeAll(PERF));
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

TEST_CASE("needs zeInit follows from the result, only when the run did not ask for zeInit")
{
	setComputeRuntimeRequested(true);
	CHECK_FALSE(computeRuntimeWithheld());
	// zeInit asked for but no compute handle, e.g. it failed: absent for a reason the run cannot name.
	CHECK(absentFor(ZE_RESULT_ERROR_UNINITIALIZED) == "N/A");
	setComputeRuntimeRequested(false);
	CHECK(computeRuntimeWithheld());
	CHECK(withheldByZeInit(ZE_RESULT_ERROR_UNINITIALIZED));
	CHECK(forText(absentFor(ZE_RESULT_ERROR_UNINITIALIZED)) == "N/A (needs zeInit)");
	// Any other failure is not the environment's doing.
	CHECK_FALSE(withheldByZeInit(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE));
	CHECK(absentFor(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) == "N/A");
}

TEST_CASE("a missing MEI node is not an access problem")
{
	CHECK_FALSE(missingAccess(Requirement::MeiDevice, "/nonexistent/mei9"));
	CHECK_FALSE(missingAccess(Requirement::MeiDevice, ""));
	CHECK_FALSE(missingAccess(Requirement::None));
}

TEST_CASE("a plan from an option table combines the enabled options")
{
	struct Entry
	{
		bool enabled{false};
		Privilege required{Privilege::NONE};
		DriverMode driver{DriverMode::None};
	};
	std::map<int, Entry> table{{0, {.required = Privilege::Admin}},
							   {1, {.driver = DriverMode::NoEngines}},
							   {2, {.required = Privilege::PerfEvents}}};
	CHECK(planFromOptions(table).required == Privilege::NONE);
	CHECK(planFromOptions(table).driver == DriverMode::SysmanOnly);

	table[0].enabled = true;
	table[1].enabled = true;
	const auto plan = planFromOptions(table);
	CHECK(plan.required == Privilege::Admin);
	CHECK(plan.driver == DriverMode::NoEngines);

	table[2].enabled = true;
	CHECK(planFromOptions(table).required == (Privilege::Admin | Privilege::PerfEvents));
}

TEST_CASE("plans default to sysman; the engine-free runtime comes only from a plan that asks")
{
	static_assert(DriverMode::None < DriverMode::SysmanOnly && DriverMode::SysmanOnly < DriverMode::NoEngines);
	CHECK(resolve(CommandPlan{}, Privilege::NONE).driver == DriverMode::SysmanOnly);
	CHECK(resolve(CommandPlan{.driver = DriverMode::NoEngines}, Privilege::NONE).driver == DriverMode::NoEngines);
	CHECK(resolve(CommandPlan{.driver = DriverMode::None}, Privilege::NONE).driver == DriverMode::None);
}
