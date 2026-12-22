// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"github.com/intel/level-zero-go/core"
	"github.com/intel/level-zero-go/sysman"
)

// intelWrapper is the set of the wrapper types, see WithContext. It keeps out types that embed a wrapper.
type intelWrapper interface {
	Driver
}

// Driver provides access to the Intel experimental (Exp) Sysman API
// functionality. The stable driver API is available through the embedded sysman.Driver.
type Driver struct {
	*sysman.Driver
	// handle is the Level Zero handle of the embedded sysman.Driver
	handle driverHandle

	// ext is shared by the copies made by WithContext, so that the functions are resolved only once
	ext *extensionStates
}

// extensionStates tracks the extensions separately, as the driver may implement only a subset.
type extensionStates struct {
	driverRescan extensionState
}

// extensionState caches the result of resolving the functions of one extension.
type extensionState struct {
	resolved bool
	ret      core.Result
}

// NewDriver returns a Driver wrapping a sysman.Driver instance, giving access
// to the Intel experimental (Exp) Sysman API functionality.
func NewDriver(sysDriver *sysman.Driver) *Driver {
	if sysDriver == nil {
		return nil
	}
	return &Driver{Driver: sysDriver, handle: driverHandle(sysDriver.Handle()), ext: &extensionStates{}}
}
