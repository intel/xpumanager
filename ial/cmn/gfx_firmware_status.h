/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef GFX_FIRMWARE_STATUS_H
#define GFX_FIRMWARE_STATUS_H

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace discovery {

/**
 * @brief Tells whether a displayed GFX firmware version carries any content.
 *
 * @param[in] firmwareVersion GFX firmware version displayed to the user
 * @return true when the version contains at least one non-whitespace character
 */
[[nodiscard]] inline bool hasReadableGfxFirmwareVersion(std::string_view firmwareVersion)
{
	return std::any_of(firmwareVersion.cbegin(), firmwareVersion.cend(),
					   [](char c) { return std::isspace(static_cast<unsigned char>(c)) == 0; });
}

/**
 * @brief Tells whether the GSC answered a version query that Level Zero Sysman did not report.
 *
 * The raw status is read by xpu-smi itself over the GPU's MEI node and stays "unknown"
 * (or empty) unless that read included a successful GFX firmware version query. A raw
 * status other than that, next to a blank Sysman version, means the firmware is reachable
 * and only Sysman, which reads it through the system IGSC library, failed to report it.
 *
 * @param[in] firmwareVersion GFX firmware version reported by Level Zero Sysman
 * @param[in] firmwareStatus Raw GFX firmware status read over the GPU's MEI node
 * @return true when the GSC answered but Sysman reported no GFX firmware version
 */
[[nodiscard]] inline bool isGfxVersionMissingFromSysman(std::string_view firmwareVersion,
														std::string_view firmwareStatus)
{
	return !firmwareStatus.empty() && firmwareStatus != "unknown" && !hasReadableGfxFirmwareVersion(firmwareVersion);
}

/**
 * @brief Normalizes GFX firmware status against the corresponding displayed version.
 *
 * A healthy status is valid only when the firmware version contains at least
 * one non-whitespace character. Explicit firmware error statuses are preserved.
 *
 * @param[in] firmwareVersion GFX firmware version displayed to the user
 * @param[in] firmwareStatus Raw GFX firmware status
 * @return Normalized status, or "unknown" when a healthy status cannot be verified
 */
[[nodiscard]] inline std::string resolveGfxFirmwareStatus(std::string_view firmwareVersion,
														  std::string_view firmwareStatus)
{
	if (firmwareStatus.empty()) {
		return "unknown";
	}

	if (firmwareStatus == "Success") {
		firmwareStatus = "normal";
	}

	if (!hasReadableGfxFirmwareVersion(firmwareVersion) && firmwareStatus == "normal") {
		return "unknown";
	}
	return std::string(firmwareStatus);
}

} // namespace discovery

#endif
