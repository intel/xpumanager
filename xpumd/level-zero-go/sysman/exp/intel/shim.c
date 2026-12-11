// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

#include <stddef.h>
#include <stdlib.h>
#include <stdbool.h>

#include "loader/ze_loader.h"

#include "shim.h"

typedef ze_result_t(ZE_APICALL *pfnDriverRescanDevicesExp_t)(zes_driver_handle_t, uint32_t *, zes_device_handle_t *);

static pfnDriverRescanDevicesExp_t pfnDriverRescanDevicesExp;

typedef struct
{
	const char *name;
	void **ppfn;
} shim_function_t;

static ze_result_t resolveFunctions(zes_driver_handle_t hDriver, const shim_function_t *functions, size_t count)
{
	// NOTE: the function ptrs we set are global to the process, i.e. resolving
	// for another driver overwrites it. Fine as long as all drivers are backed
	// by the same implementation (which is the case with the Intel driver).
	for (size_t i = 0; i < count; i++) {
		void *pfn = NULL;
		ze_result_t ret = zesDriverGetExtensionFunctionAddress(hDriver, functions[i].name, &pfn);

		if (ret != ZE_RESULT_SUCCESS)
			return ret;
		if (pfn == NULL)
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;

		*functions[i].ppfn = pfn;
	}

	return ZE_RESULT_SUCCESS;
}

// The resolved functions belong to the backend driver, bypassing the loader, so
// they must be called with the driver's own handles. The loader hands out
// wrapped handles when it intercepts them (e.g. when more than one driver is
// present or when the tracing layer is enabled).
static ze_result_t translateDriverHandle(zes_driver_handle_t hDriver, zes_driver_handle_t *phDriverNative)
{
	return zelLoaderTranslateHandle(ZEL_HANDLE_DRIVER, hDriver, (void **)phDriverNative);
}

ze_result_t ze_go_driverRescanResolveFunctions(zes_driver_handle_t hDriver)
{
	const shim_function_t functions[] = {
		{"zesIntelDriverRescanDevicesExp", (void **)&pfnDriverRescanDevicesExp},
	};

	return resolveFunctions(hDriver, functions, sizeof(functions) / sizeof(functions[0]));
}

// Replace the driver's own device handles with the ones that zesDeviceGet hands out for them.
static ze_result_t translateDeviceHandlesBack(zes_driver_handle_t hDriver, uint32_t count,
											  zes_device_handle_t *phDevices)
{
	uint32_t total = 0;
	ze_result_t ret = zesDeviceGet(hDriver, &total, NULL);
	if (ret != ZE_RESULT_SUCCESS)
		return ret;
	if (total == 0)
		return count == 0 ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;

	zes_device_handle_t *phLoader = calloc(total, sizeof(*phLoader));
	zes_device_handle_t *phNative = calloc(total, sizeof(*phNative));
	if (phLoader == NULL || phNative == NULL) {
		ret = ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY;
		goto out;
	}

	ret = zesDeviceGet(hDriver, &total, phLoader);
	if (ret != ZE_RESULT_SUCCESS)
		goto out;
	for (uint32_t i = 0; i < total; i++) {
		ret = zelLoaderTranslateHandle(ZEL_HANDLE_DEVICE, phLoader[i], (void **)&phNative[i]);
		if (ret != ZE_RESULT_SUCCESS)
			goto out;
	}

	for (uint32_t i = 0; i < count; i++) {
		uint32_t j = 0;
		while (j < total && phNative[j] != phDevices[i])
			j++;
		// A device that the loader does not know of
		if (j == total) {
			ret = ZE_RESULT_ERROR_UNKNOWN;
			goto out;
		}
		phDevices[i] = phLoader[j];
	}

out:
	free(phLoader);
	free(phNative);
	return ret;
}

ze_result_t ze_go_zesIntelDriverRescanDevicesExp(zes_driver_handle_t hDriver, uint32_t *pCount,
												 zes_device_handle_t *phDevices)
{
	if (pfnDriverRescanDevicesExp == NULL)
		return ZE_RESULT_ERROR_UNINITIALIZED;

	zes_driver_handle_t hDriverNative = NULL;
	ze_result_t ret = translateDriverHandle(hDriver, &hDriverNative);
	if (ret != ZE_RESULT_SUCCESS)
		return ret;

	// With a zero count only the count comes out, i.e. there is nothing to translate
	uint32_t count = pCount != NULL ? *pCount : 0;
	ret = pfnDriverRescanDevicesExp(hDriverNative, pCount, phDevices);
	if (ret != ZE_RESULT_SUCCESS || phDevices == NULL || count == 0)
		return ret;

	return translateDeviceHandlesBack(hDriver, *pCount < count ? *pCount : count, phDevices);
}
