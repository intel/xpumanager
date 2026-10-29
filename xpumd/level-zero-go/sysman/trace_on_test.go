//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package sysman

import (
	"context"
	"testing"

	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/stretchr/testify/assert"
)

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
