/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

// Builds without -Dextensions=true. The extensions build uses extensions/cpu_visible_memory.cpp.

#include "cpu_visible_memory.h"
#include "debug.h"

/**
 * @brief Keeps the handles. The CPU visible memory needs an extensions build.
 *
 * @param[in] driver       The ZES driver handle.
 * @param[in] device       The ZES device handle.
 * @param[in] reportsUsage Whether the kernel driver reports the CPU visible use for this device.
 * @return ZE_RESULT_SUCCESS
 */
ze_result_t cpuVisibleMemory::init(zes_driver_handle_t driver, zes_device_handle_t device, bool reportsUsage)
{
	zesDriver = driver;
	zesDevice = device;
	usageReported = reportsUsage;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief The CPU visible memory, which this build cannot read.
 *
 * @param[out] state Left unchanged.
 * @return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE
 */
ze_result_t cpuVisibleMemory::getState(UNUSED CpuVisibleMemoryState &state)
{
	DBG("CPU visible memory needs an extensions build\n");
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}
