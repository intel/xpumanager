//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package sysman

import (
	"context"
	"testing"

	"github.com/intel/level-zero-go/core"
	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestTraceCalls(t *testing.T) {
	t.Run("Success", func(t *testing.T) {
		th.LoadConfig(t, driverConfigDefault)
		pwr := getPower(t, 0, 0, 0)
		rec := th.NewRecordingTracer(t)

		_, err := WithContext(th.TraceContext("a"), pwr).GetEnergyCounter()
		require.NoError(t, err)
		rec.AssertCalls(t,
			th.TracedCall{Ctx: "a", Fn: "zesPowerGetEnergyCounter", Result: core.RESULT_SUCCESS, Ended: true},
		)
	})
	t.Run("Error", func(t *testing.T) {
		th.LoadConfig(t, driverConfigComponentErrs)
		pwr := getPower(t, 0, 0, 0)
		rec := th.NewRecordingTracer(t)

		_, err := WithContext(th.TraceContext("b"), pwr).GetEnergyCounter()
		require.ErrorIs(t, err, core.RESULT_ERROR_NOT_AVAILABLE)
		rec.AssertCalls(t,
			th.TracedCall{Ctx: "b", Fn: "zesPowerGetEnergyCounter", Result: core.RESULT_ERROR_NOT_AVAILABLE, Ended: true},
		)
	})
	t.Run("NoTracer", func(t *testing.T) {
		th.LoadConfig(t, driverConfigDefault)
		rec := th.NewRecordingTracer(t)
		core.SetCallTracer(nil)
		_, err := WithContext(th.TraceContext("c"), getPower(t, 0, 0, 0)).GetEnergyCounter()
		require.NoError(t, err)
		rec.AssertCalls(t)
	})
}

func TestTraceUnbound(t *testing.T) {
	th.LoadConfig(t, driverConfigDefault)
	rec := th.NewRecordingTracer(t)

	// Init, DriverGet and unbound wrappers have a nil tc, which does not reach the tracer
	require.NoError(t, Init(0))
	dev := getDevice(t, 0, 0)
	_, err := dev.EnumPowerDomains()
	require.NoError(t, err)
	rec.AssertCalls(t)
}

func TestWithContext(t *testing.T) {
	th.LoadConfig(t, driverConfigDefault)
	ctx := th.TraceContext("a")

	t.Run("NoMutation", func(t *testing.T) {
		dev := getDevice(t, 0, 0)
		bound := WithContext(ctx, dev)
		assert.NotSame(t, dev, bound)
		assert.Nil(t, dev.TraceContext())
		assert.Equal(t, context.Context(ctx), bound.TraceContext())
		assert.Equal(t, dev.Handle(), bound.Handle())
		assert.True(t, bound.HasExtension("ZES_extension_ras_state", extVersion1_0))
	})
	t.Run("Nil", func(t *testing.T) {
		assert.Nil(t, WithContext(ctx, (*Power)(nil)))
	})
	t.Run("Rebind", func(t *testing.T) {
		bound := WithContext(ctx, getPower(t, 0, 0, 0))
		rebound := WithContext(th.TraceContext("b"), bound)
		assert.Equal(t, context.Context(ctx), bound.TraceContext())
		assert.Equal(t, "b", rebound.TraceContext().Value(th.TraceKey{}))
	})
	t.Run("DeviceNotBound", func(t *testing.T) {
		assert.Nil(t, WithContext(ctx, getPower(t, 0, 0, 0)).Device().TraceContext())
	})
}

// The wrappers enumerated through a bound one are not bound.
func TestEnumeratedUnbound(t *testing.T) {
	th.LoadConfig(t, driverConfigDefault)
	rec := th.NewRecordingTracer(t)
	ctx := th.TraceContext("a")

	t.Run("DeviceGet", func(t *testing.T) {
		devs, err := WithContext(ctx, getDriver(t, 0)).DeviceGet()
		require.NoError(t, err)
		rec.AssertFns(t, "a", "zesDeviceGet", "zesDeviceGet")
		require.NotEmpty(t, devs)
		assert.Nil(t, devs[0].TraceContext())
		_, err = devs[0].GetProperties()
		require.NoError(t, err)
		rec.AssertFns(t, "a")
	})
	t.Run("Enum", func(t *testing.T) {
		dev := getDevice(t, 0, 0)
		rec.Reset()
		pwrs, err := WithContext(ctx, dev).EnumPowerDomains()
		require.NoError(t, err)
		rec.AssertFns(t, "a", "zesDeviceEnumPowerDomains", "zesDeviceEnumPowerDomains")
		require.NotEmpty(t, pwrs)
		assert.Nil(t, pwrs[0].TraceContext())
		assert.Same(t, dev, pwrs[0].Device(), "the device as enumerated, not the bound copy")

		_, err = pwrs[0].GetEnergyCounter()
		require.NoError(t, err)
		rec.AssertFns(t, "a")
	})
}
