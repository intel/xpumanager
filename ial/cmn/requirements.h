/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef IAL_REQUIREMENTS_H
#define IAL_REQUIREMENTS_H

#include <array>
#include <ranges>
#include <concepts>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <privilege.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// How much of Level Zero must be initialized before a command runs. Ordered: a larger value includes the smaller.
enum class DriverMode
{
	None,		// args->sm is never touched
	SysmanOnly, // zesInit only; the compute runtime (zeInit) is never loaded
	NoEngines,	// zesInit, and zeInit without engines: core queries and OA metrics, no work submitted
};

/** What reading a value can need beyond what any caller has. */
enum class Requirement : uint8_t
{
	None,
	SysAdmin,  ///< CAP_SYS_ADMIN: PCI configuration space past its first 64 bytes
	Perfmon,   ///< CAP_PERFMON: the engine busyness counters
	MeiDevice, ///< Read-write access to the device's MEI node, for the GSC firmware
};

/**
 * @brief Says what the caller lacks to read a value with @p requirement.
 *
 * @param[in] requirement What the value needs.
 * @param[in] meiPath     The device's MEI node, for Requirement::MeiDevice; empty when it has none.
 *
 * @retval reason  "requires ..." naming what is missing.
 * @retval nullopt The requirement is met, there is none, or the MEI node does not exist.
 */
[[nodiscard]] std::optional<std::string> missingAccess(Requirement requirement, const std::string &meiPath = {});

/**
 * @brief What one invocation needs, decided from its arguments before any driver call.
 *
 * Privilege only refuses what upstream always refused (writes that need root or the 'xpum'
 * group). Everything else is attempted and the kernel decides: what a read needs varies with
 * the kernel, the driver and the container engine, so a prediction must not gate it.
 */
struct CommandPlan
{
	/// SysmanOnly, unless a value has no Sysman source: then NoEngines (EU metrics, P2P, core properties)
	DriverMode driver{DriverMode::SysmanOnly};
	Privilege required{Privilege::NONE}; ///< Missing any of these: refuse before driver init
};

/**
 * @brief A plan checked against what the user holds. Pure data: the caller reports it.
 */
struct Resolution
{
	Privilege missing{Privilege::NONE};	 ///< Required but not held
	DriverMode driver{DriverMode::None}; ///< The driver mode to bring up

	[[nodiscard]] bool permitted() const noexcept { return missing == Privilege::NONE; }
};

/**
 * @brief Checks @p plan against @p held.
 *
 * @param[in] plan  What the invocation needs.
 * @param[in] held  What the user holds.
 * @return What is missing and the driver level to bring up.
 */
[[nodiscard]] Resolution resolve(const CommandPlan &plan, Privilege held);

/// An entry of a command's option table that declares what its option needs.
template <typename Entry>
concept PlannedOption = requires(const Entry &entry) {
	{ entry.enabled } -> std::convertible_to<bool>;
	{ entry.required } -> std::convertible_to<Privilege>;
	{ entry.driver } -> std::convertible_to<DriverMode>;
};

/**
 * @brief The plan of a command whose options alone decide what it needs.
 *
 * Each table entry declares the privilege and driver mode its option needs; the plan is what
 * every enabled option needs together.
 *
 * @param[in] options The command's option table, as its parser filled it.
 *
 * @retval plan Every enabled option's privilege, and the highest driver mode any of them needs.
 */
template <typename Table>
	requires PlannedOption<typename Table::mapped_type>
[[nodiscard]] CommandPlan planFromOptions(const Table &options)
{
	CommandPlan plan;
	for (const auto &entry : options | std::views::values) {
		if (entry.enabled) {
			plan.required |= entry.required;
			plan.driver = std::max(plan.driver, entry.driver);
		}
	}
	return plan;
}

/**
 * @brief What this run may do, decided once in main() before any driver call or thread.
 *
 * The one source of truth for the dispatcher and for the getters that say why a value is
 * missing. Read-only once set, so it is safe to read from any thread.
 */
struct RunAccess
{
	Privilege held{Privilege::NONE}; ///< What the user holds
};

/**
 * @brief The access of this run.
 *
 * @retval access What setRunAccess() last set; nothing held before that.
 */
[[nodiscard]] const RunAccess &runAccess() noexcept;

/**
 * @brief Sets the access of this run. main() calls it once, before any thread starts; tests may call it again.
 *
 * @param[in] access The run's access.
 */
void setRunAccess(const RunAccess &access) noexcept;

/**
 * @brief Records whether this run asked for the compute runtime. runPlanned() calls it before driver init.
 *
 * @param[in] requested The resolved driver mode was DriverMode::NoEngines.
 */
void setComputeRuntimeRequested(bool requested) noexcept;

/**
 * @brief Whether this run asked for the compute runtime (it may still have failed to start).
 *
 * @retval true  The resolved driver mode was DriverMode::NoEngines.
 * @retval false It was not: the command needs no driver or stays on sysman.
 */
[[nodiscard]] bool computeRuntimeRequested() noexcept;

/// Data a command attempted and got nothing back for, where a privilege is the likely cause.
enum class Unavailable : std::uint8_t
{
	EuMetrics,			 ///< The OA stream behind the EU metrics
	VfEngineUtilization, ///< The GPU PMU behind VF engine utilization
	ComputeRuntime,		 ///< A value only the compute runtime reports, which this run did not initialize
};

/**
 * @brief Records that @p what came back empty. Thread-safe; the sampling threads call it.
 *
 * @param[in] what The data.
 */
void noteUnavailable(Unavailable what) noexcept;

/**
 * @brief Returns and clears what noteUnavailable() recorded.
 *
 * @retval list Each recorded kind once, in enum order.
 */
[[nodiscard]] std::vector<Unavailable> takeUnavailable();

/**
 * @brief What may have kept @p what from being read, as a hint: the kernel, not this list, decides.
 *
 * @param[in] what The data.
 *
 * @retval hint E.g. "EU metrics unavailable; they may need root, CAP_PERFMON, ...".
 */
[[nodiscard]] std::string_view unavailableHint(Unavailable what) noexcept;

/**
 * @brief How to obtain every capability in @p set, joined for a diagnostic message.
 *
 * @param[in] set  Capabilities to describe, e.g. Resolution::missing.
 * @retval "a; and b"  One phrase per capability, lowest bit first.
 * @retval ""          @p set is empty.
 */
[[nodiscard]] std::string describeAll(Privilege set);

#endif // IAL_REQUIREMENTS_H
