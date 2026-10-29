// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package core

import "github.com/intel/level-zero-go/internal/trace"

// CallTracer is notified of the Level Zero calls made by the bindings, see SetCallTracer.
// NOTE: The tracer must be safe for concurrent use.
type CallTracer = trace.CallTracer[Result]

// CallTracingEnabled tells whether the bindings were built with call tracing (the l0trace tag).
const CallTracingEnabled = trace.Enabled

var callHook trace.Hook[Result]

// SetCallTracer sets the process wide CallTracer. A nil t disables tracing.
// Does nothing without the l0trace tag.
func SetCallTracer(t CallTracer) {
	callHook.Set(t)
}

// TraceBegin starts tracing the call of the Level Zero function fn with the
// context tc. Not meant for general use.
func TraceBegin(tc trace.Ctx, fn string) trace.Span[Result] {
	return trace.Begin(&callHook, tc, fn)
}

// TraceEnd ends tracing a call started with TraceBegin. Not meant for general use.
func TraceEnd(s trace.Span[Result], ret Result) {
	trace.End(s, ret)
}
