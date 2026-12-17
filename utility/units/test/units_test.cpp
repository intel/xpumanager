/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "units.h"

#include <concepts>
#include <cstdint>
#include <limits>

using namespace xpum::units;

// A coarser unit converts implicitly; a finer one only through powerCast.
static_assert(std::convertible_to<Watts, Milliwatts>);
static_assert(!std::convertible_to<Milliwatts, Watts>);
static_assert(!std::convertible_to<int64_t, Watts>);

TEST_CASE("watts convert to milliwatts exactly")
{
	CHECK(Milliwatts{175_W}.count() == 175'000);
	CHECK(Milliwatts{Watts{0}}.count() == 0);
	// The largest number of watts the CLI parses does not overflow.
	constexpr Milliwatts largest = Watts{std::numeric_limits<uint32_t>::max()};
	CHECK(largest.count() == int64_t{std::numeric_limits<uint32_t>::max()} * 1000);
}

TEST_CASE("milliwatts convert to watts truncated toward zero")
{
	CHECK(powerCast<Watts>(187'500_mW).count() == 187);
	CHECK(powerCast<Watts>(999_mW).count() == 0);
	CHECK(powerCast<Watts>(Milliwatts{-1'500}).count() == -1);
	CHECK(powerCast<Milliwatts>(2_W).count() == 2'000);
}

TEST_CASE("powers in different units compare by value")
{
	CHECK(175_W == 175'000_mW);
	CHECK(174_W < 174'001_mW);
	CHECK(187'500_mW > 187_W);
	CHECK(187'500_mW < 188_W);
}
