//go:build !l0trace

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
	ras := getRas(t, 0, 0, 0)
	assert.Same(t, ras, WithContext(context.Background(), ras))
}
