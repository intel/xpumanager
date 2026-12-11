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

#endif // ZE_GO_INTEL_SHIM_H
