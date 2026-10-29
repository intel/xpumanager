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
	"github.com/stretchr/testify/assert"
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
}
