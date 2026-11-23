/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef IAL_REQUIREMENTS_H
#define IAL_REQUIREMENTS_H

#include <array>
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
inline constexpr std::string_view DISABLE_ZE_ENV = "XPU_SMI_DISABLE_ZE";

/**
 * @brief A command feature that is skipped when its privilege is not held.
 *
 * Declaring the driver level next to the capability keeps the two in one
 * place: the dispatcher brings up @c driver only while the feature is available.
 */
struct OptionalFeature
{
	std::string_view name;				 ///< User-facing, e.g. "EU active/stall columns"
	Privilege capability;				 ///< What the feature needs, all of it
	DriverMode driver{DriverMode::None}; ///< Driver level the feature needs while it runs
	bool announce{true};				 ///< Notice when skipped; false where a fallback still serves the feature
};

/// The EU metrics: the compute runtime's metric streamer (zet), behind the observation privilege.
inline constexpr OptionalFeature EU_METRICS{"EU metrics", Privilege::PerfObserve, DriverMode::Full};

/**
 * The ECC state where sysman cannot read it (unprivileged): only the compute runtime sets the
 * core property flag it falls back to. Without it the state reads "N/A (needs zeInit)".
 */
inline constexpr OptionalFeature ECC_FLAG{
	.name = "ECC state", .capability = Privilege::NONE, .driver = DriverMode::Full, .announce = false};

/// Optional features of a command that samples EU metrics.
inline constexpr std::array EU_FEATURES{EU_METRICS};

/// Optional features of a command that shows the ECC state.
inline constexpr std::array ECC_FEATURES{ECC_FLAG};

/// Optional features of the default view.
inline constexpr std::array DEFAULT_VIEW_FEATURES{ECC_FLAG};

/**
 * @brief What one invocation needs, decided from its arguments before any driver call.
 */
struct CommandPlan
{
	DriverMode driver{DriverMode::SysmanOnly}; ///< Baseline, before any optional feature
	Privilege required{Privilege::NONE};	   ///< Missing any of these: refuse before driver init
	/// Skipped with a notice when not held. Must view static storage: a plan outlives the call that made it.
	std::span<const OptionalFeature> optional{};
};

/**
 * @brief A plan checked against what the user holds. Pure data: the caller reports it.
 */
struct Resolution
{
	Privilege missing{Privilege::NONE};		 ///< Required but not held
	DriverMode driver{DriverMode::None};	 ///< Baseline raised by every available optional feature, then capped
	std::vector<OptionalFeature> skipped{};	 ///< Optional features not held, in declaration order
	bool baselineWithheld{false};			 ///< The plan itself wanted the compute runtime, which the cap left out
	std::vector<OptionalFeature> withheld{}; ///< Held optional features the cap left out, in declaration order

	[[nodiscard]] bool permitted() const noexcept { return missing == Privilege::NONE; }
};

/**
 * @brief Checks @p plan against @p held, bringing the driver up no further than @p ceiling.
 *
 * @param[in] plan     What the invocation needs.
 * @param[in] held     What the user holds.
 * @param[in] ceiling  The most of the driver the run may initialize.
 * @return What is missing, the driver level to bring up, and what is skipped.
 */
[[nodiscard]] Resolution resolve(const CommandPlan &plan, Privilege held, DriverMode ceiling = DriverMode::Full);

/**
 * @brief What this run may do, decided once in main() before any driver call or thread.
 *
 * The one source of truth for the dispatcher and for the getters that say why a value is
 * missing. Read-only once set, so it is safe to read from any thread.
 */
struct RunAccess
{
	Privilege held{Privilege::NONE}; ///< What the user holds
	bool zeInitAllowed{true};		 ///< false when DISABLE_ZE_ENV turns the compute runtime off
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
 * @brief Whether a value of DISABLE_ZE_ENV turns the compute runtime off.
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
