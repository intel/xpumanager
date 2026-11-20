/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * A value a command could not read, and why. Text reports name the reason after N/A; CSV and
 * JSON, which programs read, show plain N/A.
 *
 * Property values travel as text, through the property getters and the commands' JSON objects,
 * to whichever printer the user chose. An absent value is therefore encoded in that text: the
 * reserved ABSENT_MARK, then the reason. No device reports that control character, so no real
 * value is ever taken for an absent one, and every printer decides explicitly how to show it,
 * through forText() or forData().
 */

#pragma once

#include "requirements.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

struct devInfo;

/// Starts an encoded absent value; the reason follows.
inline constexpr char ABSENT_MARK = '\x1f';

/// Why a value only the compute runtime reports is absent.
inline constexpr std::string_view NEEDS_ZEINIT = "needs zeInit";

/**
 * @brief Encodes an absent value.
 *
 * @param[in] reason Why it is absent, e.g. NEEDS_ZEINIT or missingAccess()'s; empty when unknown.
 *
 * @retval encoded ABSENT_MARK followed by @p reason; plain "N/A" when @p reason is empty.
 */
[[nodiscard]] std::string absent(std::string_view reason);

/**
 * @brief Decodes the reason of an absent value.
 *
 * @param[in] value A value as a getter wrote it.
 *
 * @retval reason  @p value is an absent value made by absent(); a view into @p value.
 * @retval nullopt Any other value, including plain "N/A".
 */
[[nodiscard]] std::optional<std::string_view> absentReason(std::string_view value) noexcept;

/**
 * @brief A value as a text report shows it.
 *
 * @param[in] value A value as a getter wrote it.
 *
 * @retval "N/A (reason)" @p value is an absent value with a reason.
 * @retval value          Otherwise.
 */
[[nodiscard]] std::string forText(std::string_view value);

/**
 * @brief A value as CSV or JSON shows it.
 *
 * @param[in] value A value as a getter wrote it.
 *
 * @retval "N/A"  @p value is an absent value.
 * @retval value  Otherwise.
 */
[[nodiscard]] std::string forData(std::string_view value);

/**
 * @brief @p json with every string passed through forData().
 *
 * @param[in] json An object the commands built for both their text and JSON printers.
 *
 * @retval json A copy for the JSON printer.
 */
[[nodiscard]] nlohmann::ordered_json jsonForData(nlohmann::ordered_json json);

/**
 * @brief Whether this run left the compute runtime out because DISABLE_ZE_ENV turned it off.
 *
 * Only then is "needs zeInit" the reason a compute-only value is absent: when zeInit was allowed
 * but failed, the value is absent for a reason the run cannot name.
 *
 * @retval true  DISABLE_ZE_ENV is set.
 * @retval false zeInit was allowed.
 */
[[nodiscard]] bool computeRuntimeWithheld() noexcept;

/**
 * @brief The value to show for a property of @p d that only the compute runtime reports.
 *
 * Sysman's core properties leave such fields at 0, which would read as a real value.
 *
 * @param[in] d The device.
 *
 * @retval absent  @p d has no compute handle: absent(NEEDS_ZEINIT) when computeRuntimeWithheld(),
 *                 else plain N/A.
 * @retval nullopt @p d has a compute handle; read the property.
 */
[[nodiscard]] std::optional<std::string> withoutComputeRuntime(const devInfo &d);

/**
 * @brief Whether the EU metrics of this run are missing only because DISABLE_ZE_ENV is set.
 *
 * A user without the observation privilege gets no EU metrics either way, and the run's notice
 * says so.
 *
 * @retval true  computeRuntimeWithheld() and the user may open an observation stream.
 * @retval false Otherwise.
 */
[[nodiscard]] bool euWithheldByZeInit() noexcept;

/**
 * @brief The absent value for something that needs @p requirement.
 *
 * @param[in] requirement What reading the value needs.
 * @param[in] meiPath     The device's MEI node, for Requirement::MeiDevice.
 *
 * @retval absent  The reason missingAccess() names, or plain N/A when it names none.
 */
[[nodiscard]] std::string absentFor(Requirement requirement, const std::string &meiPath = {});
