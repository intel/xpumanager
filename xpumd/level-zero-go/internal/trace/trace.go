// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package trace

import "context"

// Bind returns a copy of the handle wrapper bound to ctx by setContext, for
// implementing the WithContext functions. The original wrapper is not changed.
// Has no effect if tracing is disabled (no l0trace build tag) or the wrapper is nil.
func Bind[W any, PW ~*W](ctx context.Context, wrapper *W, setContext func(PW, context.Context)) *W {
	if !Enabled || wrapper == nil {
		return wrapper
	}
	c := *wrapper
	setContext(&c, ctx)
	return &c
}

// CallTracer is notified of the traced calls.
type CallTracer[R any] interface {
	// Begin starts tracing a call of fn, e.g. starts a span, as a child of ctx
	// (the trace context of the wrapper, see WithContext). It is called right
	// before the call.
	// The returned function ends tracing the call, e.g. ends the span. It is
	// called with the result (returned by the traced fn) right after the call.
	// Returning nil skips it.
	Begin(ctx context.Context, fn string) func(R)
}
