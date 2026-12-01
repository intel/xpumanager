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
	Full,		// zesInit and zeInit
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

/// The environment variable that, set to true, keeps every command from initializing the compute runtime (zeInit).
inline constexpr std::string_view DISABLE_ZEINIT_ENV = "XPU_SMI_DISABLE_ZEINIT";

/**
 * @brief What one invocation needs, decided from its arguments before any driver call.
 *
 * Privilege only refuses what upstream always refused (writes that need root or the 'xpum'
 * group). Everything else is attempted and the kernel decides: what a read needs varies with
 * the kernel, the driver and the container engine, so a prediction must not gate it.
 */
struct CommandPlan
{
	DriverMode driver{DriverMode::Full}; ///< Full, as before; SysmanOnly where the command must not start zeInit
	Privilege required{Privilege::NONE}; ///< Missing any of these: refuse before driver init
	bool servedWithoutEngines{
		false}; ///< Needs zeInit but no engine (EU metrics, P2P), so DISABLE_ZEINIT_ENV still serves it
};

/**
 * @brief The most of the driver a run may bring up for @p plan.
 *
 * DISABLE_ZEINIT_ENV keeps the compute runtime off, except for what it reports without engines:
 * the EU metrics (OA) and the P2P queries. A plan that needs only those gets the runtime in
 * DriverMode::NoEngines, which submits no work to the GPU.
 *
 * @param[in] plan          What the invocation needs.
 * @param[in] zeInitAllowed RunAccess::zeInitAllowed.
 *
 * @retval DriverMode::Full        @p zeInitAllowed.
 * @retval DriverMode::NoEngines   zeInit is disabled and @p plan is served without engines.
 * @retval DriverMode::SysmanOnly  zeInit is disabled otherwise.
 */
[[nodiscard]] constexpr DriverMode driverCeiling(const CommandPlan &plan, bool zeInitAllowed) noexcept
{
	if (zeInitAllowed) {
		return DriverMode::Full;
	}
	return plan.servedWithoutEngines ? DriverMode::NoEngines : DriverMode::SysmanOnly;
}

/**
 * @brief A plan checked against what the user holds. Pure data: the caller reports it.
 */
struct Resolution
{
	Privilege missing{Privilege::NONE};	 ///< Required but not held
	DriverMode driver{DriverMode::None}; ///< The plan's driver mode, capped
	bool baselineWithheld{false};		 ///< The plan wanted the compute runtime, which the cap left out

	[[nodiscard]] bool permitted() const noexcept { return missing == Privilege::NONE; }
};

/**
 * @brief Checks @p plan against @p held, bringing the driver up no further than @p ceiling.
 *
 * @param[in] plan     What the invocation needs.
 * @param[in] held     What the user holds.
 * @param[in] ceiling  The most of the driver the run may initialize.
 * @return What is missing and the driver level to bring up.
 */
[[nodiscard]] Resolution resolve(const CommandPlan &plan, Privilege held, DriverMode ceiling = DriverMode::Full);

/// An entry of a command's option table that declares what its option needs.
template <typename Entry>
concept PlannedOption = requires(const Entry &entry) {
	{ entry.enabled } -> std::convertible_to<bool>;
	{ entry.required } -> std::convertible_to<Privilege>;
	{ entry.driver } -> std::convertible_to<DriverMode>;
};

/// A PlannedOption whose entries also say whether their option is served without engines.
template <typename Entry>
concept EngineFreePlannedOption = PlannedOption<Entry> && requires(const Entry &entry) {
	{ entry.servedWithoutEngines } -> std::convertible_to<bool>;
};

/**
 * @brief The plan of a command whose options alone decide what it needs.
 *
 * Each table entry declares the privilege and driver mode its option needs, and may say that it
 * is served without engines; the plan is what every enabled option needs together.
 *
 * @param[in] options The command's option table, as its parser filled it.
 *
 * @retval plan Every enabled option's privilege, the highest driver mode any of them needs, and
 *              whether any is served without engines.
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
			if constexpr (EngineFreePlannedOption<typename Table::mapped_type>) {
				plan.servedWithoutEngines = plan.servedWithoutEngines || entry.servedWithoutEngines;
			}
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
	bool zeInitAllowed{true};		 ///< false when DISABLE_ZEINIT_ENV turns the compute runtime off
};

/**
 * @brief The access of this run.
 *
 * @retval access What setRunAccess() last set; nothing held and zeInit allowed before that.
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
 * @param[in] requested The resolved driver mode was DriverMode::Full.
 */
void setComputeRuntimeRequested(bool requested) noexcept;

/**
 * @brief Whether this run asked for the compute runtime (it may still have failed to start).
 *
 * @retval true  The resolved driver mode was DriverMode::Full.
 * @retval false It was not: DISABLE_ZEINIT_ENV is set, or the command needs no driver or must stay on sysman.
 */
[[nodiscard]] bool computeRuntimeRequested() noexcept;

/// Data a command attempted and got nothing back for, where a privilege is the likely cause.
enum class Unavailable : std::uint8_t
{
	EuMetrics,			 ///< The OA stream behind the EU metrics
	VfEngineUtilization, ///< The GPU PMU behind VF engine utilization
	ComputeRuntime,		 ///< A value only the compute runtime reports, which DISABLE_ZEINIT_ENV left out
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
 * @brief Whether a value of DISABLE_ZEINIT_ENV turns the compute runtime off.
 *
 * @param[in] value  The variable's value, or nullopt when it is not set.
 *
 * @retval true   "true", "1", "yes" or "on", in any case.
 * @retval false  Not set, or any other value, e.g. "false" or "0".
 */
[[nodiscard]] bool zeInitDisabledBy(const std::optional<std::string> &value) noexcept;

/**
 * @brief How to obtain every capability in @p set, joined for a diagnostic message.
 *
 * @param[in] set  Capabilities to describe, e.g. Resolution::missing.
 * @retval "a; and b"  One phrase per capability, lowest bit first.
 * @retval ""          @p set is empty.
 */
[[nodiscard]] std::string describeAll(Privilege set);

#endif // IAL_REQUIREMENTS_H
