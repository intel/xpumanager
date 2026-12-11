//go:build exp

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package main

import "github.com/intel/level-zero-go/sysman/exp"

// RasInfo describes an enumerated Sysman RAS error set, including the
// experimental (Exp) per-category RAS error counters.
type RasInfo struct {
	BaseRasInfo `yaml:",inline"`
	StateExp    []exp.RasStateExp `yaml:"StateExp"`
}

// VFInfo describes an enumerated virtual function (VF).
type VFInfo struct {
	Capabilities      *exp.VfExp2Capabilities `yaml:"Capabilities"`
	MemoryUtilization []exp.VfUtilMemExp2     `yaml:"MemoryUtilization"`
	EngineUtilization []exp.VfUtilEngineExp2  `yaml:"EngineUtilization"`
}
