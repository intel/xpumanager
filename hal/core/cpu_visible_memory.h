/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CPU_VISIBLE_MEMORY_H
#define _CPU_VISIBLE_MEMORY_H

#include "sysman.h"
#include <cstdint>
#include <vector>
#include <zes_api.h>

/**
 * @brief The CPU visible (BAR1) part of the device's local memory: the VRAM the host can reach
 *        through the PCI memory BAR.
 */
struct CpuVisibleMemoryState
{
	uint64_t sizeBytes = 0; ///< CPU visible size, summed over the device local memory modules
	uint64_t usedBytes = 0; ///< CPU visible memory in use, summed over the device local memory modules
};

/**
 * @brief Reads the CPU visible memory through the experimental Intel sysman extension
 *        ZES_intel_experimental_memory_cpu_visible_state.
 *
 * Only extensions builds (-Dextensions=true) implement it. Other builds report
 * ZE_RESULT_ERROR_UNSUPPORTED_FEATURE.
 */
class LIBXPUM_API cpuVisibleMemory
{
private:
	zes_driver_handle_t zesDriver = nullptr;
	zes_device_handle_t zesDevice = nullptr;
	// Whether the kernel driver reports cpuVisibleUsed for this device (only Xe on Linux does).
	bool usageReported = false;

	// -1 = not yet queried, 0 = unsupported, 1 = supported.
	int extensionSupported = -1;
	bool modulesEnumerated = false;
	std::vector<zes_mem_handle_t> deviceModules;

	bool isExtensionSupported();
	ze_result_t enumDeviceModules();

public:
	cpuVisibleMemory() = default;
	ze_result_t init(zes_driver_handle_t driver, zes_device_handle_t device, bool reportsUsage);
	ze_result_t getState(CpuVisibleMemoryState &state);
};

#endif
