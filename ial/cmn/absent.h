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
#include <ze_api.h>
#include <optional>
#include <string>
#include <string_view>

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
 * @brief Whether this run left the compute runtime out: DISABLE_ZEINIT_ENV is set, or the command
 *        must stay on sysman (config --reset).
 *
 * Only then is "needs zeInit" the reason a compute-only value is absent: when zeInit was asked
 * for but failed, the value is absent for a reason the run cannot name.
 *
 * @retval true  The run did not ask for the compute runtime.
 * @retval false It did.
 */
[[nodiscard]] bool computeRuntimeWithheld() noexcept;

/**
 * @brief The absent value for a read that failed with @p result.
 *
 * The HAL fails a read of a value only the compute runtime reports with
 * ZE_RESULT_ERROR_UNINITIALIZED when the run has no compute handle; this names the reason, so
 * no getter writes it itself.
 *
 * @param[in] result The read's result.
 *
 * @retval absent(NEEDS_ZEINIT) ZE_RESULT_ERROR_UNINITIALIZED and computeRuntimeWithheld().
 * @retval "N/A"                Any other failure: absent for a reason the run cannot name.
 */
[[nodiscard]] std::string absentFor(ze_result_t result);

/**
 * @brief Whether @p result says a value is absent only because the run did not start zeInit.
 *
 * @param[in] result A read's result.
 *
 * Records Unavailable::ComputeRuntime when it returns true, so the run says why once.
 *
 * @retval true  ZE_RESULT_ERROR_UNINITIALIZED and computeRuntimeWithheld().
 * @retval false Otherwise.
 */
[[nodiscard]] bool withheldByZeInit(ze_result_t result) noexcept;

/**
 * @brief The absent value for something that needs @p requirement.
 *
 * @param[in] requirement What reading the value needs.
 * @param[in] meiPath     The device's MEI node, for Requirement::MeiDevice.
 *
 * @retval absent  The reason missingAccess() names, or plain N/A when it names none.
 */
[[nodiscard]] std::string absentFor(Requirement requirement, const std::string &meiPath = {});
