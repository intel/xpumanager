//go:build !exp

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

// No-op stubs for builds without the "exp" build tag, which omit the
// experimental (Exp) Sysman APIs. See collect_exp.go for the real
// implementations.

package main

import (
	"context"

	"github.com/intel/level-zero-go/sysman"
)

func (d *DeviceInfo) collectRasInfoExp(ras *sysman.Ras, info *RasInfo) {}

func (d *DeviceInfo) collectVFInfoExp(ctx context.Context, device *sysman.Device) {}
