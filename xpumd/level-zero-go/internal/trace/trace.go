// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package trace

import "context"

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
