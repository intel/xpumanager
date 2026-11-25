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
#include <atomic>
#include <string_view>
#include <utility>

Resolution resolve(const CommandPlan &plan, Privilege held, DriverMode ceiling)
{
	return {.missing = missing(held, plan.required),
			.driver = std::min(plan.driver, ceiling),
			.baselineWithheld = plan.driver > ceiling};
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

namespace {

std::atomic<bool> computeRuntimeAsked{false};
std::atomic<unsigned> unavailableBits{0};

[[nodiscard]] constexpr unsigned bitOf(Unavailable what) noexcept { return 1U << static_cast<unsigned>(what); }

} // namespace

void setComputeRuntimeRequested(bool requested) noexcept { computeRuntimeAsked = requested; }

bool computeRuntimeRequested() noexcept { return computeRuntimeAsked; }

void noteUnavailable(Unavailable what) noexcept { unavailableBits |= bitOf(what); }

std::vector<Unavailable> takeUnavailable()
{
	const unsigned bits = unavailableBits.exchange(0);
	std::vector<Unavailable> out;
	for (const Unavailable what :
		 {Unavailable::EuMetrics, Unavailable::VfEngineUtilization, Unavailable::ComputeRuntime}) {
		if ((bits & bitOf(what)) != 0) {
			out.push_back(what);
		}
	}
	return out;
}

std::string_view unavailableHint(Unavailable what) noexcept
{
	switch (what) {
	case Unavailable::EuMetrics:
		return "EU metrics unavailable; reading them may need root, CAP_PERFMON (CAP_SYS_ADMIN on older kernels), "
			   "or sysctl dev.xe.observation_paranoid=0 (dev.i915.perf_stream_paranoid=0 on i915)";
	case Unavailable::VfEngineUtilization:
		return "VF engine utilization unavailable; reading it may need root, CAP_PERFMON, or sysctl "
			   "kernel.perf_event_paranoid=0";
	case Unavailable::ComputeRuntime:
		return "XPU_SMI_DISABLE_ZEINIT is set, so values that need the compute runtime read \"N/A (needs zeInit)\"";
	}
	return {};
}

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
