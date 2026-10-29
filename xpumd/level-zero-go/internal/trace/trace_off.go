//go:build !l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package trace

import "context"

// Enabled tells whether call tracing is built in (the l0trace tag).
const Enabled = false

// Ctx is the trace context carried by the wrappers, empty without the l0trace tag.
type Ctx = struct{}

// FromContext returns the empty Ctx without the l0trace tag.
func FromContext(context.Context) Ctx { return Ctx{} }

// Hook holds the CallTracer of the calls returning R, empty without the l0trace tag.
type Hook[R any] struct{}

// Set does nothing without the l0trace tag.
func (*Hook[R]) Set(CallTracer[R]) {}

// Span is the state of one traced call, empty without the l0trace tag.
type Span[R any] struct{}

// Begin does nothing without the l0trace tag.
func Begin[R any](*Hook[R], Ctx, string) Span[R] { return Span[R]{} }

// End does nothing without the l0trace tag.
func End[R any](Span[R], R) {}
