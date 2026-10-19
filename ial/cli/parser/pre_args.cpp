/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "pre_args.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>

namespace {

// Declarative flag specification for pre-extraction.
struct FlagSpec
{
	std::string_view longName;	// "--flag"; equals form ("--flag=value") is derived at match time
	std::string_view shortFlag; // "-f" short alias, or empty to disable
	std::string *value;			// receives the extracted value (always non-null)
	std::optional<std::reference_wrapper<bool>> matchedFlag; // set to true when matched; nullopt = unused
	std::string_view defaultIfBare; // stored when flag has no trailing argument; empty = disallow bare
	// Receives longName when this flag matches, so aliases writing one `value` can be told apart.
	// Assigned on every match, so it always agrees with whichever flag wrote `value` last.
	std::string_view *matchedName = nullptr;
};

// Try to extract one flag from argv[i], advancing i if the value is space-separated.
bool tryExtractFlag(const FlagSpec &spec, std::string_view a, std::size_t &i, std::span<char *const> argv)
{
	// --flag=value inline form (equals sign immediately after the flag name)
	if (a.size() > spec.longName.size() && a.starts_with(spec.longName) && a[spec.longName.size()] == '=') {
		*spec.value = a.substr(spec.longName.size() + 1);
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	// -fVALUE or -f=VALUE short-flag inline form
	if (!spec.shortFlag.empty() && a.starts_with(spec.shortFlag) && a.size() > spec.shortFlag.size()) {
		auto val = a.substr(spec.shortFlag.size());
		if (val.starts_with('=')) {
			val.remove_prefix(1);
		}
		*spec.value = std::string{val};
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	// --flag value or -f value (space-separated next token), or bare --flag
	if (a == spec.longName || (!spec.shortFlag.empty() && a == spec.shortFlag)) {
		if (i + 1 < argv.size() && (spec.defaultIfBare.empty() || argv[i + 1][0] != '-')) {
			*spec.value = argv[++i];
		} else if (!spec.defaultIfBare.empty()) {
			*spec.value = std::string{spec.defaultIfBare};
		} else {
			return false;
		}
		if (spec.matchedFlag) {
			spec.matchedFlag->get() = true;
		}
		return true;
	}
	return false;
}

} // namespace

/**
 * @brief Splits top-level flags that CLI11 can't handle cleanly from the rest of argv.
 *
 * Pre-extraction is needed for:
 *   - --loop-ms: multi-char short flag that CLI11 rejects
 *   - --query-gpu: optional-value flag (bare --query-gpu + -d POWER is valid)
 *   - top-level flags that share names with subcommand flags (--id, --display, --all, etc.)
 *
 * Only long-form options are supported in v2.0 (short aliases removed except -f).
 *
 * Extraction stops at the first token that is neither an option nor an option
 * value, i.e. the subcommand name.  Everything from there on belongs to the
 * subcommand and is passed through untouched, so `-f out.txt ps --count 2` keeps
 * the subcommand's own --count instead of taking it as the top-level flag.
 *
 * @param[in] argv Full argument vector, including the program name at index 0.
 * @retval {pre, rest} Extracted top-level flags and the remaining tokens in order.
 */
PreArgsResult extractPreArgs(std::span<char *const> argv)
{
	PreArgs pre;
	const auto flagSpecs = std::to_array<FlagSpec>({
		{.longName = "--id",
		 .shortFlag = "",
		 .value = &pre.deviceSpec,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--device",
		 .shortFlag = "",
		 .value = &pre.deviceSpec,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--display",
		 .shortFlag = "",
		 .value = &pre.displayType,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "",
		 .matchedName = &pre.displayFlag},
		{.longName = "--metrics",
		 .shortFlag = "",
		 .value = &pre.displayType,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "",
		 .matchedName = &pre.displayFlag},
		{.longName = "--loop-ms",
		 .shortFlag = "",
		 .value = &pre.loopStr,
		 .matchedFlag = std::ref(pre.loopInMs),
		 .defaultIfBare = ""},
		{.longName = "--loop",
		 .shortFlag = "",
		 .value = &pre.loopStr,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = "1"},
		{.longName = "--count",
		 .shortFlag = "",
		 .value = &pre.countStr,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
		{.longName = "--file",
		 .shortFlag = "-f",
		 .value = &pre.logFilePath,
		 .matchedFlag = std::nullopt,
		 .defaultIfBare = ""},
	});

	std::vector<std::string> argvVec;
	constexpr std::string_view queryGpuEqPrefix = "--query-gpu=";
	for (std::size_t i = 1; i < argv.size(); ++i) {
		const std::string_view a{argv[i]};
		if (a.starts_with(queryGpuEqPrefix)) {
			pre.queryGpuFlag = true;
			pre.queryGpu = std::string{a.substr(queryGpuEqPrefix.size())};
			continue;
		}
		if (a == "--query-gpu") {
			pre.queryGpuFlag = true;
			if (i + 1 < argv.size() && argv[i + 1][0] != '-') {
				pre.queryGpu = argv[++i];
			}
			continue;
		}
		// Extraction stops at the subcommand name, so a --all after it stays with the
		// subcommand (ps --all).
		if (a == "--all") {
			pre.showAll = true;
			continue;
		}
		if (std::ranges::any_of(flagSpecs, [&](const FlagSpec &spec) {
				if (!tryExtractFlag(spec, a, i, argv)) {
					return false;
				}
				if (spec.matchedName != nullptr) {
					*spec.matchedName = spec.longName;
				}
				return true;
			})) {
			continue;
		}
		// CLI11 parses --format itself; keep its value attached so it is not taken
		// for the subcommand name below.
		if (a == "--format" && i + 1 < argv.size()) {
			argvVec.emplace_back(a);
			argvVec.emplace_back(argv[++i]);
			continue;
		}
		if (!a.starts_with('-')) {
			argvVec.insert(argvVec.end(), argv.begin() + static_cast<std::ptrdiff_t>(i), argv.end());
			break;
		}
		argvVec.emplace_back(a);
	}
	return {pre, std::move(argvVec)};
}
