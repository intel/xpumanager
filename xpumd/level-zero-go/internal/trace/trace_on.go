//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package trace

import (
	"context"
	"sync/atomic"
)

// Enabled tells whether call tracing is built in (the l0trace tag).
const Enabled = true

// Ctx is the trace context carried by the wrappers.
type Ctx = context.Context

// FromContext returns ctx as a Ctx.
func FromContext(ctx context.Context) Ctx { return ctx }

// Hook holds the CallTracer of the calls returning R.
type Hook[R any] struct {
	t atomic.Pointer[CallTracer[R]]
}

// Set sets the CallTracer. A nil t disables tracing.
func (h *Hook[R]) Set(t CallTracer[R]) {
	if t == nil {
		h.t.Store(nil)
		return
	}
	h.t.Store(&t)
}

// Span is the state of one traced call, nil if not traced.
type Span[R any] func(R)

// Begin starts tracing the call of fn.
func Begin[R any](h *Hook[R], tc Ctx, fn string) Span[R] {
	if tc == nil {
		return nil
	}
	t := h.t.Load()
	if t == nil {
		return nil
	}
	return (*t).Begin(tc, fn)
}

// End ends tracing a call started with Begin.
func End[R any](s Span[R], ret R) {
	if s != nil {
		s(ret)
	}
}
