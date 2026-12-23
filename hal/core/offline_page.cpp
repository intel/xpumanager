/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "offline_page.h"
#include "debug.h"
#include "extension_utils.h"

namespace {
// Local copies of the ZES_intel_memory_page_offline ABI, from the Intel sysman extension
// header (zes_intel_gpu_sysman.h), which is not on the include path of public builds.
constexpr uint32_t PAGE_STATUS_OFFLINE = 1;						 // ZES_INTEL_MEM_PAGE_STATUS_EXP_OFFLINE
constexpr uint32_t STRUCTURE_TYPE_MEMORY_PAGE_INFO = 0x00040007; // ZES_INTEL_STRUCTURE_TYPE_MEMORY_PAGE_INFO_EXP

struct memPageInfo
{
	uint32_t stype;
	void *pNext;
	uint64_t pageAddress;
	uint32_t pageSize;
};
} // namespace

/**
 * @brief Initializes the pageOffline object with the given driver and device handles.
 *
 * @param[in] driver  The ZES driver handle.
 * @param[in] device  The ZES device handle.
 * @return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE when the driver does not provide the page offline extension.
 */
ze_result_t pageOffline::init(zes_driver_handle_t driver, zes_device_handle_t device)
{
	zesDriver = driver;
	zesDevice = device;
	return zes_ext::getExtensionFunction(driver, "zesIntelDeviceMemoryGetPageOfflineStateExp", &getPageOfflineState);
}

/**
 * @brief Retrieves the memory page offline state for the device.
 *
 * @param[out] pCount          Pointer to the number of offline pages.
 * @param[out] pPageOfflineInfo Optional pointer to a vector that will be populated with offline page info.
 * @return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE when the driver does not provide the page offline extension.
 */
ze_result_t pageOffline::getDeviceMemoryPageOfflineState(uint32_t *pCount,
														 std::vector<memPageOfflineInfo> *pPageOfflineInfo)
{
	if (getPageOfflineState == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	uint32_t count = 0;
	ze_result_t result = getPageOfflineState(zesDevice, PAGE_STATUS_OFFLINE, &count, nullptr);
	if (result != ZE_RESULT_SUCCESS || pPageOfflineInfo == nullptr) {
		*pCount = count;
		return result;
	}

	std::vector<memPageInfo> pages(count, {STRUCTURE_TYPE_MEMORY_PAGE_INFO, nullptr, 0, 0});
	result = getPageOfflineState(zesDevice, PAGE_STATUS_OFFLINE, &count, pages.data());
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	pPageOfflineInfo->clear();
	for (uint32_t i = 0; i < count; i++) {
		pPageOfflineInfo->push_back({pages[i].pageAddress, pages[i].pageSize});
	}
	*pCount = count;
	return ZE_RESULT_SUCCESS;
}
