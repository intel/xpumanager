// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package sysman

import (
	"context"

	"github.com/intel/level-zero-go/internal/trace"
)

// WithContext returns a copy of the Sysman handle wrapper bound to the trace
// context ctx. The L0 API calls made through it are traced as children of ctx
// (see core.SetCallTracer). The wrappers enumerated through it, and the
// Device() of a component, have no trace context. Has no effect if tracing is
// disabled (no l0trace build tag).
func WithContext[W sysmanWrapper, PW interface {
	*W
	setContext(context.Context)
}](ctx context.Context, w *W) *W {
	return trace.Bind(ctx, w, PW.setContext)
}

func (w *handleWrapper[H]) setContext(ctx context.Context) {
	w.tc = trace.FromContext(ctx)
}

// untraced is the zero trace context, for the calls that have no wrapper to carry one.
var untraced trace.Ctx
