//go:build !l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package sysman

import (
	"context"
	"testing"
	"unsafe"

	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/stretchr/testify/assert"
)

func TestWithContext(t *testing.T) {
	th.LoadConfig(t, driverConfigDefault)
	dev := getDevice(t, 0, 0)
	assert.Same(t, dev, WithContext(context.Background(), dev))
}

func TestWrapperSizes(t *testing.T) {
	const ptr = unsafe.Sizeof(uintptr(0))
	// handle + extensions map
	assert.Equal(t, 2*ptr, unsafe.Sizeof(Driver{}))
	// handle + extensions map + self
	assert.Equal(t, 3*ptr, unsafe.Sizeof(Device{}))
	// handle + device pointer
	assert.Equal(t, 2*ptr, unsafe.Sizeof(Power{}))
	assert.Equal(t, ptr, unsafe.Sizeof(handleWrapper[pwrHandle]{}))
}
