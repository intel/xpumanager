/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "requirements.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <system_error>
#include <array>
#include <string_view>
#include <utility>

Resolution resolve(const CommandPlan &plan, Privilege held, DriverMode ceiling)
{
	Resolution r{.missing = missing(held, plan.required), .driver = plan.driver};
	r.baselineWithheld = plan.driver > ceiling;
	for (const OptionalFeature &f : plan.optional) {
		if (!hasAll(held, f.capability)) {
			r.skipped.push_back(f);
		} else if (f.driver > ceiling) {
			r.withheld.push_back(f);
		} else {
			r.driver = std::max(r.driver, f.driver);
		}
	}
	r.driver = std::min(r.driver, ceiling);
	return r;
}

std::optional<std::string> missingAccess(Requirement requirement, const std::string &meiPath)
{
	switch (requirement) {
	case Requirement::SysAdmin:
	case Requirement::Perfmon: {
		const auto cap = requirement == Requirement::SysAdmin ? Capability::SysAdmin : Capability::Perfmon;
		if (hasCapability(cap)) {
			return std::nullopt;
		}
		return "requires " + std::string{capabilityName(cap)};
	}
	case Requirement::MeiDevice: {
		// A node that does not exist is no access problem: the device has no such interface.
		std::error_code missing;
		if (meiPath.empty() || !std::filesystem::exists(meiPath, missing) || canReadWrite(meiPath)) {
			return std::nullopt;
		}
		return "requires read-write access to " + meiPath;
	}
	case Requirement::None:
		break;
	}
	return std::nullopt;
}

namespace {

// Set once in main() before any thread, read-only after: see RunAccess.
RunAccess &mutableRunAccess() noexcept
{
	static RunAccess access;
	return access;
}

} // namespace

const RunAccess &runAccess() noexcept { return mutableRunAccess(); }

void setRunAccess(const RunAccess &access) noexcept { mutableRunAccess() = access; }

bool zeInitDisabledBy(const std::optional<std::string> &value) noexcept
{
	if (!value) {
		return false;
	}
	const auto is = [&value](std::string_view word) {
		return std::ranges::equal(*value, word, [](char a, char b) {
			return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
		});
	};
	return is("true") || is("1") || is("yes") || is("on");
}

namespace {

/// Each privilege a plan can name, lowest bit first, with how a user obtains it.
constexpr std::array<std::pair<Privilege, std::string_view>, 3> HOW_TO_OBTAIN{{
	{Privilege::Admin, "root or membership of the 'xpum' group"},
	{Privilege::PerfObserve,
	 "root, CAP_PERFMON, or sysctl dev.xe.observation_paranoid=0 (dev.i915.perf_stream_paranoid=0 on i915)"},
	{Privilege::PerfEvents, "root, CAP_PERFMON, or sysctl kernel.perf_event_paranoid=0"},
}};

} // namespace

std::string describeAll(Privilege set)
{
	std::string out;
	for (const auto &[privilege, howTo] : HOW_TO_OBTAIN) {
		if (hasAll(set, privilege)) {
			out += out.empty() ? "" : "; and ";
			out += howTo;
		}
	}
	return out;
}
