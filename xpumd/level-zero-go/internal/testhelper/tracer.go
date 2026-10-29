//go:build l0trace

// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package testhelper

import (
	"context"
	"sync"
	"testing"

	"github.com/intel/level-zero-go/core"
	"github.com/stretchr/testify/assert"
)

// TraceKey is the context key of the value that identifies a test context.
type TraceKey struct{}

// TraceContext returns a context carrying the given TraceKey value.
func TraceContext(value string) context.Context {
	return context.WithValue(context.Background(), TraceKey{}, value)
}

// TracedCall is one call recorded by RecordingTracer.
type TracedCall struct {
	// Ctx is the TraceKey value of the context of the call
	Ctx    any
	Fn     string
	Result core.Result
	Ended  bool
}

// RecordingTracer is a core.CallTracer recording all calls.
type RecordingTracer struct {
	mu    sync.Mutex
	calls []*TracedCall
}

// NewRecordingTracer installs a RecordingTracer for the duration of the test.
func NewRecordingTracer(t *testing.T) *RecordingTracer {
	t.Helper()
	r := &RecordingTracer{}
	core.SetCallTracer(r)
	t.Cleanup(func() { core.SetCallTracer(nil) })
	return r
}

// Begin implements core.CallTracer.
func (r *RecordingTracer) Begin(ctx context.Context, fn string) func(core.Result) {
	call := &TracedCall{Ctx: ctx.Value(TraceKey{}), Fn: fn}
	r.mu.Lock()
	r.calls = append(r.calls, call)
	r.mu.Unlock()
	return func(ret core.Result) {
		r.mu.Lock()
		defer r.mu.Unlock()
		call.Result = ret
		call.Ended = true
	}
}

// AssertCalls asserts the calls recorded since the last check, then clears them.
func (r *RecordingTracer) AssertCalls(t *testing.T, want ...TracedCall) bool {
	t.Helper()
	got := r.take()
	if len(want) == 0 {
		return assert.Empty(t, got)
	}
	return assert.Equal(t, want, got)
}

// AssertFns asserts the names of the calls made with the TraceKey value ctx
// since the last check, then clears all the recorded calls.
func (r *RecordingTracer) AssertFns(t *testing.T, ctx any, want ...string) bool {
	t.Helper()
	var got []string
	for _, c := range r.take() {
		if c.Ctx == ctx {
			got = append(got, c.Fn)
		}
	}
	if len(want) == 0 {
		return assert.Empty(t, got)
	}
	return assert.Equal(t, want, got)
}

// Reset clears the recorded calls.
func (r *RecordingTracer) Reset() {
	r.take()
}

// take returns the recorded calls and clears them.
func (r *RecordingTracer) take() []TracedCall {
	r.mu.Lock()
	defer r.mu.Unlock()
	calls := make([]TracedCall, len(r.calls))
	for i, c := range r.calls {
		calls[i] = *c
	}
	r.calls = nil
	return calls
}
