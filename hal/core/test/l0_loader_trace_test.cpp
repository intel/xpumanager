/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
// doctest defines INFO(expr); logger.h, pulled in via os.h, defines INFO(fmt, ...).
#undef INFO

#include "l0_loader_trace.h"

#include <algorithm>
#include <span>
#include <string_view>

using xpum::l0_loader_trace::Level;
using xpum::l0_loader_trace::LoaderVar;
using xpum::l0_loader_trace::loaderVars;
using xpum::l0_loader_trace::parseLevel;

namespace {

[[nodiscard]] constexpr std::string_view valueOf(std::span<const LoaderVar> vars, std::string_view name)
{
	const auto found = std::ranges::find(vars, name, [](const LoaderVar &v) { return std::string_view{v.name}; });
	return found == vars.end() ? std::string_view{} : std::string_view{found->value};
}

constexpr std::string_view SUCCESS_PRINT = "ZEL_LOADER_LOGGING_ENABLE_SUCCESS_PRINT";

} // namespace

static_assert(parseLevel("") == Level::Off);
static_assert(parseLevel("0") == Level::Off);
static_assert(parseLevel("1") == Level::All);
static_assert(parseLevel("all") == Level::All);
static_assert(parseLevel("errors") == Level::Errors);
static_assert(!parseLevel("2"));
static_assert(!parseLevel("ALL"));
static_assert(!parseLevel(" 1"));
static_assert(!parseLevel("error"));

static_assert(loaderVars(Level::Off).empty());
static_assert(valueOf(loaderVars(Level::Errors), SUCCESS_PRINT) == "0");
static_assert(valueOf(loaderVars(Level::All), SUCCESS_PRINT) == "1");
static_assert(valueOf(loaderVars(Level::All), "ZE_ENABLE_VALIDATION_LAYER") == "1");
static_assert(valueOf(loaderVars(Level::All), "ZEL_ENABLE_LOADER_LOGGING") == "1");
static_assert(valueOf(loaderVars(Level::All), "ZEL_LOADER_LOGGING_LEVEL") == "trace");
static_assert(valueOf(loaderVars(Level::All), "ZEL_LOADER_LOG_CONSOLE") == "1");
static_assert(valueOf(loaderVars(Level::All), "ZE_ENABLE_PARAMETER_VALIDATION").empty());

TEST_CASE("loaderVars: errors and all differ only in success printing")
{
	const auto errors = loaderVars(Level::Errors);
	const auto all = loaderVars(Level::All);
	REQUIRE(errors.size() == all.size());
	for (const auto &[name, value] : errors) {
		if (std::string_view{name} != SUCCESS_PRINT) {
			CHECK(valueOf(all, name) == std::string_view{value});
		}
	}
}
