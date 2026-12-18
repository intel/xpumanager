# XPUM daemon user visible changes

Contents:

* [XPUM 2.x.x](#xpum-2xx)
* [XPUM 2.4.1](#xpum-241)
* [XPUM 2.4.0](#xpum-240)
* [XPUM 2.3.0](#xpum-230)
* [XPUM 2.2.0](#xpum-220)
* [XPUM 2.1.0](#xpum-210)
* [XPUM 2.0.1](#xpum-201)
* [XPUM 2.0.0](#xpum-200)
  * [XPUM v2.0 vs XPUM v1.x](#xpum-v20-vs-xpum-v1x)
    * [XPUM 2.x rewrite](#xpum-2x-rewrite)
      * [Missing metrics](#missing-metrics)
    * [XPUM 1.x](#xpum-1x)

Changes are listed in the following order:

* Breaking changes
  * Changes required from users
* OTel metrics updates
* OTel logs updates
* Fixes / workarounds
* configuration updates
* Other code changes
* Required privileges
* Level-Zero (Sysman) Go bindings updates
* Other Go dependency updates
* Image content updates
* Helm chart updates
* Dashboard updates


## XPUM 2.x.x

* OTel metric updates:
  * SR-IOV virtual function engine utilization and memory metrics, and `hw.gpu.vf.info` metric,
    with new `vf` subsystem. VF metrics have the PF `hw.id`, the VF `pci.bdf` and a new
    `com.intel.vf_id` attribute (empty for the PF metrics), see [semantics](../receiver/intelxpu/semantics.md#sr-iov-virtual-functions)
  * `DEVICE_DETACH` event triggers a device rescan, like `DEVICE_ATTACH`
  * No metrics are reported after a failed device rescan (until a rescan succeeds)
* Configuration updates:
  * `intel_xpu_info` exporter:
    * `metric` and `state_attribute` options for `hw_status_mappings`, to derive
      health status from other status metrics than `hw.status`
* Other changes:
  * Upstream `otlp` receiver included in XPUMD, for forwarding telemetry from other local
    OTLP sources (not enabled by the default configuration)
* Sysman Go bindings:
  * Intel experimental driver device rescan extension support (`intel.Driver.RescanDevices()`)
* Helm chart:
  * `otlpReceiver.enabled` option, for accepting metrics on a local gRPC Unix socket
  * Values schema bundles the Kubernetes type definitions it uses, so the chart works with
    Helm v3.22.2+ / v4.3.3+ that reject remote schema `$ref`s
    ([#205](https://github.com/intel/xpumanager/issues/205))


## XPUM 2.4.1

* OTel metric updates:
  * Disabling metrics skips also the GPU driver queries needed only by them
* OTel log updates:
  * GPU event log records include `hw.serial_number` attribute (when available)
* Fixes:
  * Skip derived metrics for decreasing (e.g. wrapped / reset) counter values
  * Log other events even if some event type listen fails due to insufficient permissions
* Default configuration:
  * Memory temperature `critical` threshold rules removed for `intel_xpu_status` processor
    (sync with `xpu-smi` dropping the memory shutdown threshold)
* XPUMD privileges:
  * GPU info log collection requires running without AppArmor /
    SELinux confinement, as those deny tracefs changes. The Helm chart
    does that (AppArmor `Unconfined`, SELinux `spc_t`) with `infoLogs.enabled`
  * PCI metrics require `SYS_ADMIN` capability with >= 7.0 kernels used in
    latest LTS kernels, so Helm chart enables it by default
* Dashboard:
  * Node GPU selector and fan metrics panel added
* XPUMD image:
  * L0 driver stack update to 26.44.40734.8


## XPUM 2.4.0

* Breaking changes (for the XPUMD config):
  * `intel_crashlog` receiver `glob` option replaced by `globs` list, to support multiple filename patterns
    * **Action required:** if custom config is used, the `glob: "<pattern>"` needs to be updated to `globs: ["<pattern>"]`
  * `intel_xpu_status` processor support for defaults which have lower thresholds than more specific thresholds,
    by stopping conditions processing at first value with a matching parent filter
    * **Action required:** specify states' default threshold values as the last condition
* Breaking changes (for the `intel_xpu_info` exporter gRPC API):
  * Proto package renamed from `deviceinfo` to `deviceinfo.v1alpha2`
  * `SeverityLevel` enum values of `SEVERITY_LEVEL_OK` and `SEVERITY_LEVEL_UNKNOWN` swapped (`OK=0`, `UNKNOWN=1`), so that the numeric value increases with severity
  * **Action required:** gRPC clients need to be regenerated from the updated `deviceinfo.proto`
* OTel metric updates:
  * Fan metrics support
  * Log output includes all relevant metric (differentiation) attributes
  * New internal telemetry metrics: `otelcol_sysman_sampler_missed_deadlines`,
    `otelcol_sysman_sampler_interval_usage` and `otelcol_crashlogs_dropped`
* Fixes:
  * `intel_xpu_info` exporter reported an empty subdevice ID, and aggregated
    memory modules of the same type on different subdevices
  * `intel_xpu_info` exporter event `message` was empty for non-string log record bodies
  * `intel_xpu_status` processor and `intel_xpu_info` exporter attribute filters did not match non-string attributes
* Workarounds (for L0 Sysman metrics functionality):
  * Report also disabled power limits (part of [#184](https://github.com/intel/xpumanager/issues/184) fix)
  * SR-IOV virtual functions are skipped, as they provide duplicate or bogus metrics of their PF
  * OEM serial ID is used as `hw.gpu.info` serial number fallback (like `xpu-smi` does)
* Config updates:
  * `intel_xpu` receiver:
    * `subsystems` option, to disable scraping of whole metric subsystems
  * `intel_crashlog` receiver:
    * `min_file_size` (default 1 byte, i.e. skip empty files) and `max_file_size` (default 1 MiB) options
  * `intel_xpu_status` processor:
    * Metrics aggregation (`aggregate`) support for rules
    * `operator` (`In` / `NotIn`) support for attribute filters
  * `intel_xpu_info` exporter:
    * `operator` (`In` / `NotIn`) support for attribute filters
* New extensions included:
  * `health_check` extension, enabled by default in the example config and in the Helm chart,
     for checking the collector status over HTTP (port 13133)
  * `basicauth` and `bearertokenauth` extensions for authenticating the OTLP exporters and the Prometheus exporter endpoint
* XPUMD binary reports the actual XPUMD version (instead of `0.0.0`)
* XPUMD privileges:
  * `NET_ADMIN` capability is required by an upcoming GPU driver
    release for the RAS error events, and is added to the Helm chart
* Sysman Go bindings:
  * Update to L0 API spec v1.19.12 (in loader 1.34.0), adding
    new extensions for driver properties, driver-scoped events and info logs
* Go dependencies:
  * OTel collector update to v0.163.0 + other version updates
* XPUMD image:
  * Base image digest pinned
  * The `xpumd` image now only contains the daemon, the stub Level-Zero driver and `xpuinfo-cli`
    moved to the new `xpumd-devel` image variant
  * The `xpumd-devel` image now includes also the `list-sysman` and `events-sysman` example apps from the level-zero-go bindings
  * L0 driver stack update to 26.40.40196.8 + loader 1.34.0
* Helm chart:
  * Readiness probe for the xpumd container (`readinessProbe`), using the `health_check` extension
  * Liveness probe (`livenessProbe`), disabled by default
  * `intel_xpu_status` temperature and power warning threshold rules synced with `xpu-smi`
    (also in the example config), including new `critical` states for the core and memory
    temperatures (memory temperature `warning` state replaced by `critical` one)


## XPUM 2.3.0

* Breaking (metric) changes:
  * New `hw.gpu.ecc.state` metric replaces the `ecc_*` ECC configuration states for the `hw.status` metric (to reserve the `hw.status` metric for `ok` and issue states)
    * **Action required:** `hw_status{hw_type="gpu",hw_state="ecc_<state>"}` queries need to be updated to `hw_gpu_ecc_state{hw_state="<state>"}`
  * `hw.memory.ecc` attribute of the `hw.gpu.info` metric renamed to `hw.gpu.ecc.support` (to match the new ECC state metric)
    * **Action required:** `hw_gpu_info{hw_memory_ecc=...}` queries need to be updated to `hw_gpu_info{hw_gpu_ecc_support=...}`
* OTel metric updates:
  * New `ok` state for the GPU device in the `hw.status` metric
    * `hw_status{hw_type="gpu",hw_state="ok"}` aggregates the device level GPU states
  *  `hw.memory.free` is reported regardless of whether `hw.memory.size` (+ derived metrics) are available
* Fixes:
  * Device re-initialization on attach is done once per device bind
* Other changes:
  * New (experimental) `intel_device_watch` extension that logs device changes and
    can exit XPUMD so that a restarted container gets updated device files
* L0 Go bindings:
  * Update to L0 API spec v1.18.31 (in loader 1.33)
* Go dependencies:
  * OTel collector update to v0.161.0 / v1.67 + security updates
* XPUMD image:
  * L0 driver stack update to 26.35.39758.10 + loader 1.34.0


## XPUM 2.2.0

* OTel metric updates:
  * New GPU `hw.status` states from the L0 device state extension:
    `wedged`, `survivability` and `flash_override`
* Fixes:
  * `hw.power.limit` was reported million times too large (mW -> W conversion error)
  * Crash on zero `sampling_interval`, and on missing parent metric in the `intel_xpu_status` processor
* L0 Go bindings:
  * Update to L0 API spec v1.18.31 (loader v1.33.0)
* Go dependencies:
  * OTel collector update to v0.159.0 / v1.65 + other version updates
* XPUMD image:
  * L0 driver stack update to 26.31.39395.13 + loader 1.33.1
  * Libraries needed by the RAS metrics (libnl) and the info logs (libtracefs) added
* Helm chart:
  * PERFMON capability used by default instead of SYS_ADMIN one
    * This improves security, but there may still be some (typically very old) setups
      that require much wider SYS_ADMIN capability for GPU utilization metrics access
* Dashboard:
  * New metrics and usability improvements. Requires Grafana 13.x (or newer)


## XPUM 2.1.0

* Breaking (config) changes:
  * Module names changed for readability / consistency
    * `intelxpu` => `intel_xpu`
    * `intelxpuinfo` => `intel_xpu_info` (also default name for gRPC local socket changed)
    * `intelxpustatus` => `intel_xpu_status`
* Fixes:
  * Do not fail if `intel_xpu` L0 Sysman init fails ([#129](https://github.com/intel/xpumanager/issues/129))
    * Avoids DRA driver exit when it's configured to use XPUMD for GPU health info
    * Allows `intel_crashlog` module to be used even when L0 driver stack finds no GPUs
    * (`fail_on_sysman_init_error` config option restores earlier behavior)
* Other (XPUMD init) changes:
  * Re-initialize Sysman after getting device detach / attach event
* L0 Go bindings:
  * Update to L0 API spec v1.16.24 (in loader 1.32.0)
* Go dependencies:
  * Security updates + other version updates (to gRPC, OTel etc modules)
* XPUMD image:
  * L0 driver stack update to 26.27.39122.11 + loader 1.32.0


## XPUM 2.0.1

* Fixes:
  * Filter out bogus power values caused by Sysman energy counter value wraparounds
    ([#130](https://github.com/intel/xpumanager/issues/130))
  * Filter out / avoid `hw.status` warnings for ECC states that are not indicative of health
* Other changes:
  * XPUMD API: New `intelxpuinfo/api` Go module for the GPU info gRPC endpoint
  * Disable backtraces for error / warning logs (as they seem to be interpreted as crashes)
* Other changes:
  * Security enhancements
* Go dependencies:
  * Security updates
* XPUMD image:
  * L0 driver stack update to 26.22.38646.4 + loader 1.30.0

XPUMD integration with the other Kubernetes GPU components:

* DRA GPU driver can use XPUMD for node GPU health information, and to
  avoid needing `privileged` mode itself
* GPU operator supports installing XPUMD along with the DRA driver


## XPUM 2.0.0

* First release of the XPUM daemon rewrite in Go
* XPUM image: L0 driver stack 26.18.38308.1 + loader 1.28.6

### XPUM v2.0 vs XPUM v1.x

Below is an overview of the major differences between the XPUM 1.x and
2.0 versions, for their daemon / exporter / remote API functionality.

#### XPUM 2.x rewrite

* Daemon and exporter in the same process
  * Implemented in Go on top of OpenTelemetry (OTel) packages and Level-Zero Go bindings
* Provides OTLP (OTel protocol) and Prometheus endpoints for the metrics
  * Metric names and attributes follow OTel conventions
    (OTel `hw.*` metric names translate to `hw_*` for Prometheus)
  * No "destructive" GPU operations supported, only GPU metric / status queries
  * OTLP (gRPC/HTTP/S) endpoint provides also events and logs in addition to metrics
* Separate endpoint to provide GPU state information for Kubernetes DRA Intel GPU driver
* Extensive configuration support through YAML configuration file(s)
* Kubernetes deployment via GHCR Helm repository `xpumd` chart

##### Missing metrics

Compared to XPUM 1.x, XPUM 2.0 lacks support for the following GPU metrics:

* EU active/stall/idle metrics
  * OA HW counter config is GPU-wide, and processing them can have noticeable
    performance impact, so these were not enabled by default even in v1.x
  * Use instead e.g. VTune for debugging performance issues
* Fabric (XeLink) metrics - not relevant for BMG

#### XPUM 1.x

* XPUM daemon and exporter functionality in separate processes
  * Daemon implemented in C++, on top of `libxpum`
  * Exporter implemented in Python, on top of `gunicorn` server and the XPUM daemon
* Daemon provides additional functionality for `xpumcli` (compared to daemon-less `xpu-smi`)
* Exporter provides XPUM REST API and Prometheus metrics endpoints
  * Prometheus metric names and attributes are XPUM specific (`xpum_*`)
  * XPUM REST API endpoint supports all of XPUM functionality,
    including "destructive" GPU operations
  * Endpoints configured through env vars and CLI options
  * Metrics need to be configured on the daemon side
    (options use numeric metric IDs instead of metric names)
* Kubernetes deployment via project `kustomize` files
