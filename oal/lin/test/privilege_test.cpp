/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "privilege_detail.h"

#include <sstream>
#include <string>

using privilege_detail::canObserve;
using privilege_detail::Credentials;
using privilege_detail::evaluate;
using privilege_detail::parseCapEff;

namespace {

constexpr std::uint32_t USER_UID = 1000;
constexpr std::uint32_t XPUM_GID = 990;

// Bit 38 is CAP_PERFMON, bit 21 CAP_SYS_ADMIN.
constexpr std::uint64_t CAP_PERFMON_MASK = std::uint64_t{1} << 38;
constexpr std::uint64_t CAP_SYS_ADMIN_MASK = std::uint64_t{1} << 21;

/// An ordinary user on a box with every knob at its restrictive default.
[[nodiscard]] Credentials user()
{
	return {.euid = USER_UID,
			.groups = {USER_UID},
			.capEff = 0,
			.xpumGid = XPUM_GID,
			.xeObservation = 1,
			.i915PerfStream = std::nullopt,
			.perfEventParanoid = 2};
}

[[nodiscard]] std::optional<std::uint64_t> capEffOf(const std::string &status)
{
	std::istringstream in{status};
	return parseCapEff(in);
}

} // namespace

TEST_CASE("Privilege set arithmetic")
{
	constexpr auto perf = Privilege::PerfObserve;
	CHECK(hasAll(perf, Privilege::PerfObserve));
	CHECK_FALSE(hasAll(perf, Privilege::Admin));

	constexpr auto need = Privilege::Admin | Privilege::PerfObserve;
	CHECK(hasAny(perf, need));
	CHECK_FALSE(hasAll(perf, need));
	CHECK(missing(perf, need) == Privilege::Admin);
	CHECK(missing(Privilege::ALL, need) == Privilege::NONE);
	CHECK(missing(Privilege::NONE, Privilege::NONE) == Privilege::NONE);
}

TEST_CASE("an ordinary user holds nothing") { CHECK(evaluate(user()) == Privilege::NONE); }

TEST_CASE("Admin: effective uid 0 or the xpum group of this process")
{
	auto c = user();
	c.groups.push_back(XPUM_GID);
	CHECK(evaluate(c) == Privilege::Admin);

	c = user();
	c.xpumGid = std::nullopt; // no such group on this system
	c.groups.push_back(XPUM_GID);
	CHECK(evaluate(c) == Privilege::NONE);

	// A root whose capabilities were dropped still owns root's sysfs files.
	c = user();
	c.euid = 0;
	CHECK(evaluate(c) == Privilege::Admin);
}

TEST_CASE("perfmon_capable(): CAP_PERFMON or CAP_SYS_ADMIN grants both perf capabilities")
{
	auto c = user();
	c.capEff = CAP_PERFMON_MASK;
	CHECK(evaluate(c) == (Privilege::PerfObserve | Privilege::PerfEvents));

	c.capEff = CAP_SYS_ADMIN_MASK;
	CHECK(evaluate(c) == (Privilege::PerfObserve | Privilege::PerfEvents));
}

TEST_CASE("unreadable CapEff: euid 0 stands in for every capability, others get none")
{
	auto c = user();
	c.capEff = std::nullopt;
	CHECK(evaluate(c) == Privilege::NONE);

	c.euid = 0;
	CHECK(evaluate(c) == Privilege::ALL);
}

TEST_CASE("any loaded driver's open observation knob grants PerfObserve")
{
	auto c = user();
	c.xeObservation = 0;
	CHECK(evaluate(c) == Privilege::PerfObserve);

	// xe and i915 both loaded, only xe open: an xe GPU can still be observed.
	c.i915PerfStream = 1;
	CHECK(evaluate(c) == Privilege::PerfObserve);

	c.xeObservation = std::nullopt;
	c.i915PerfStream = 0;
	CHECK(evaluate(c) == Privilege::PerfObserve);

	c.i915PerfStream = std::nullopt; // no GPU observation driver loaded at all
	CHECK(evaluate(c) == Privilege::NONE);
}

TEST_CASE("perf_event_paranoid <= 0 grants PerfEvents without capabilities")
{
	auto c = user();
	c.perfEventParanoid = 1;
	CHECK(evaluate(c) == Privilege::NONE);

	c.perfEventParanoid = 0;
	CHECK(evaluate(c) == Privilege::PerfEvents);

	c.perfEventParanoid = -1;
	CHECK(evaluate(c) == Privilege::PerfEvents);

	c.perfEventParanoid = std::nullopt;
	CHECK(evaluate(c) == Privilege::NONE);
}

TEST_CASE("parseCapEff reads the hexadecimal CapEff line")
{
	CHECK(capEffOf("Name:\ttest\nCapEff:\t0000004000000000\nCapBnd:\tffffffffffffffff\n") == CAP_PERFMON_MASK);
	CHECK(capEffOf("CapEff:\t0000000000000000\n") == std::uint64_t{0});
	CHECK_FALSE(capEffOf("CapEff:\tnot-hex\n").has_value());
	CHECK_FALSE(capEffOf("CapEff:\t00ff trailing\n").has_value());
	CHECK_FALSE(capEffOf("CapEff:\n").has_value());
	CHECK_FALSE(capEffOf("Name:\ttest\n").has_value());
}

TEST_CASE("canObserve asks the knob of the device's own driver")
{
	auto c = user();
	c.xeObservation = 0;
	c.i915PerfStream = 1;
	CHECK(canObserve(c, "xe"));
	CHECK_FALSE(canObserve(c, "i915"));
	CHECK_FALSE(canObserve(c, ""));			// no driver bound
	CHECK_FALSE(canObserve(c, "vfio-pci")); // a driver with no observation knob

	c.capEff = CAP_PERFMON_MASK;
	CHECK(canObserve(c, "i915"));
	CHECK(canObserve(c, ""));
}
