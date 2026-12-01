/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file defines ioctl() itself. The Level Zero runtime is a library xpu-smi loads at run time,
 * and its calls go to the first ioctl() the dynamic linker finds. ial/cli/xpu-smi.dynamic-list
 * exports this one from the executable, so it comes before libc's. It passes every call on
 * unchanged, except the EU stall stream opens that refuseEuStallStreams() turns away.
 *
 * <sys/ioctl.h> is not included: its declaration carries a glibc exception specification that this
 * C-ABI definition does not repeat.
 */

#include "eu_stall.h"
#include "eu_stall_detail.h"

#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdarg>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

std::atomic_flag euStallRefused; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

using IoctlFn = int (*)(int, unsigned long, ...);

/// The ioctl() this one stands in front of: libc's, or the next preloaded one.
[[nodiscard]] IoctlFn nextIoctl() noexcept
{
	static const auto next = std::bit_cast<IoctlFn>(dlsym(RTLD_NEXT, "ioctl"));
	return next;
}

} // namespace

void refuseEuStallStreams() noexcept { euStallRefused.test_and_set(std::memory_order_release); }

// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-array-to-pointer-decay,cert-dcl50-cpp)
extern "C" int ioctl(int fd, unsigned long request, ...)
{
	va_list rest;
	va_start(rest, request);
	void *const arg = va_arg(rest, void *);
	va_end(rest);

	if (euStallRefused.test(std::memory_order_acquire) &&
		eu_stall_detail::opensEuStallStream(request, static_cast<const eu_stall_detail::ObservationParam *>(arg))) {
		errno = EACCES;
		return -1;
	}
	if (const IoctlFn next = nextIoctl(); next != nullptr) {
		return next(fd, request, arg);
	}
	return static_cast<int>(syscall(SYS_ioctl, fd, request, arg));
}
// NOLINTEND(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-array-to-pointer-decay,cert-dcl50-cpp)
