/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _PAGE_OFFLINE_H
#define _PAGE_OFFLINE_H

#include "sysman.h"
#include <vector>
#include <zes_api.h>

typedef struct memPageOfflineInfo
{
	uint64_t pageAddress; // address of the page
	uint32_t pageSize;	  // size of the page in bytes
} memPageOfflineInfo;

/**
 * @brief Whether a page offline query failed because the capability is absent rather than broken.
 *
 * A driver that gates the feature answers UNSUPPORTED_FEATURE, and one whose kernel exposes no
 * bad-page list answers NOT_AVAILABLE. UNSUPPORTED_VERSION means the driver offers a version of
 * the extension this build cannot call. All say the same thing to the user, so every caller
 * reports them once as "not supported" instead of as a per-device fault.
 *
 * @param[in] result Status returned by pageOffline::getDeviceMemoryPageOfflineState().
 * @retval true  The device, its kernel, its driver or this build cannot report offline pages.
 * @retval false The query succeeded or failed for another reason.
 */
[[nodiscard]] constexpr bool pageOfflineUnavailable(ze_result_t result) noexcept
{
	return result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE || result == ZE_RESULT_ERROR_NOT_AVAILABLE ||
		   result == ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
}

class LIBXPUM_API pageOffline
{
private:
	zes_driver_handle_t zesDriver;
	zes_device_handle_t zesDevice;
	// zesIntelDeviceMemoryGetPageOfflineStateExp, from the Intel sysman extension
	ze_result_t (*getPageOfflineState)(zes_device_handle_t, uint32_t, uint32_t *, void *);

public:
	pageOffline() : zesDriver(nullptr), zesDevice(nullptr), getPageOfflineState(nullptr) {}
	ze_result_t init(zes_driver_handle_t driver, zes_device_handle_t device);
	ze_result_t getDeviceMemoryPageOfflineState(uint32_t *pCount, std::vector<memPageOfflineInfo> *pPageOfflineInfo);
};

#endif
