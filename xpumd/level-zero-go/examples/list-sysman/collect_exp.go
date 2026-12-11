//go:build exp

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package main

import (
	"github.com/intel/level-zero-go/sysman"
	"github.com/intel/level-zero-go/sysman/exp"
)

func (d *DeviceInfo) collectRasInfoExp(ras *sysman.Ras, info *RasInfo) {
	if states, err := exp.NewRas(ras).GetStateExp(); err != nil {
		d.recordError("RasErrorSet.GetStateExp", err)
	} else {
		info.StateExp = states
	}
}

func (d *DeviceInfo) collectVFInfoExp(device *sysman.Device) {
	vfs, err := exp.NewDevice(device).EnumEnabledVFExp()
	if err != nil {
		d.recordError("VirtualFunctions", err)
		return
	}

	result := make([]VFInfo, len(vfs))
	for i, vf := range vfs {
		if caps, err := vf.GetCapabilitiesExp(); err != nil {
			d.recordError("VirtualFunction.GetCapabilitiesExp2", err)
		} else {
			result[i].Capabilities = &caps
		}
		if memUtil, err := vf.GetMemoryUtilizationExp(); err != nil {
			d.recordError("VirtualFunction.GetMemoryUtilizationExp2", err)
		} else {
			result[i].MemoryUtilization = memUtil
		}
		if engineUtil, err := vf.GetEngineUtilizationExp(); err != nil {
			d.recordError("VirtualFunction.GetEngineUtilizationExp2", err)
		} else {
			result[i].EngineUtilization = engineUtil
		}
	}

	d.VirtualFunctions = result
}
