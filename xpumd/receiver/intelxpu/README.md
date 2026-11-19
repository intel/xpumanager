# Intel XPU Receiver

* [Overview](#overview)
  * [Reducing amount of metrics](#reducing-amount-of-metrics)
* [Configuration](#configuration)
  * [Example Configuration](#example-configuration)
  * [Configuration Parameters](#configuration-parameters)
    * [info_logs](#infologs)
* [GPU Events](#gpu-events)
  * [Attributes](#attributes)
* [GPU Info Logs](#gpu-info-logs)
  * [Log Record Format](#log-record-format)
    * [Attributes](#attributes-1)
  * [Known Limitations](#known-limitations)

## Overview

The Intel XPU Receiver collects Intel GPU telemetry through the
[Level Zero Sysman API](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/PROG.html)
and emits it as:

* **Metrics** for GPU utilization, power, frequency, temperature, memory, PCIe
  and device health, see the [metrics documentation](sysman/documentation.md)
  for details. The [metric semantics](semantics.md) document the reasoning
  behind the used metric and attribute naming.
* **Log records** for the GPU events reported by the driver, and for the GPU
  *info logs*, currently CPER records reporting hardware errors detected by
  the GPU.

The available telemetry depends on the hardware, firmware, kernel and GPU driver
of the host, and on the privileges of the daemon. See the
[XPUM daemon README](../../README.md#metrics) for the details.

### Reducing amount of metrics

One may want fewer metrics from XPUMD e.g. to reduce Prometheus
service resource usage, while avoiding losing data that might turn
out important later on.

Metrics documented as being derived from other metrics can be safely
disabled in the XPUMD configuration because their values can also be
calculated in (e.g. Grafana) metric dashboards.

> [!NOTE]
> XPUMD providing derived metrics is mainly a convenience for use-cases
> that directly consume metric _point_ values (e.g. validation), though
> XPUMD can also calculate rate values marginally more accurately than
> later cluster telemetry stages (because it uses measurement timestamps
> instead of reporting timestamps). That difference should not matter
> normally though.

Another alternative (to calculating derived metrics at visualization),
is reducing amount of metrics by disabling static `size` and `limit`
metrics when those values are known for all cluster HW.  There's also
large number of frequency metrics related to its value aggregation and
states, and the whole set of them is typically of less interest than
the other metrics.

Disabling a metric causes the GPU driver queries specific to it to be skipped.

## Configuration

### Example Configuration

```yaml
receivers:
  intel_xpu:
    collection_interval: 5s
    initial_delay: 1s
    timeout: 0
    sampling_interval: 1s
    fail_on_sysman_init_error: false
    info_logs:
      enabled: false
      instance_name: xpumd
    metrics:
      hw.memory.size:
        enabled: false
    subsystems:
      ras:
        enabled: false
```

### Configuration Parameters

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `collection_interval` | duration | `1m` | Metrics collection interval, must be at least 1s and at least twice the `sampling_interval` |
| `initial_delay` | duration | `1s` | Delay before the first metrics collection, any non-positive value means immediately |
| `timeout` | duration | `0s` | Metrics collection timeout, `0s` means no timeout |
| `sampling_interval` | duration | `1s` | Sampling interval of the high-frequency (aggregated) metrics, must be at least 1ms |
| `fail_on_sysman_init_error` | bool | `false` | Whether to fail the daemon startup if the Sysman API cannot be initialized, e.g. when there is no GPU driver or no access to the GPU devices |
| `info_logs` | object | see below | Collection of the GPU info logs |
| `metrics` | map | `{}` | Per-metric `enabled` overrides, see the [metrics documentation](sysman/documentation.md) |
| `subsystems` | map | `{}` | Subsystem configuration, see [subsystems](#subsystems) below |

#### info_logs

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `enabled` | bool | `false` | Whether the info logs are collected |
| `instance_name` | string | `xpumd` | Name of the collection instance the records are collected into (a tracefs instance in the case of the CPER records). Required, and must not contain `/`. The name is exclusive and startup fails if the instance is already in use by another process. |

#### subsystems

The metrics are collected by subsystem scrapers, each covering one "component"
of the GPU. Currently, each subsystem has only one setting, `enabled` (bool),
that controls whether the subsystem is scraped. A disabled subsystem is not
enumerated, and its driver queries are not made, so none of its metrics are
collected, regardless of the `metrics` configuration. All subsystems are
enabled by default.

| Subsystem | Description |
|-----------|-------------|
| `device` | Device-level metrics: ECC state, device state and health, PCI link state and bandwidth |
| `engine` | Engine utilization |
| `fan` | Fan speeds |
| `frequency` | Frequencies and throttling |
| `memory` | Memory usage, bandwidth and health |
| `power` | Power and energy |
| `ras` | RAS error counters |
| `temperature` | Temperatures |
| `vf` | SR-IOV virtual function engine utilization and memory usage, see [semantics](semantics.md#sr-iov-virtual-functions) |

> [!NOTE]
> The `hw.gpu.info` metric is always collected, also when the `device`
> subsystem is disabled.

> [!IMPORTANT]
> Disabling the `device`, `frequency` or `memory` subsystem also removes the
> `hw.status` metrics they report.

## GPU Events

The receiver registers for all
[Sysman events](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zes-event-type-flags-t)
of every enumerated device and emits each reported event as a log record:

| Field | Value |
|-------|-------|
| `EventName` | `com.intel.gpu.` + event type, e.g. `com.intel.gpu.DEVICE_DETACH` |
| `Body` | Event type, e.g. `DEVICE_DETACH` |
| `Timestamp` | Time the event was received |
| `SeverityNumber`, `SeverityText` | Severity of the event, e.g. `Error` for the `DEVICE_DETACH` event |

A `DEVICE_ATTACH` or `DEVICE_DETACH` event also triggers a full rescan of the device.

### Attributes

| Attribute | Type | Description |
|-----------|------|-------------|
| `hw.id` | string | Device UUID |
| `hw.name` | string | Device name, e.g. `gpu-1` |
| `hw.model` | string | Device model name |
| `hw.serial_number` | string | Device serial number (OEM serial ID as fallback) |
| `pci.bdf` | string | PCI Bus:Device.Function address of the device |
| `pci.device_id` | string | PCI device ID |
| `pci.vendor_id` | string | PCI vendor ID |

## GPU Info Logs

Info logs are a family of log records that the GPU driver collects and provides
through the Sysman API. Currently the only supported format is
[CPER](https://uefi.org/specs/UEFI/2.10/Apx_N_Common_Platform_Error_Record.html)
(UEFI Common Platform Error Record), i.e. records of hardware errors detected
by the GPU. The records are emitted as opaque binary blobs. Tooling for
decoding the CPER sections is separate from XPUMD.

Collection is event driven.

Collecting requires elevated privileges: the CPER records need read/write access
to the kernel tracing filesystem (`/sys/kernel/tracing`). In a container, that
means running as root with the host tracefs mounted writable, and without
AppArmor / SELinux confinement, as the default container profile and label deny
the tracefs writes.

Records reported by the driver as dropped (lost due to its collection
buffer overflow), are counted in the
`otelcol_receiver_dropped_info_log_records` internal metric, see the
[internal telemetry](sysman/documentation.md#internal-telemetry) of the receiver.
If the driver doesn't report the number of dropped records, the counter is
incremented by one, the lower bound.

### Log Record Format

| Field | Value |
|-------|-------|
| `EventName` | `com.intel.gpu.info_log.cper` |
| `Body` | Raw CPER record (bytes) |
| `Timestamp`, `ObservedTimestamp` | Time the record was read, see the limitations below |
| `SeverityNumber` | Severity of the type of the record: `9` (Info) for an informational record, `13` (Warn) for a corrected error, `21` (Fatal) for a fatal one and `17` (Error) for the rest |
| `SeverityText` | Name of the severity number, e.g. `Warn` |

#### Attributes

| Attribute | Type | Description |
|-----------|------|-------------|
| `pci.bdf` | string | PCI Bus:Device.Function address from the record metadata |
| `cper.fru_id` | string | UUID of the FRU (Field Replaceable Unit) reporting the record, from the record metadata |
| `cper.record_type` | string | Type of the record, from the record metadata, e.g. `ERROR_CORRECTED` |
| `cper.timestamp_ns` | int | Record timestamp from the record metadata, nanoseconds from a reference point specific to the driver |
| `hw.id`, `hw.name`, `hw.model`, `hw.serial_number`, `pci.device_id`, `pci.vendor_id` | string | Attributes of the device matching `pci.bdf`, omitted if no device matches |

### Known Limitations

1. The metadata timestamp is nanoseconds from a reference point that is specific
   to the driver, so it cannot be converted to wall clock time. It is provided as
   an attribute only and the record is stamped with the observation time.
2. The event is the only trigger, i.e. there is no periodic polling.
   Records that are already pending when the daemon starts are emitted only when
   the next record arrives. The records still pending at shutdown are lost when
   the collection instance (e.g. CPER event tracefs buffer) is deleted.
3. Collection is started once at startup. If starting it fails or a read fails
   later on, the records of that info log are not collected for the lifetime of
   daemon. The only fatal failure is the collection instance name being already
   in use (see `instance_name` above).

## Internal Telemetry

See the [metrics documentation](sysman/documentation.md#internal-telemetry) for the emitted metrics.
