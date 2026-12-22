//go:build !l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"context"
	"testing"

	"github.com/stretchr/testify/assert"
)

func TestWithContext(t *testing.T) {
	drv := getDriver(t, driverConfigDefault)
	assert.Same(t, drv, WithContext(context.Background(), drv))
}
