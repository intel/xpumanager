// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

// Dispatchers for the Intel-specific experimental Sysman extension functions.
// These are exported by the backend driver but not by the loader, so we need
// to resolve them at runtime.
//
// The "ze_go_" prefix here avoids clashing with the names from the backend driver.

#ifndef ZE_GO_INTEL_SHIM_H
#define ZE_GO_INTEL_SHIM_H

#include "intel/zes_intel_gpu_sysman.h"

// ze_go_driverRescanResolveFunctions resolves the device rescan function. Must be called before
// ze_go_zesIntelDriverRescanDevicesExp. Returns ZE_RESULT_ERROR_UNSUPPORTED_FEATURE if the driver does not provide it.
ze_result_t ze_go_driverRescanResolveFunctions(zes_driver_handle_t hDriver);

// ze_go_zesIntelDriverRescanDevicesExp hands out the device handles of zesDeviceGet, not the driver's own.
ze_result_t ze_go_zesIntelDriverRescanDevicesExp(zes_driver_handle_t hDriver, uint32_t *pCount,
												 zes_device_handle_t *phDevices);

#endif // ZE_GO_INTEL_SHIM_H
