/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "common.h"
#include "utility/scope_exit.h"
#include <atomic>
#include <chrono>

namespace {

std::atomic<int> progressCalls{0}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

void countProgress() noexcept { progressCalls.fetch_add(1); }

} // namespace

TEST_CASE("A pause is cut to what the budget has left instead of giving up")
{
	amcCollisionBudget().reset();
	CHECK(amcCollisionBudget().take(std::chrono::milliseconds{0}, AMC_COLLISION_BUDGET * 2) == AMC_COLLISION_BUDGET);
	CHECK(amcCollisionBudget().left() == std::chrono::milliseconds{0});
	CHECK(amcCollisionBudget().take(std::chrono::milliseconds{0}, std::chrono::milliseconds{100}) ==
		  std::chrono::milliseconds{0});
}

TEST_CASE("A pause too short to take does not use up the budget")
{
	amcCollisionBudget().reset();
	const auto almostAll = AMC_COLLISION_BUDGET - AMC_RETRY_DELAY_MIN / 2;
	CHECK(amcCollisionBudget().take(std::chrono::milliseconds{0}, almostAll) == almostAll);
	const auto left = amcCollisionBudget().left();
	CHECK(amcCollisionBudget().take(std::chrono::milliseconds{0}, std::chrono::milliseconds{100}) ==
		  std::chrono::milliseconds{0});
	CHECK(amcCollisionBudget().left() == left);
}

TEST_CASE("Time spent on a collided request is charged even when no pause is taken")
{
	amcCollisionBudget().reset();
	CHECK(amcCollisionBudget().take(std::chrono::milliseconds{300}, std::chrono::milliseconds{0}) ==
		  std::chrono::milliseconds{0});
	CHECK(amcCollisionBudget().left() == AMC_COLLISION_BUDGET - std::chrono::milliseconds{300});
}

TEST_CASE("Retry pauses grow per collision and stay within their bounds")
{
	for (int attempt = 1; attempt <= AMC_TRANSIENT_ATTEMPTS; ++attempt) {
		const auto pause = amcRetryDelay(attempt);
		CHECK(pause >= AMC_RETRY_DELAY_MIN);
		CHECK(pause <= std::min(AMC_RETRY_DELAY_MAX * (1 << (attempt - 1)), AMC_RETRY_DELAY_CAP));
	}
}

TEST_CASE("Random first Instance IDs are valid")
{
	for (int i = 0; i < 100; ++i) {
		const auto id = amcRandomInstanceId();
		CHECK(id >= 1);
		CHECK(id <= 31);
	}
}

TEST_CASE("A lease is held only between start and stop")
{
	AmcLeaseLimits limits;
	CHECK_FALSE(limits.held());
	limits.start();
	CHECK(limits.held());
	limits.stop();
	CHECK_FALSE(limits.held());
}

TEST_CASE("A collision is recorded until it is cleared")
{
	AmcLeaseLimits limits;
	CHECK_FALSE(limits.collided());
	limits.noteCollision();
	CHECK(limits.collided());
	limits.clearCollisions();
	CHECK_FALSE(limits.collided());
}

TEST_CASE("Progress is reported through the hook only while one is set")
{
	const ScopeExit unhook{[] { amcSetProgressHook(nullptr); }};
	progressCalls = 0;
	amcNoteProgress();
	CHECK(progressCalls == 0);
	amcSetProgressHook(&countProgress);
	amcNoteProgress();
	CHECK(progressCalls == 1);
}
