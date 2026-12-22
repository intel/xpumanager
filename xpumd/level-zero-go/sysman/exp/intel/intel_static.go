// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

//go:generate ../../../hack/generate-stringer.sh

import (
	"fmt"
	"sync"

	"github.com/intel/level-zero-go/core"
	"github.com/intel/level-zero-go/internal"
	"github.com/intel/level-zero-go/sysman"
)

// resolveLock guards the function pointer table of the shim which is global
var resolveLock sync.Mutex

// resolveFunctions makes the functions of one extension of the backend driver
// available to the shim. The extension must be advertised by the driver in a
// version that supports the given version. The functions of an extension are
// resolved only once on the first call.
func (z *Driver) resolveFunctions(state *extensionState, extension string, version uint32,
	resolve func() core.Result) core.Result {
	resolveLock.Lock()
	defer resolveLock.Unlock()

	if !state.resolved {
		state.ret = core.RESULT_ERROR_UNSUPPORTED_FEATURE
		if z.HasExtension(extension, version) {
			state.ret = resolve()
		}
		state.resolved = true
	}
	return state.ret
}

// resolveDriverRescanFunctions makes the device rescan extension function of the backend driver available to the shim.
func (z *Driver) resolveDriverRescanFunctions() core.Result {
	return z.resolveFunctions(&z.ext.driverRescan, DRIVER_RESCAN_DEVICES_EXP_NAME,
		uint32(DRIVER_RESCAN_DEVICES_EXP_VERSION_CURRENT), func() core.Result {
			return driverRescanResolveFunctions(z.TraceContext(), z.handle)
		})
}

// RescanDevices wraps the (experimental) zesIntelDriverRescanDevicesExp
// function declared in include/intel/zes_intel_gpu_sysman.h.
//
// It returns core.RESULT_ERROR_UNSUPPORTED_FEATURE if the driver does not
// advertise the device rescan extension in a supported version, or if its
// function cannot be resolved.
//
// NOTE: no other Sysman call may be in progress during the rescan.
func (z *Driver) RescanDevices() ([]*sysman.Device, error) {
	if ret := z.resolveDriverRescanFunctions(); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}

	before, err := z.DeviceGet()
	if err != nil {
		return nil, err
	}

	// The count returned by rescan may be lower than that of DeviceGet. Older
	// drivers keep detached devices in the list and return invalid count (the
	// count includes only attached devices but the actual list of returned
	// devices is longer than that, containing also the detached ones).
	// TODO: once driver is updated to a newer version, drop the DeviceGet
	// above and size the buffer from the count alone.
	var count uint32
	if ret := zesIntelDriverRescanDevicesExp(z.TraceContext(), z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	// NOTE: the driver rescans only when given an output buffer.
	handles := make([]deviceHandle, max(int(count), len(before), 1))
	count = uint32(len(handles))
	if ret := zesIntelDriverRescanDevicesExp(z.TraceContext(), z.handle, &count, handles); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles = internal.TrimToCount(handles, count)

	// Map against the devices after the rescan, to cover devices that it adds
	devices, err := z.DeviceGet()
	if err != nil {
		return nil, err
	}
	byHandle := make(map[deviceHandle]*sysman.Device, len(devices))
	for _, device := range devices {
		byHandle[deviceHandle(device.Handle())] = device
	}
	rescanned := make([]*sysman.Device, len(handles))
	for i, handle := range handles {
		device, ok := byHandle[handle]
		if !ok {
			return nil, fmt.Errorf("rescan returned device %d that DeviceGet does not: %w", i, core.RESULT_ERROR_UNKNOWN)
		}
		rescanned[i] = device
	}
	return rescanned, nil
}
