# oneAPI Level-Zero Go Bindings

Go bindings for the **oneAPI Level-Zero** API.

See the
[Level-Zero Specification](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/)
for details.

> [!CAUTION]
> Experimental. This project is in early development.

## Features

- Idiomatic Go wrappers for the Level-Zero Sysman functions
- Zero-copy access to structs with cgo-generated types
- Strongly typed wrappers for enums and handles
- Stringers for enum and error types

## Requirements

- Go 1.27 or later
- oneAPI [Level-Zero Loader + headers](https://github.com/oneapi-src/level-zero) v1.34.0 or later
  (i.e. Level-Zero API v1.19 or later)
- Intel(R) [Graphics Compute Runtime](https://github.com/intel/compute-runtime)
  - Level-Zero backend needed for running the code using the bindings
- [IGSC](https://github.com/intel/igsc) - Intel Graphics System Controller library
  - Required by Sysman firmware functionality
    (NOTE: Sysman does not link this directly but loads it at runtime)
- libnl-genl - Generic Netlink library
  - Required by Sysman RAS and fabric functionality
    (NOTE: Sysman does not link this directly but loads it at runtime)

> [!NOTE]
> The oneAPI Level-Zero version is checked at build time. Incompatible versions
> will cause build errors like
> ```golang
> ../core/core_static.go:29:5: invalid array length _level_zero_header_minor_API_version_too_old (constant -2 of type int)
> ```

## Examples

The [examples/](./examples) directory is a separate Go module with small
programs built on top of the bindings. Build binaries with:

```bash
make -C examples build
```

A container image with all the example apps can be built with:

```bash
make -C examples docker-build
```

By default, the image is built with a released and packaged version of the
Level-Zero backend GPU driver. However, the container image also supports
building the backend driver from sources
([Intel Graphics Compute Runtime](https://github.com/intel/compute-runtime),
pinned to a known-good revision):

```bash
make -C examples docker-build BACKEND=src
```

This is needed for experimental extensions which are not yet in any released
version of the backend.

Run an example app with the GPU devices passed in, and with the tracefs of the host
mounted for the info log functionality:

```bash
docker run --rm --device /dev/dri --cap-drop ALL --cap-add PERFMON \
           -v /sys/kernel/tracing:/sys/kernel/tracing \
           --security-opt apparmor=unconfined --security-opt label=disable \
           registry.local/level-zero-go/examples:latest list-sysman-exp -infolog-dump
```

> [!NOTE]
> The info log functionality does not require any additional capabilities, but the
> container has to run as root (the default) as the tracefs of the host is only
> accessible to root. AppArmor and SELinux confinement are disabled as the
> default container profile and label deny the tracefs writes. `PERFMON` is
> needed for the engine information.

## Development

Re-generate the bindings with

```bash
make generate
```

or

```bash
make generate-dockerized
```

### Under the hood

1. [c-for-go](https://github.com/xlab/c-for-go) tool is used to generate the
   low-level _cgo_ bindings and types from the Level-Zero C headers.
2. Use [cgo](https://pkg.go.dev/cmd/cgo) to bootstrap Go type definitions from
   the C types.
3. Run [./hack/types-mangle](./hack/types-mangle) to adjust the generated
   types. E.g. fix struct field types lost in the cgo bindings generation.
4. Instrument the generated functions for [call tracing](#call-tracing) with the
   [./hack/generate.sh](./hack/generate.sh) script.
5. Use [stringer](https://pkg.go.dev/golang.org/x/tools/cmd/stringer) to
   generate stringers for enums.

### Source backend

The `BACKEND=src` build in `examples/Dockerfile` is pinned to a compute-runtime
commit, and its dependencies to the versions that the compute-runtime manifest
pins. Bump it with

```bash
./hack/pin-backend-src.sh <path-to-compute-runtime>
```

### Intel extension headers

The Intel-specific experimental extensions (the `sysman/exp/intel` package) are
declared in a header that is not part of the oneAPI Level-Zero release packages.
Copies of the required headers are vendored in `include/intel/`. Update them against a
[Graphics Compute Runtime](https://github.com/intel/compute-runtime) tree with

```bash
./hack/vendor-intel-header.sh <path-to-compute-runtime>
```

The script also runs `hack/pin-backend-src.sh` (see [Source backend](#source-backend))
to pin the `BACKEND=src` build to the same commit.

## Call tracing

For development, the bindings can trace the Level-Zero C calls. Tracing is
only built in with the `l0trace` tag (e.g. `go build -tags l0trace`).

1. Install a tracer with `core.SetCallTracer`. Its `Begin` is called with the
   context of the object (see 2.) and the C function name before each traced
   call, and the function it returns (may be nil) with the result after the
   call. It must be safe for concurrent use.
2. Bind a driver, device or component (e.g. `*sysman.Device`, `*sysman.Power`)
   to a context with `WithContext` (in `sysman`, `sysman/exp` and
   `sysman/exp/intel`). Only the calls made through bound objects are traced.

```go
type logTracer struct{}

func (logTracer) Begin(ctx context.Context, fn string) func(core.Result) {
	start := time.Now()
	return func(ret core.Result) { log.Printf("%s: %v (%v)", fn, ret, time.Since(start)) }
}

core.SetCallTracer(logTracer{})
props, err := sysman.WithContext(ctx, dev).GetProperties()
```

- The objects enumerated through a bound object have no context, i.e. bind
  them on each use, e.g. `sysman.WithContext(ctx, pwr).GetEnergyCounter()`.
  The `Device()` of a component is the device it was enumerated from, without
  a context.
- `Init` and `DriverGet` are not traced.

Run the tests with tracing with:
`PKG_CONFIG_PATH=$PWD/level-zero-stub go test -tags test,l0trace ./...`

The [examples](./examples) can demonstrate the tracing support. Build with
`make TRACE=1` and run with `-trace` to log the Sysman call traces to `stderr`.

## FAQ

**Is Windows supported?**

Not yet.

**What Level-Zero features are supported?**

Go bindings currently cover the Sysman API part of Level-Zero, except
for the deprecated functions (which will not be supported). Experimental
functionality lives in the `sysman/exp` package, and the Intel-specific
experimental extensions in the `sysman/exp/intel` package.
