//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"context"
	"testing"

	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestWithContext(t *testing.T) {
	ctx := th.TraceContext("a")

	t.Run("Driver", func(t *testing.T) {
		drv := getDriver(t, driverConfigDefault)
		sysDrv := drv.Driver
		bound := WithContext(ctx, drv)
		assert.NotSame(t, drv, bound)
		assert.Same(t, sysDrv, drv.Driver)
		assert.Nil(t, sysDrv.TraceContext())
		assert.Equal(t, context.Context(ctx), bound.TraceContext())
		assert.Nil(t, WithContext(ctx, (*Driver)(nil)))
	})
	t.Run("SharedResolve", func(t *testing.T) {
		drv := getDriver(t, driverConfigDefault)
		rec := th.NewRecordingTracer(t)
		_, err := WithContext(ctx, drv).RescanDevices()
		require.NoError(t, err)
		rescan := []string{
			"zesDeviceGet", "zesDeviceGet",
			"zesIntelDriverRescanDevicesExp", "zesIntelDriverRescanDevicesExp",
			"zesDeviceGet", "zesDeviceGet",
		}
		rec.AssertFns(t, "a", append([]string{"driverRescanResolveFunctions"}, rescan...)...)
		// resolved through the first bound copy, i.e. not again through another one
		_, err = WithContext(th.TraceContext("b"), drv).RescanDevices()
		require.NoError(t, err)
		rec.AssertFns(t, "b", rescan...)
	})
	t.Run("RescannedDevicesUnbound", func(t *testing.T) {
		devices, err := WithContext(ctx, getDriver(t, driverConfigDefault)).RescanDevices()
		require.NoError(t, err)
		require.NotEmpty(t, devices)
		assert.Nil(t, devices[0].TraceContext())
	})
}
