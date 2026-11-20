/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "absent.h"
#include "device.h"

std::string absent(std::string_view reason)
{
	if (reason.empty()) {
		return "N/A";
	}
	std::string encoded{ABSENT_MARK};
	encoded += reason;
	return encoded;
}

std::optional<std::string_view> absentReason(std::string_view value) noexcept
{
	if (value.empty() || value.front() != ABSENT_MARK) {
		return std::nullopt;
	}
	return value.substr(1);
}

std::string forText(std::string_view value)
{
	if (const auto reason = absentReason(value)) {
		return "N/A (" + std::string{*reason} + ")";
	}
	return std::string{value};
}

std::string forData(std::string_view value) { return absentReason(value) ? "N/A" : std::string{value}; }

namespace {

void toData(nlohmann::ordered_json &json)
{
	if (json.is_string()) {
		if (absentReason(json.get_ref<const std::string &>())) {
			json = "N/A";
		}
		return;
	}
	// Iterating a number or null yields the value itself, so only containers are walked.
	if (!json.is_structured()) {
		return;
	}
	for (auto &child : json) {
		toData(child);
	}
}

} // namespace

nlohmann::ordered_json jsonForData(nlohmann::ordered_json json)
{
	toData(json);
	return json;
}

bool computeRuntimeWithheld() noexcept { return !runAccess().zeInitAllowed; }

std::optional<std::string> withoutComputeRuntime(const devInfo &d)
{
	if (d.deviceHdl != nullptr) {
		return std::nullopt;
	}
	return computeRuntimeWithheld() ? absent(NEEDS_ZEINIT) : std::string{"N/A"};
}

bool euWithheldByZeInit() noexcept
{
	return computeRuntimeWithheld() && hasAll(runAccess().held, Privilege::PerfObserve);
}

std::string absentFor(Requirement requirement, const std::string &meiPath)
{
	return absent(missingAccess(requirement, meiPath).value_or(std::string{}));
}
