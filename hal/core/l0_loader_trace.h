/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef HAL_CORE_L0_LOADER_TRACE_H
#define HAL_CORE_L0_LOADER_TRACE_H

/**
 * XPU_SMI_L0_LOADER_API_TRACE: has the Level Zero loader log every API call xpu-smi makes, with its
 * arguments and result, to stderr.
 *
 * The loader's validation layer does the logging, so no call site changes and a run without
 * the variable does not load the layer. xpu-smi only sets the loader's own variables before
 * zesInit; a variable the user set already is left as it is.
 */

#include "utility/compat/format.h"
#include <os.h>

#include <array>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace xpum::l0_loader_trace {

/// How much of the Level Zero API the loader logs.
enum class Level
{
	Off,
	Errors, ///< Every call as it starts; a result only for calls that do not return ZE_RESULT_SUCCESS.
	All,
};

/// One environment variable the loader reads.
struct LoaderVar
{
	const char *name;
	const char *value;
};

inline constexpr const char *ENV_NAME = "XPU_SMI_L0_LOADER_API_TRACE";

namespace detail {

// ZE_ENABLE_PARAMETER_VALIDATION stays off: it can fail calls the driver would take, so a traced
// run would not behave like the run being diagnosed.
inline constexpr auto ERRORS_VARS = std::to_array<LoaderVar>({
	{"ZE_ENABLE_VALIDATION_LAYER", "1"},
	{"ZEL_ENABLE_LOADER_LOGGING", "1"},
	{"ZEL_LOADER_LOGGING_LEVEL", "trace"},
	{"ZEL_LOADER_LOG_CONSOLE", "1"},
	{"ZEL_LOADER_LOGGING_ENABLE_SUCCESS_PRINT", "0"},
});

inline constexpr auto ALL_VARS = [] {
	auto vars = ERRORS_VARS;
	vars.back().value = "1";
	return vars;
}();

} // namespace detail

/**
 * @brief Reads an XPU_SMI_L0_LOADER_API_TRACE value.
 *
 * @param[in] value The value, e.g. "1".
 *
 * @retval Level::Off     "0" or empty.
 * @retval Level::Errors  "errors".
 * @retval Level::All     "1" or "all".
 * @retval nullopt        Anything else.
 */
[[nodiscard]] constexpr std::optional<Level> parseLevel(std::string_view value) noexcept
{
	if (value.empty() || value == "0") {
		return Level::Off;
	}
	if (value == "1" || value == "all") {
		return Level::All;
	}
	if (value == "errors") {
		return Level::Errors;
	}
	return std::nullopt;
}

/**
 * @brief The loader variables that log the calls @p level asks for.
 *
 * @param[in] level What to log.
 *
 * @retval empty     @p level is Level::Off.
 * @retval variables What to set before zesInit.
 */
[[nodiscard]] constexpr std::span<const LoaderVar> loaderVars(Level level) noexcept
{
	switch (level) {
	case Level::Errors:
		return detail::ERRORS_VARS;
	case Level::All:
		return detail::ALL_VARS;
	case Level::Off:
		break;
	}
	return {};
}

/**
 * @brief Writes "[xpu-smi] <message>" to stderr, whatever the log level.
 *
 * Logging is muted during driver init, and whoever set XPU_SMI_L0_LOADER_API_TRACE is waiting for output.
 */
template <typename... Args> void note(xpum::compat::format_string<Args...> fmt, Args &&...args)
{
	const std::string line = "[xpu-smi] " + xpum::compat::format(fmt, std::forward<Args>(args)...);
	std::ignore = std::fputs(line.c_str(), stderr); // nowhere to report a failed write to stderr
}

/**
 * @brief Whether XPU_SMI_L0_LOADER_API_TRACE asks for a trace in this process.
 *
 * @retval true  The variable is set to a value that traces.
 * @retval false It is unset, "0", or not a value parseLevel() takes.
 */
[[nodiscard]] inline bool enabled()
{
	const std::optional<std::string> value = getEnv(ENV_NAME);
	return value && parseLevel(*value).value_or(Level::Off) != Level::Off;
}

/**
 * @brief Sets the loader variables XPU_SMI_L0_LOADER_API_TRACE asks for; call before zesInit.
 *
 * A variable that is already set is left alone. An unrecognised value is reported and traces
 * nothing.
 */
inline void enableLoaderLogging()
{
	const std::optional<std::string> value = getEnv(ENV_NAME);
	if (!value) {
		return;
	}
	const std::optional<Level> level = parseLevel(*value);
	if (!level) {
		note("{}={} is not 0, 1, all or errors; Level Zero calls are not traced.\n", ENV_NAME, *value);
		return;
	}
	for (const auto &[name, setting] : loaderVars(*level)) {
		if (!hasEnv(name)) {
			SETENV(name, setting); // NOLINT(concurrency-mt-unsafe)
		}
	}
}

} // namespace xpum::l0_loader_trace

#endif /* HAL_CORE_L0_LOADER_TRACE_H */
