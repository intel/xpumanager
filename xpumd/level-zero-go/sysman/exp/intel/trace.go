// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"context"

	"github.com/intel/level-zero-go/internal/trace"
	"github.com/intel/level-zero-go/sysman"
)

// WithContext returns the Sysman handle wrapper bound to the trace context ctx
// (see sysman.WithContext). It binds a copy of the wrapper, i.e. the wrapper and
// its embedded sysman wrapper are not changed.
func WithContext[W intelWrapper, PW interface {
	*W
	setContext(context.Context)
}](ctx context.Context, w *W) *W {
	return trace.Bind(ctx, w, PW.setContext)
}

func (z *Driver) setContext(ctx context.Context) {
	z.Driver = sysman.WithContext(ctx, z.Driver)
}
