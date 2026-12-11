// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"testing"

	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/intel/level-zero-go/sysman"
	"github.com/stretchr/testify/assert"
)

func TestNewDriver(t *testing.T) {
	assert.Nil(t, NewDriver(nil))

	th.LoadConfig(t, th.ConfigDefault)
	sysDriver := th.GetIndexed(t, "driver", 0, sysman.DriverGet)
	assert.Same(t, sysDriver, NewDriver(sysDriver).Driver)
}
