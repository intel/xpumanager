// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

#include <stddef.h>
#include <stdlib.h>
#include <stdbool.h>

#include "loader/ze_loader.h"

#include "shim.h"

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
