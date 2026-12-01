/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "eu_stall.h"
#include "eu_stall_detail.h"

#include <cerrno>

// The definition under test, from eu_stall.cpp; <sys/ioctl.h> would declare it noexcept.
extern "C" int ioctl(int fd, unsigned long request, ...); // NOLINT(cert-dcl50-cpp)

namespace {

using eu_stall_detail::IOCTL_XE_OBSERVATION;
using eu_stall_detail::ObservationParam;

constexpr ObservationParam EU_STALL_OPEN{.observationType = eu_stall_detail::OBSERVATION_TYPE_EU_STALL,
										 .observationOp = eu_stall_detail::OBSERVATION_OP_STREAM_OPEN};
constexpr ObservationParam OA_OPEN{.observationType = 0, .observationOp = eu_stall_detail::OBSERVATION_OP_STREAM_OPEN};
constexpr ObservationParam EU_STALL_ADD_CONFIG{.observationType = eu_stall_detail::OBSERVATION_TYPE_EU_STALL,
											   .observationOp = 1};

static_assert(eu_stall_detail::opensEuStallStream(IOCTL_XE_OBSERVATION, &EU_STALL_OPEN));
static_assert(!eu_stall_detail::opensEuStallStream(IOCTL_XE_OBSERVATION, &OA_OPEN));
static_assert(!eu_stall_detail::opensEuStallStream(IOCTL_XE_OBSERVATION, &EU_STALL_ADD_CONFIG));
static_assert(!eu_stall_detail::opensEuStallStream(IOCTL_XE_OBSERVATION, nullptr));
static_assert(!eu_stall_detail::opensEuStallStream(IOCTL_XE_OBSERVATION + 1, &EU_STALL_OPEN));

/// errno of an observation ioctl on a descriptor that is never open, so the kernel answers EBADF.
[[nodiscard]] int observationErrno(const ObservationParam &param)
{
	ObservationParam copy = param;
	errno = 0;
	CHECK(ioctl(-1, IOCTL_XE_OBSERVATION, &copy) == -1);
	return errno;
}

} // namespace

TEST_CASE("EU stall stream opens are refused only once asked, and nothing else is")
{
	// Order matters: the refusal cannot be lifted.
	CHECK(observationErrno(EU_STALL_OPEN) == EBADF);

	refuseEuStallStreams();
	CHECK(observationErrno(EU_STALL_OPEN) == EACCES);
	CHECK(observationErrno(OA_OPEN) == EBADF);
	CHECK(observationErrno(EU_STALL_ADD_CONFIG) == EBADF);
}
