//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package exp

import (
	"context"
	"testing"

	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/intel/level-zero-go/sysman"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestWithContext(t *testing.T) {
	th.LoadConfig(t, driverConfigDefault)
	ctx := th.TraceContext("a")
	ras := getRas(t, 0, 0, 0)
	sysRas := ras.Ras

	bound := WithContext(ctx, ras)
	assert.NotSame(t, ras, bound)
	assert.Same(t, sysRas, ras.Ras)
	assert.Nil(t, sysRas.TraceContext())
	assert.Equal(t, context.Context(ctx), bound.TraceContext())
	assert.Equal(t, ras.handle, bound.handle)
	assert.Nil(t, WithContext(ctx, (*Ras)(nil)))

	dev := getDevice(t, 0, 0)
	boundDev := WithContext(ctx, dev)
	assert.Nil(t, dev.TraceContext())
	assert.Equal(t, context.Context(ctx), boundDev.TraceContext())
	assert.Equal(t, dev.handle, boundDev.handle)

	rec := th.NewRecordingTracer(t)
	_, err := bound.GetStateExp()
	require.NoError(t, err)
	rec.AssertFns(t, "a", "zesRasGetStateExp", "zesRasGetStateExp")

	// The enumerated VFs are not bound
	vfs, err := WithContext(th.TraceContext("b"), dev).EnumEnabledVFExp()
	require.NoError(t, err)
	require.NotEmpty(t, vfs)
	assert.Nil(t, vfs[0].tc)
	assert.Same(t, dev, vfs[0].Device(), "the device as enumerated, not the bound copy")
	_, err = vfs[0].GetCapabilitiesExp()
	require.NoError(t, err)
	rec.AssertFns(t, "b", "zesDeviceEnumEnabledVFExp", "zesDeviceEnumEnabledVFExp")

	// Wrapping a sysman.Device bound to a trace context: the Device() of the VFs has none
	vfs, err = NewDevice(sysman.WithContext(th.TraceContext("b"), dev.Device)).EnumEnabledVFExp()
	require.NoError(t, err)
	require.NotEmpty(t, vfs)
	assert.Same(t, dev.Device, vfs[0].Device().Device)
	assert.Nil(t, vfs[0].Device().TraceContext())
	rec.Reset()

	_, err = WithContext(th.TraceContext("c"), vfs[0]).GetCapabilitiesExp()
	require.NoError(t, err)
	rec.AssertFns(t, "c", "zesVFManagementGetVFCapabilitiesExp2")
}
