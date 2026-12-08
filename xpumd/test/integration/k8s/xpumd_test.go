//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package k8s

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	pb "github.com/intel/xpumanager/xpumd/exporter/intelxpuinfo/api/deviceinfo/v1alpha2"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"go.yaml.in/yaml/v4"
	"google.golang.org/protobuf/testing/protocmp"
)

func TestMain(m *testing.M) {
	os.Exit(runMain(m))
}

// TestNoSysman verifies that xpumd starts successfully even when the L0 Sysman
// API cannot be initialized (e.g. no GPU driver or device access). This
// exercises the default fail_on_sysman_init_error: false behaviour.
//
// The test deploys xpumd with a stub driver configured to return an error from
// zesInit. The pod should still reach Running state and the Prometheus endpoint
// should be reachable (with no GPU-specific metrics).
func TestNoSysman(t *testing.T) {
	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	tunnel := tc.forwardPort(t, servicePort)
	t.Cleanup(tunnel.stop)
	endpoint := tunnel.endpoint()

	families := waitForMetricsEndpoint(t, endpoint, 30*time.Second)

	// No GPU metrics should be present — the registry is empty.
	for _, name := range []string{"hw_gpu_info", "hw_frequency_hertz"} {
		if _, ok := families[name]; ok {
			t.Errorf("expected no %q metrics with no GPU, but they were present", name)
		}
	}
}

func runMain(m *testing.M) (exitCode int) {
	flag.Parse()

	var err error
	suite, err = newSuiteConfig()
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to initialize test suite config: %v\n", err)
		return 1
	}

	// Run in an existing cluster
	if *useExistingCluster {
		return runTests(m)
	}

	// Setup and teardown a temporary kind cluster for the test suite
	suffix := fmt.Sprintf("%x", time.Now().UnixNano())
	if suite.kindClusterName == "" {
		suite.kindClusterName = defaultKindClusterBase + suffix
	}
	kind := newKindCluster(suite.kindClusterName)
	fmt.Printf("Creating kind cluster %q\n", suite.kindClusterName)
	if err := kind.create(); err != nil {
		fmt.Fprintf(os.Stderr, "failed to create kind cluster: %v\n", err)
		return 1
	}
	defer func() {
		if err := kind.delete(); err != nil {
			fmt.Fprintf(os.Stderr, "failed to delete kind cluster: %v\n", err)
			if exitCode == 0 {
				exitCode = 1
			}
		}
	}()

	kubeconfigFile, err := kind.writeKubeconfig()
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to write kind kubeconfig: %v\n", err)
		return 1
	}
	defer func() {
		if err := os.Remove(kubeconfigFile); err != nil {
			fmt.Fprintf(os.Stderr, "failed to remove kubeconfig file: %v\n", err)
		}
	}()

	suite.kubeconfigPath = kubeconfigFile
	fmt.Printf("Kind cluster %q ready (kubeconfig: %s)\n", suite.kindClusterName, kubeconfigFile)

	if *kindLoadImage {
		if err := kind.loadImage(); err != nil {
			fmt.Fprintf(os.Stderr, "failed to load image into kind: %v\n", err)
			return 1
		}
	}

	return runTests(m)
}

// runTests runs the tests and collects coverage data (if enabled), before the cluster teardown.
func runTests(m *testing.M) int {
	if !suite.coverageEnabled() {
		return m.Run()
	}

	cc, err := newCoverageCollector()
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to prepare coverage data collection: %v\n", err)
		return 1
	}
	defer cc.stop()

	exitCode := m.Run()
	if err := cc.collect(); err != nil {
		fmt.Fprintf(os.Stderr, "failed to collect coverage data: %v\n", err)
		return 1
	}
	return exitCode
}

// TestMetrics verifies the Prometheus metrics exposed by xpumd.
//
// Divided into sub-scenarios, each defined by two files in the testdata directory:
//
//  1. {TEST_NAME}-{SCENARIO_NAME}-stub_driver_config.yaml:
//     controls what the fake GPU driver reports
//  2. An entry keyed by {SCENARIO_NAME} in {TEST_NAME}-assertions.yaml:
//     specifies metrics assertions, assertions common to all scenarios belong under the "common" key
//
// In addition, the test suite seeds an initial stub driver config
// {TEST_NAME}-stub_driver_config.yaml that is loaded at setup time.
//
// All scenarios share the same Helm values file. We rely on the default
// helm_values.yaml, but, test specific overrides could be specified in
// {TEST_NAME}-helm_values.yaml where {TEST_NAME} is the name of the test
// function, i.e. "TestMetrics".
//
// This pattern can be used add more scenarios in this test (function) or to add more tests (functions).
func TestMetrics(t *testing.T) {
	assertConfig, err := loadAssertions(t)
	if err != nil {
		t.Fatalf("failed to load assertions: %v", err)
	}

	tc := newTestConfig(t)

	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	tunnel := tc.forwardPort(t, servicePort)
	t.Cleanup(tunnel.stop)
	endpoint := tunnel.endpoint()

	commonAssertions := requireScenarioConfig(t, assertConfig, "common").MetricsAssertions

	t.Run("InitialValues", func(t *testing.T) {
		// The initial stub driver config is loaded at setup time, so we don't need to load one here.
		assertions := requireScenarioConfig(t, assertConfig, path.Base(t.Name()))
		families := assertions.MetricsSentinel.waitFor(t, endpoint, 30*time.Second)

		commonAssertions.assert(t, families)
		assertions.MetricsAssertions.assert(t, families)
	})

	t.Run("UpdatedValues", func(t *testing.T) {
		tc.loadStubDriverConfig(t)

		assertions := requireScenarioConfig(t, assertConfig, path.Base(t.Name()))
		families := assertions.MetricsSentinel.waitFor(t, endpoint, 30*time.Second)

		commonAssertions.assert(t, families)
		assertions.MetricsAssertions.assert(t, families)
	})
}

// TestPartialDeviceInit verifies that xpumd handles partial device initialization gracefully.
func TestPartialDeviceInit(t *testing.T) {
	assertConfig, err := loadAssertions(t)
	if err != nil {
		t.Fatalf("failed to load assertions: %v", err)
	}

	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	tunnel := tc.forwardPort(t, servicePort)
	t.Cleanup(tunnel.stop)
	endpoint := tunnel.endpoint()

	commonAssertions := requireScenarioConfig(t, assertConfig, "common").MetricsAssertions

	t.Run("InitialState", func(t *testing.T) {
		assertions := requireScenarioConfig(t, assertConfig, path.Base(t.Name()))
		families := assertions.MetricsSentinel.waitFor(t, endpoint, 30*time.Second)

		commonAssertions.assert(t, families)
		assertions.MetricsAssertions.assert(t, families)
	})

	t.Run("AfterAttach", func(t *testing.T) {
		tc.loadStubDriverConfig(t)

		// Use temperature of device 2 as a sentinel to wait for the stub
		// driver config to be loaded. Device 1 starts firing DEVICE_ATTACH events.
		loaded := requireScenarioConfig(t, assertConfig, path.Base(t.Name()))
		loaded.MetricsSentinel.waitFor(t, endpoint, 30*time.Second)

		// Sleep to ensure that the DEVICE_ATTACH event is received at least once, then clear it to settle.
		time.Sleep(1 * time.Second)
		tc.loadStubDriverConfigFrom(t, suite.testdataFile(t, "Settled-"+stubDriverConfigBasename))

		assertions := requireScenarioConfig(t, assertConfig, path.Base(t.Name())+"-Settled")
		families := assertions.MetricsSentinel.waitFor(t, endpoint, 60*time.Second)

		commonAssertions.assert(t, families)
		assertions.MetricsAssertions.assert(t, families)
	})
}

// TestSysmanErrors verifies that the intel_xpu receiver tolerates a Sysman
// backend that fails, and keeps reporting whatever is still available.
func TestSysmanErrors(t *testing.T) {
	assertConfig, err := loadAssertions(t)
	if err != nil {
		t.Fatalf("failed to load assertions: %v", err)
	}

	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	tunnel := tc.forwardPort(t, servicePort)
	t.Cleanup(tunnel.stop)
	endpoint := tunnel.endpoint()

	t.Run("InitialState", func(t *testing.T) {
		requireScenarioConfig(t, assertConfig, path.Base(t.Name())).waitFor(t, endpoint, 30*time.Second)

		tc.k8sClient.waitForContainerLogs(t, tc.podName, xpumdContainer, []string{
			// gpu-1: nothing but the device properties is available
			"Failed to enumerate Sysman engine groups",
			"Failed to enumerate firmwares",
			"Failed to enumerate device fans",
			"Failed to enumerate frequency domains",
			"Failed to enumerate memory modules",
			"Failed to enumerate power domains",
			"Failed to enumerate RAS error sets",
			"Failed to enumerate temperature sensors",
			"Device GetState() failed: device state not available",
			"Device PciGetState() failed: PCI state not available",
			"Device GetHealthStatusExt() failed: complete device health status not available",
			"Device EventRegister() failed: device events unavailable",
			// gpu-2: engine metrics are never reported by the stub driver, as the activity counters do not advance
			"Failed to create Sysman engine group",
			// gpu-2: power-3 limits query fails, power-4 has only a limit with non-Watt unit
			"Power GetLimitsExt() failed: power limit metrics unavailable / disabled",
			"Power GetLimitsExt(): no suitable power limits",
			// The driver level event listening never succeeds
			"Event listening failed",
		}, 30*time.Second)
	})

	t.Run("UpdatedValues", func(t *testing.T) {
		tc.loadStubDriverConfig(t)

		requireScenarioConfig(t, assertConfig, path.Base(t.Name())).waitFor(t, endpoint, 30*time.Second)

		tc.k8sClient.waitForContainerLogs(t, tc.podName, xpumdContainer, []string{
			// gpu-2: the previously healthy engine group fails
			"Engine GetActivity() failed: engine metrics disabled",
			// gpu-2: the aggregated frequency metrics depend on the sampling timing
			"Frequency GetState() failed: aggregated metrics sampling stopped",
			// gpu-2: The energy counter of power-4 jumps to ~3 MW, thus filtered out as bogus.
			// (power-5 limits query failure is verified by its limit metric absence, as
			// the same failure log message was already emitted for power-3.)
			"Invalid power value skipped",
		}, 30*time.Second)
	})
}

// TestCounterReset verifies that rates and ratios are not derived from counters
// that go backwards (e.g. reset), which would otherwise be seen as huge
// wrapped diffs.
func TestCounterReset(t *testing.T) {
	assertConfig, err := loadAssertions(t)
	if err != nil {
		t.Fatalf("failed to load assertions: %v", err)
	}

	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	tunnel := tc.forwardPort(t, servicePort)
	t.Cleanup(tunnel.stop)
	endpoint := tunnel.endpoint()

	t.Run("InitialState", func(t *testing.T) {
		requireScenarioConfig(t, assertConfig, path.Base(t.Name())).waitFor(t, endpoint, 30*time.Second)
	})

	t.Run("Reset", func(t *testing.T) {
		tc.loadStubDriverConfig(t)
		requireScenarioConfig(t, assertConfig, path.Base(t.Name())).waitFor(t, endpoint, 30*time.Second)
	})

	// Values advancing from the reset ones are used again
	t.Run("AfterReset", func(t *testing.T) {
		tc.loadStubDriverConfig(t)
		requireScenarioConfig(t, assertConfig, path.Base(t.Name())).waitFor(t, endpoint, 30*time.Second)
	})
}

// TestXpuinfo verifies the gRPC streams of the intel_xpu_info exporter.
func TestXpuinfo(t *testing.T) {
	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	t.Run("Health", func(t *testing.T) {
		logs := tc.runXpuinfoCLI(context.Background(), t, "xpuinfo-cli-health",
			[]string{"--no-events", "--oneshot"}, nil)

		var resp pb.DeviceHealthResponse
		require.NoError(t, yaml.Unmarshal([]byte(logs), &resp), "unmarshal health response\nlogs:\n%s", logs)

		want := &pb.DeviceHealthResponse{
			Devices: []*pb.DeviceHealth{
				{
					Info: &pb.DeviceInformation{
						Uuid:  "12345678-0000-0000-0000-000000000000",
						Model: "Super 3000",
						Pci: &pb.PciInfo{
							Bdf:      "0000:05:00.0",
							DeviceId: "0bd5",
							VendorId: "8086",
						},
						Firmwares: []*pb.FirmwareInfo{
							{
								Name:        "gfx",
								SubdeviceId: "",
								Version:     "1.2.3.4",
							},
						},
						Memory: []*pb.MemoryInfo{
							{
								Type:        "hbm",
								SubdeviceId: "",
								Size:        17179869184,
							},
						},
					},
					Health: []*pb.HealthStatus{
						{
							Name:     "frequency",
							Severity: pb.SeverityLevel_SEVERITY_LEVEL_OK,
							Reason:   "ok",
						},
						{
							Name:     "memory",
							Severity: pb.SeverityLevel_SEVERITY_LEVEL_OK,
							Reason:   "ok",
						},
						{
							Name:     "temperature",
							Severity: pb.SeverityLevel_SEVERITY_LEVEL_OK,
							Reason:   "ok",
						},
					},
				},
			},
		}
		assert.Empty(t, cmp.Diff(want, &resp, protocmp.Transform()), "health response mismatch (-want +got)")
	})

	t.Run("Events", func(t *testing.T) {
		logs := tc.runXpuinfoCLI(context.Background(), t, "xpuinfo-cli-events",
			[]string{"--no-health", "--oneshot"},
			func() { tc.loadStubDriverConfig(t) })

		var resp pb.DeviceEventResponse
		require.NoError(t, yaml.Unmarshal([]byte(logs), &resp), "unmarshal event response\nlogs:\n%s", logs)

		want := &pb.DeviceEventResponse{
			Device: &pb.DeviceIdentification{
				Uuid:  "12345678-0000-0000-0000-000000000000",
				Model: "Super 3000",
				Pci: &pb.PciInfo{
					Bdf:      "0000:05:00.0",
					DeviceId: "0bd5",
					VendorId: "8086",
				},
			},
			Reason:   "device_detach",
			Message:  "DEVICE_DETACH",
			Severity: pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_ERROR,
		}
		assert.Empty(t, cmp.Diff(want, &resp, protocmp.Transform()), "event response mismatch (-want +got)")
	})

	t.Run("InfoLogEvents", func(t *testing.T) {
		// Load stub config before starting the client to clears events from previous subtest
		tc.loadStubDriverConfig(t)
		logs := tc.runXpuinfoCLI(context.Background(), t, "xpuinfo-cli-infolog-events",
			[]string{"--no-health", "--oneshot"}, nil)

		var resp pb.DeviceEventResponse
		require.NoError(t, yaml.Unmarshal([]byte(logs), &resp), "unmarshal event response\nlogs:\n%s", logs)

		want := &pb.DeviceEventResponse{
			Device: &pb.DeviceIdentification{
				Uuid:  "12345678-0000-0000-0000-000000000000",
				Model: "Super 3000",
				Pci: &pb.PciInfo{
					Bdf:      "0000:05:00.0",
					DeviceId: "0bd5",
					VendorId: "8086",
				},
			},
			Reason:   "info_log.cper",
			Message:  "binary record, 18 bytes", // "CPER-RECORD-DEVICE"
			Severity: pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_ERROR,
		}
		assert.Empty(t, cmp.Diff(want, &resp, protocmp.Transform()), "event response mismatch (-want +got)")
	})
}

// TestCrashlog verifies the intel_crashlog receiver.
// It also verifies the OTLP functionality (the built-in otlp exporter): our
// otlp exporter forwards emitted log records to a stock
// opentelemetry-collector whose output is then used to verify the test case.
func TestCrashlog(t *testing.T) {
	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)
	ch := newCrashlogHelper(tc)

	crashlogData := []byte("This is a fake GPU crash dump used by TestCrashlog\n")
	t.Run("EmitMatchingFile", func(t *testing.T) {
		const name = "gpu-0000:00:1e.2-crash.crashlog"
		ch.writeCrashlogFile(t, crashlogData, name)

		rec := ch.waitForCrashlogRecord(t, name, 30*time.Second)

		assert.Equal(t, crashlogData, rec.Body, "crashlog record body mismatch")
		assert.Equal(t, "0000:00:1e.2", rec.Attributes["pci.bdf"], "pci.bdf attribute mismatch")
	})

	t.Run("IgnoreNonMatchingFile", func(t *testing.T) {
		const name = "gpu-0000:00:1e.2-crash.txt" // default globs are ["*.bin", "*.crashlog"]
		ch.writeCrashlogFile(t, crashlogData, name)

		ch.assertNoCrashlogRecord(t, name, 10*time.Second)
	})

	t.Run("NoBDFInFilename", func(t *testing.T) {
		const name = "crash-no-bdf.crashlog"
		ch.writeCrashlogFile(t, crashlogData, name)

		rec := ch.waitForCrashlogRecord(t, name, 30*time.Second)

		_, hasBDF := rec.Attributes["pci.bdf"]
		assert.False(t, hasBDF, "pci.bdf attribute should be omitted when filename has no BDF")
		assert.Equal(t, crashlogData, rec.Body, "crashlog record body mismatch")
	})

	t.Run("DropTooLargeFile", func(t *testing.T) {
		const name = "too-large.crashlog"
		ch.writeCrashlogFile(t, make([]byte, 129), name) // max_file_size is 128 in the helm values

		tunnel := tc.forwardPort(t, 8888)
		t.Cleanup(tunnel.stop)
		metricAssertion{
			Name:   "otelcol_crashlogs_dropped",
			Labels: labels{"reason": "too_large"},
			Value:  new(1.0),
		}.waitFor(t, tunnel.endpoint(), 30*time.Second)
	})
}

// TestInfoLogs verifies the info log collection of the intel_xpu receiver, i.e.
// the CPER records that the GPU driver provides.
//
// Like in TestCrashlog, the emitted records are collected with a stock
// opentelemetry-collector receiving them through our OTLP exporter.
//
// The stable Sysman info log API is verified, the driver implements the Intel
// experimental one as well (see TestInfoLogsExperimental) but the stable one
// is preferred.
func TestInfoLogs(t *testing.T) {
	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	records := waitForInfoLogRecords(t, tc, 2, 60*time.Second)
	for _, rec := range records {
		assert.NotEqual(t, []byte("CPER-RECORD-INTEL-EXP"), rec.Body,
			"info log record of the Intel experimental API emitted, the stable API should be preferred")
	}

	// Keep the first record of each PCI address, the rest are repeats of them.
	recordByBDF := map[string]logRecord{}
	for _, rec := range records {
		bdf := rec.Attributes["pci.bdf"]
		if _, seen := recordByBDF[bdf]; !seen {
			recordByBDF[bdf] = rec
		}
	}

	t.Run("KnownDevice", func(t *testing.T) {
		rec, found := recordByBDF["0000:05:00.0"]
		require.True(t, found, "no info log record of the Sysman device found, got: %v", recordByBDF)

		assert.Equal(t, []byte("CPER-RECORD-DEVICE"), rec.Body, "info log record body mismatch")
		// The severity comes from the type of the record.
		assert.Equal(t, "Warn", rec.SeverityText, "info log record severity mismatch")
		// The record is attributed to the device that reported it.
		want := map[string]string{
			"cper.timestamp_ns": "1234567",
			"cper.fru_id":       "12345678-000a-00b0-0c00-00000000d000",
			"cper.record_type":  "ERROR_CORRECTED",
			"pci.bdf":           "0000:05:00.0",
			"hw.id":             "12345678-0000-0000-0000-000000000000",
			"hw.name":           "gpu-1",
			"hw.model":          "Super 3000",
			"hw.serial_number":  "SN-0001",
			"pci.device_id":     "0bd5",
			"pci.vendor_id":     "1234",
		}
		assert.Equal(t, want, rec.Attributes, "info log record attributes mismatch")
	})

	t.Run("UnknownDevice", func(t *testing.T) {
		rec, found := recordByBDF["0000:06:00.0"]
		require.True(t, found, "no info log record of the unknown device found, got: %v", recordByBDF)

		assert.Equal(t, []byte("CPER-RECORD-UNKNOWN"), rec.Body, "info log record body mismatch")
		assert.Equal(t, "Fatal", rec.SeverityText, "info log record severity mismatch")
		// Only the metadata of the record itself, there is no device to attribute it to.
		want := map[string]string{
			"cper.timestamp_ns": "7654321",
			"cper.fru_id":       "12345678-000a-00b0-0c00-00000000d001",
			"cper.record_type":  "ERROR_FATAL",
			"pci.bdf":           "0000:06:00.0",
		}
		assert.Equal(t, want, rec.Attributes, "info log record attributes mismatch")
	})

	t.Run("DroppedRecords", func(t *testing.T) {
		// Number of dropped records that the stub driver reports on every call. A
		// read makes two calls (a query and the read itself), both reporting it.
		const droppedPerCall = 3

		tunnel := tc.forwardPort(t, telemetryPort)
		t.Cleanup(tunnel.stop)

		// NOTE: the internal telemetry endpoint is configured to omit the type and unit suffixes (thus no "_total" suffix)
		assertion := metricAssertion{Name: "otelcol_receiver_dropped_info_log_records"}
		families := assertion.waitFor(t, tunnel.endpoint(), 30*time.Second)

		metric, err := assertion.findMetric(families)
		require.NoError(t, err)
		assert.GreaterOrEqual(t, metricValue(metric), float64(2*droppedPerCall),
			"dropped info log record count mismatch")
	})
}

// TestDeviceEvents verifies the log records emitted on Sysman device events.
func TestDeviceEvents(t *testing.T) {
	tc := newTestConfig(t)
	t.Cleanup(func() { tc.cleanup(t) })
	tc.setup(t)

	wantAttrs := map[string]string{
		"hw.id":            "12345678-0000-0000-0000-000000000000",
		"hw.name":          "gpu-1",
		"hw.model":         "Super 3000",
		"hw.serial_number": "SN-0001",
		"pci.bdf":          "0000:05:00.0",
		"pci.device_id":    "0bd5",
		"pci.vendor_id":    "1234",
	}

	tests := []struct {
		event    string
		severity string
	}{
		{event: "RAS_CORRECTABLE_ERRORS", severity: "Warn"},
		{event: "RAS_UNCORRECTABLE_ERRORS", severity: "Error"},
	}
	for _, tt := range tests {
		t.Run(tt.event, func(t *testing.T) {
			eventName := "com.intel.gpu." + tt.event
			records, err := newOtlpLogReader(tc).poll(matchEventName(eventName), 1, 60*time.Second)
			require.NoError(t, err, "error reading device event records")
			require.NotEmpty(t, records, "no %s event record found", eventName)

			rec := records[0]
			assert.Equal(t, []byte(tt.event), rec.Body, "device event record body mismatch")
			assert.Equal(t, tt.severity, rec.SeverityText, "device event record severity mismatch")
			assert.Equal(t, wantAttrs, rec.Attributes, "device event record attributes mismatch")
		})
	}
}
