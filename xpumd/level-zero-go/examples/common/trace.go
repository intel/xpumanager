// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package common

import (
	"context"
	"flag"
	"fmt"
	"log"
	"time"

	"github.com/intel/level-zero-go/core"
)

var traceCalls bool

func init() {
	// The flag is only meaningful when tracing support is enabled (the l0trace build tag)
	if core.CallTracingEnabled {
		flag.BoolVar(&traceCalls, "trace", false, "log the traced Level Zero calls to stderr")
	}
}

// SetupTracing installs the call tracer if enabled with via "-trace" flag.
func SetupTracing() {
	if traceCalls {
		core.SetCallTracer(logTracer{})
	}
}

type scopeKey struct{}

// TraceScope returns ctx with a scope appended to the scope path shown in the traces.
func TraceScope(ctx context.Context, format string, args ...any) context.Context {
	if !traceCalls {
		return ctx
	}
	scope := fmt.Sprintf(format, args...)
	if parent, ok := ctx.Value(scopeKey{}).(string); ok {
		scope = parent + "/" + scope
	}
	return context.WithValue(ctx, scopeKey{}, scope)
}

// logTracer logs each traced call with its scope, result and duration.
type logTracer struct{}

func (logTracer) Begin(ctx context.Context, fn string) func(core.Result) {
	scope, _ := ctx.Value(scopeKey{}).(string)
	start := time.Now()
	return func(ret core.Result) {
		log.Printf("trace: [%s] %s: %v (%v)", scope, fn, ret, time.Since(start))
	}
}
