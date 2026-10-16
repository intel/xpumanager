/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmds.h"
#include "driver_util.h"
#include <CLI/CLI.hpp>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <ranges>
#include <string_view>
#include <tuple>

// Out of line: GCC 13 at -O3 inlines these into emplace_back on an empty vector
// and then warns that the write lands in a zero-sized region (a false positive).
helpCmd::helpCmd(GAP gap, const char *fmt, ...) : char_gap{static_cast<int>(gap)}
{
	va_list args;
	va_start(args, fmt);
	vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
}

helpCmd::helpCmd(GAP gap) : char_gap{static_cast<int>(gap)} {}

/**
 * @brief Prints formatted help information for command line interfaces
 *
 * This function displays help content in different formats based on the help type.
 * For SHORT_HELP, it shows a condensed single-line description. For FULL_HELP,
 * it displays comprehensive usage information with proper formatting and spacing.
 *
 * @param helpList Vector of help command structures containing formatted help text
 * @param helpType Type of help to display (SHORT_HELP for brief, FULL_HELP for detailed)
 */
void cmds::printHelp(std::vector<helpCmd> helpList, HELP helpType)
{
	if (helpType == SHORT_HELP) {
		/* Just print the first line of each subcommand's help because it contains the description */
		if (!helpList.empty()) {
			PRINT("  {0:<{1}}{2}\n", name, 28, helpList[0].line);
		}
	} else {
		for (const auto &it2 : helpList) {
			PRINT("{0:<{1}}{2}\n", "", it2.char_gap, it2.line);
		}
	}
}

namespace {

// Every subcommand registers "-h,--help" with CLI11 and finishes parsing before
// it touches a device, so a help request never needs the driver.
[[nodiscard]] bool requestsHelp(std::span<char *const> cmdArgs)
{
	return std::ranges::any_of(cmdArgs, [](std::string_view token) { return token == "-h" || token == "--help"; });
}

} // namespace

/**
 * @brief Reports what the dispatcher must check and bring up before run().
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  @p cmdArgs contains -h or --help.
 * @retval needs(cmdArgs)                Otherwise.
 */
CommandPlan cmds::plan(std::span<char *const> cmdArgs) const
{
	return requestsHelp(cmdArgs) ? CommandPlan{.driver = DriverMode::None} : needs(cmdArgs);
}

/**
 * @brief Reports what this command needs for @p cmdArgs.
 *
 * Only called when @p cmdArgs has no -h/--help. A command that prints help for
 * other forms, such as a bare invocation, returns DriverMode::None for them.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::SysmanOnly}  Default: sysman serves every device query except
 *                                             the few that override this.
 */
CommandPlan cmds::needs(UNUSED std::span<char *const> cmdArgs) const { return {}; }

/**
 * @brief Reports whether run() can still act on @p cmdArgs when the driver fails to initialize.
 *
 * A command that returns true reaches its devices some other way, e.g. through
 * PCI sysfs with driver::findDeviceForRecovery(), so a node whose GPUs Level
 * Zero cannot bring up can still be recovered.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval false  Default: a driver init failure ends the command.
 */
bool cmds::recoversWithoutDriver(UNUSED std::span<char *const> cmdArgs) const { return false; }

/**
 * @brief Resolves a --device value against both the GPUs Level Zero reports and those listed for their state.
 *
 * Each comma-separated selector is looked up among the GPUs listed for their state (e.g. survivability
 * mode) first, so one that names such a GPU is not also reported as an unknown device. A selector that
 * names no GPU is reported and skipped.
 *
 * @param[in] sm   The driver that enumerated the GPUs.
 * @param[in] spec Device indices or PCI addresses, comma-separated; empty selects every GPU.
 *
 * @return The selected GPUs of each kind, without duplicates, in the order they were named.
 */
/**
 * @brief Moves the devices in survivability mode that have no compute handle to the devices shown by their state.
 *
 * When the compute runtime cannot come up, Sysman alone lists every device (see driver::smOnlyEnumerate()),
 * including those in survivability mode. Such a device has only its state to show, so it is shown the way
 * the devices listed for their state are; its index is unchanged.
 *
 * @param[in,out] selected The selected devices.
 */
static void showSurvivabilityByState(SelectedDevices &selected)
{
	auto stateOnly = [](const devInfo &d) { return d.deviceHdl == nullptr && d.dev->isInSurvMode(); };
	std::ranges::copy_if(selected.normal, std::back_inserter(selected.survivability), stateOnly);
	std::erase_if(selected.normal, stateOnly);
}

SelectedDevices selectDevices(driver &sm, std::string_view spec)
{
	SelectedDevices selected;
	if (spec.empty()) {
		std::ignore = sm.findDevice("", &selected.normal);
		sm.findSurvDevice("", &selected.survivability);
		showSurvivabilityByState(selected);
		return selected;
	}
	for (const auto part : spec | std::views::split(',')) {
		const std::string token{part.begin(), part.end()};
		if (token.empty()) {
			continue;
		}
		const std::size_t before = selected.survivability.size();
		sm.findSurvDevice(token.c_str(), &selected.survivability);
		if (selected.survivability.size() == before) {
			// A selector that matches nothing is logged by findDevice.
			std::ignore = sm.findDevice(token.c_str(), &selected.normal);
		}
	}
	xpum::detail::deduplicateByIndex(selected.normal);
	xpum::detail::deduplicateByIndex(selected.survivability);
	showSurvivabilityByState(selected);
	return selected;
}

/**
 * @brief Parses @p cmdArgs with @p app, printing nothing.
 *
 * Lets needs() read the options a command declares for run() from the same
 * CLI11 declaration, so the two cannot disagree about a flag's spelling.
 *
 * @param[in,out] app      Options declared exactly as run() declares them.
 * @param[in]     cmdArgs  argv tokens after the subcommand name.
 *
 * @retval true   The arguments parsed; @p app's bound variables hold them.
 * @retval false  A parse error or a help request, both of which run() reports
 *                before it touches a device.
 */
bool parsesCleanly(CLI::App &app, std::span<char *const> cmdArgs)
{
	// CLI11's vector form takes the arguments in reverse order.
	std::vector<std::string> reversed(cmdArgs.rbegin(), cmdArgs.rend());
	try {
		app.parse(reversed);
	} catch (const CLI::Error &) {
		return false;
	}
	return true;
}
