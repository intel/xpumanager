// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

//go:generate ../../../hack/generate-stringer.sh

import (
	"sync"

	"github.com/intel/level-zero-go/core"
)

// resolveLock guards the function pointer table of the shim which is global
var resolveLock sync.Mutex

// resolveFunctions makes the functions of one extension of the backend driver
// available to the shim. The extension must be advertised by the driver in a
// version that supports the given version. The functions of an extension are
// resolved only once on the first call.
func (z *Driver) resolveFunctions(state *extensionState, extension string, version uint32,
	resolve func(driverHandle) core.Result) core.Result {
	resolveLock.Lock()
	defer resolveLock.Unlock()

	if !state.resolved {
		state.ret = core.RESULT_ERROR_UNSUPPORTED_FEATURE
		if z.HasExtension(extension, version) {
			state.ret = resolve(z.handle)
		}
		state.resolved = true
	}
	return state.ret
}
