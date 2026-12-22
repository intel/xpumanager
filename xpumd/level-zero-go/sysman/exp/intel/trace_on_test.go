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
}
