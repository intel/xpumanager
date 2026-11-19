//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package intelxpuinfo

import (
	"maps"
	"slices"
	"testing"

	"github.com/google/go-cmp/cmp"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"go.opentelemetry.io/collector/confmap"
	"go.opentelemetry.io/collector/pdata/pmetric"
	"go.uber.org/zap"
	"google.golang.org/protobuf/testing/protocmp"

	"github.com/intel/xpumanager/xpumd/common"
	pb "github.com/intel/xpumanager/xpumd/exporter/intelxpuinfo/api/deviceinfo/v1alpha2"
)

func TestParseFirmwares(t *testing.T) {
	tests := []struct {
		name     string
		input    string
		expected []*pb.FirmwareInfo
	}{
		{
			name:  "single firmware entry",
			input: "0:foo::1.2.3",
			expected: []*pb.FirmwareInfo{
				{Name: "foo", SubdeviceId: "", Version: "1.2.3"},
			},
		},
		{
			name:  "multiple firmware entries",
			input: "0:foo::1.2.3,1:bar:1:4.5.6,2:baz:2:7.8.9",
			expected: []*pb.FirmwareInfo{
				{Name: "foo", SubdeviceId: "", Version: "1.2.3"},
				{Name: "bar", SubdeviceId: "1", Version: "4.5.6"},
				{Name: "baz", SubdeviceId: "2", Version: "7.8.9"},
			},
		},
		{
			name:     "empty string",
			input:    "",
			expected: nil,
		},
		{
			name:     "invalid format - missing fields",
			input:    "0:foo",
			expected: nil,
		},
		{
			name:  "mixed valid and invalid entries",
			input: "0:foo:0:1.2.3,invalid,2:bar:2:4.5.6",
			expected: []*pb.FirmwareInfo{
				{Name: "foo", SubdeviceId: "0", Version: "1.2.3"},
				{Name: "bar", SubdeviceId: "2", Version: "4.5.6"},
			},
		},
		{
			name:  "version with colons",
			input: "0:foo:0:1.2.3:extra:data",
			expected: []*pb.FirmwareInfo{
				{Name: "foo", SubdeviceId: "0", Version: "1.2.3:extra:data"},
			},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			translator := newMetricsTranslator(zap.NewNop().Sugar(), nil)

			result := translator.parseFirmwares(tt.input)

			require.Len(t, result, len(tt.expected))
			for i, expected := range tt.expected {
				assert.Equal(t, expected.Name, result[i].Name)
				assert.Equal(t, expected.SubdeviceId, result[i].SubdeviceId)
				assert.Equal(t, expected.Version, result[i].Version)
			}
		})
	}
}

func TestTranslate(t *testing.T) {
	md := pmetric.NewMetrics()
	metrics := md.ResourceMetrics().AppendEmpty().ScopeMetrics().AppendEmpty().Metrics()

	info := metrics.AppendEmpty()
	info.SetName("hw.gpu.info")
	infoDPs := info.SetEmptyGauge().DataPoints()

	infoDP := infoDPs.AppendEmpty()
	infoDP.SetIntValue(1)
	infoDP.Attributes().PutStr("hw.id", "gpu0")
	infoDP.Attributes().PutStr("hw.model", "ACME 1000")
	infoDP.Attributes().PutStr("pci.bdf", "0000:3a:00.0")
	infoDP.Attributes().PutStr("pci.device_id", "0x0bd5")
	infoDP.Attributes().PutStr("pci.vendor_id", "0x8086")
	infoDP.Attributes().PutStr("hw.firmware_version", "0:gfx::1.2.3")

	// A data point without hw.id cannot be attributed to a device.
	orphanDP := infoDPs.AppendEmpty()
	orphanDP.SetIntValue(1)
	orphanDP.Attributes().PutStr("hw.model", "no identifier")

	// Two memory modules, appended in reverse order to exercise the sorting.
	mem := metrics.AppendEmpty()
	mem.SetName("hw.memory.size")
	memDPs := mem.SetEmptySum().DataPoints()
	for i, subdeviceID := range []string{"1", "0"} {
		dp := memDPs.AppendEmpty()
		dp.SetIntValue(1000 + int64(i))
		dp.Attributes().PutStr("hw.parent", "gpu0")
		dp.Attributes().PutStr("hw.memory.location", "device")
		dp.Attributes().PutStr("hw.memory.type", "hbm")
		dp.Attributes().PutStr("com.intel.subdevice_id", subdeviceID)
	}

	// Metric types other than gauge and sum are skipped (but don't cause panic/errors)
	histogram := metrics.AppendEmpty()
	histogram.SetName("hw.gpu.info")
	histogram.SetEmptyHistogram().DataPoints().AppendEmpty()

	translator := newMetricsTranslator(zap.NewNop().Sugar(), nil)

	resp := translator.translate(md)

	require.Len(t, resp.Devices, 1)
	got := resp.Devices[0].Info

	want := &pb.DeviceInformation{
		Uuid:  "gpu0",
		Model: "ACME 1000",
		Pci: &pb.PciInfo{
			Bdf:      "0000:3a:00.0",
			DeviceId: "0x0bd5",
			VendorId: "0x8086",
		},
		Firmwares: []*pb.FirmwareInfo{
			{Name: "gfx", Version: "1.2.3"},
		},
		Memory: []*pb.MemoryInfo{
			{Type: "hbm", SubdeviceId: "0", Size: 1001},
			{Type: "hbm", SubdeviceId: "1", Size: 1000},
		},
	}

	if diff := cmp.Diff(want, got, protocmp.Transform()); diff != "" {
		t.Errorf("unexpected device info (-want +got):\n%s", diff)
	}
}

// TestTranslateHealthStatus checks that the metrics referenced by the mappings
// are routed to the health status handling, also ones handled otherwise.
func TestTranslateHealthStatus(t *testing.T) {
	cfg := defaultConfig().(*Config)
	cfg.HwStatusMappings = []HwStatusMapping{
		{
			Metric:         "hw.frequency.throttle_status",
			StateAttribute: "com.intel.speed.throttle_reason",
			HealthDomain:   "gpu.throttle",
			StateMapping: map[string]HwStateMapping{
				"thermal_limit": {Severity: "critical"},
			},
		},
		{
			Metric:         "hw.memory.size",
			StateAttribute: "hw.memory.type",
			HealthDomain:   "memory",
			StateMapping: map[string]HwStateMapping{
				"*": {Severity: "ok"},
			},
		},
		{
			HealthDomain: "{{ .hw_type }}",
			StateMapping: map[string]HwStateMapping{
				"*": {Severity: "warning"},
			},
		},
	}
	require.NoError(t, confmap.Validate(cfg))

	md := pmetric.NewMetrics()
	metrics := md.ResourceMetrics().AppendEmpty().ScopeMetrics().AppendEmpty().Metrics()

	info := metrics.AppendEmpty()
	info.SetName("hw.gpu.info")
	infoDP := info.SetEmptyGauge().DataPoints().AppendEmpty()
	infoDP.SetIntValue(1)
	infoDP.Attributes().PutStr("hw.id", "gpu0")

	addStatusMetric := func(name string, attrs map[string]string) {
		m := metrics.AppendEmpty()
		m.SetName(name)
		dp := m.SetEmptyGauge().DataPoints().AppendEmpty()
		dp.SetIntValue(1)
		dp.Attributes().PutStr("hw.parent", "gpu0")
		for k, v := range attrs {
			dp.Attributes().PutStr(k, v)
		}
	}
	addStatusMetric("hw.status", map[string]string{"hw.type": "gpu", "hw.state": "degraded"})
	addStatusMetric("hw.frequency.throttle_status", map[string]string{"com.intel.speed.throttle_reason": "thermal_limit"})
	addStatusMetric("hw.memory.size", map[string]string{"hw.memory.type": "hbm", "hw.memory.location": "device"})
	// Not referenced by any mapping
	addStatusMetric("hw.other.status", nil)

	translator := newMetricsTranslator(zap.NewNop().Sugar(), cfg)

	resp := translator.translate(md)

	require.Len(t, resp.Devices, 1)
	want := []*pb.HealthStatus{
		{Name: "gpu", Severity: pb.SeverityLevel_SEVERITY_LEVEL_WARNING, Reason: "degraded"},
		{Name: "gpu.throttle", Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL, Reason: "thermal_limit"},
		{Name: "memory", Severity: pb.SeverityLevel_SEVERITY_LEVEL_OK, Reason: "hbm"},
	}
	if diff := cmp.Diff(want, resp.Devices[0].Health, protocmp.Transform()); diff != "" {
		t.Errorf("unexpected health statuses (-want +got):\n%s", diff)
	}
	// Memory info is still collected
	assert.Len(t, resp.Devices[0].Info.Memory, 1)
}

func TestTranslateWithoutDeviceMetadata(t *testing.T) {
	translator := newMetricsTranslator(zap.NewNop().Sugar(), nil)
	translator.health["gpu0"] = healthStatuses{
		{domain: "gpu.health"}: {Name: "gpu.health"},
	}
	translator.memory["gpu0"] = []*pb.MemoryInfo{{Type: "hbm", Size: 8e9}}

	resp := translator.translate(pmetric.NewMetrics())

	assert.Empty(t, resp.Devices)
}

func TestUpdateHealthStatus(t *testing.T) {
	const throttleMetric = "hw.frequency.throttle_status"

	addStateDP := func(dps pmetric.NumberDataPointSlice, hwParent string, active bool, attrs map[string]string) {
		dp := dps.AppendEmpty()
		if active {
			dp.SetIntValue(1)
		} else {
			dp.SetIntValue(0)
		}
		dp.Attributes().PutStr("hw.parent", hwParent)
		for k, v := range attrs {
			dp.Attributes().PutStr(k, v)
		}
	}
	addStatusDP := func(dps pmetric.NumberDataPointSlice, hwParent, hwState string, active bool) {
		addStateDP(dps, hwParent, active, map[string]string{"hw.state": hwState})
	}

	makeStateMapping := func(state, severity string) HwStateMapping {
		return HwStateMapping{
			Severity:      severity,
			severityLevel: severityNames[severity],
		}
	}

	makeStatusMapping := func(domain string, showAllStates bool, stateMapping map[string]HwStateMapping) HwStatusMapping {
		return HwStatusMapping{
			HealthDomain:     domain,
			healthDomainTmpl: mustParseTemplate(domain),
			ShowAllStates:    showAllStates,
			StateMapping:     stateMapping,
		}
	}

	tests := []struct {
		name           string
		statusMappings []HwStatusMapping
		// dataPoints adds data points, by metric name
		dataPoints   map[string]func(pmetric.NumberDataPointSlice)
		wantStatuses map[string]healthStatuses
	}{
		{
			name: "zero data points",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {},
			},
			wantStatuses: nil,
		},
		{
			name: "no mapping matches hw.state",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "unknown_state", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {},
			},
		},
		{
			name: "multiple active states collapsed to worst severity",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
					"failed":   makeStateMapping("failed", "critical"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
					addStatusDP(dps, "gpu0", "failed", true)
					addStatusDP(dps, "gpu0", "degraded", false) // inactive, should be skipped
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.health"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL,
						Reason:   "failed"},
				},
			},
		},
		{
			name: "unknown overrides ok",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"ok":      makeStateMapping("ok", "ok"),
					"unknown": makeStateMapping("unknown", "unknown"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "ok", true)
					addStatusDP(dps, "gpu0", "unknown", true)
					addStatusDP(dps, "gpu1", "unknown", true)
					addStatusDP(dps, "gpu1", "ok", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.health"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_UNKNOWN,
						Reason:   "unknown"},
				},
				"gpu1": {
					{domain: "gpu.health"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_UNKNOWN,
						Reason:   "unknown"},
				},
			},
		},
		{
			name: "inactive states are ignored",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
					"failed":   makeStateMapping("failed", "critical"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
					addStatusDP(dps, "gpu0", "failed", false) // inactive, should be skipped
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.health"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_WARNING,
						Reason:   "degraded"},
				},
			},
		},
		{
			name: "show_all_states: multiple active states",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", true, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
					"failed":   makeStateMapping("failed", "critical"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
					addStatusDP(dps, "gpu0", "failed", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.health", state: "degraded"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_WARNING,
						Reason:   "degraded"},
					{domain: "gpu.health", state: "failed"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL,
						Reason:   "failed"},
				},
			},
		},
		{
			name: "show_all_states: single active state",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", true, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
					"failed":   makeStateMapping("failed", "critical"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "failed", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.health", state: "failed"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL,
						Reason:   "failed"},
				},
			},
		},
		{
			name: "non-integer data point value",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					dp := dps.AppendEmpty()
					dp.SetDoubleValue(1)
					dp.Attributes().PutStr("hw.parent", "gpu0")
					dp.Attributes().PutStr("hw.state", "degraded")
				},
			},
			wantStatuses: nil,
		},
		{
			name: "missing hw.parent and hw.id",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "", "degraded", true)
				},
			},
			wantStatuses: nil,
		},
		{
			name: "no mapping matches the attributes",
			statusMappings: []HwStatusMapping{
				{
					Filters:          common.AttributeFilterList{{Key: "hw.type", Values: []string{"cpu"}}},
					HealthDomain:     "cpu.health",
					healthDomainTmpl: mustParseTemplate("cpu.health"),
					StateMapping: map[string]HwStateMapping{
						"degraded": makeStateMapping("degraded", "warning"),
					},
				},
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {},
			},
		},
		{
			// The template refers to a non-existent attribute, so it renders empty and the status is skipped
			name: "health domain cannot be determined",
			statusMappings: []HwStatusMapping{
				makeStatusMapping("{{.hw_type}}", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {},
			},
		},
		{
			// The hw.status mapping is a catch-all, which must not pick up throttleMetric
			name: "metric mapping ignores hw.status data points and vice versa",
			statusMappings: []HwStatusMapping{
				{
					Metric:       throttleMetric,
					HealthDomain: "gpu.throttle",
					StateMapping: map[string]HwStateMapping{
						"degraded": makeStateMapping("degraded", "critical"),
					},
				},
				makeStatusMapping("gpu.health", false, map[string]HwStateMapping{
					"degraded": makeStateMapping("degraded", "warning"),
				}),
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				"hw.status": func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
				},
				throttleMetric: func(dps pmetric.NumberDataPointSlice) {
					addStatusDP(dps, "gpu0", "degraded", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.throttle"}: {
						Name:     "gpu.throttle",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL,
						Reason:   "degraded"},
					{domain: "gpu.health"}: {
						Name:     "gpu.health",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_WARNING,
						Reason:   "degraded"},
				},
			},
		},
		{
			name: "state_attribute: state, default reason and show_all_states key",
			statusMappings: []HwStatusMapping{
				{
					Metric:         throttleMetric,
					StateAttribute: "com.intel.speed.throttle_reason",
					HealthDomain:   "throttle.{{ .hw_frequency_domain }}",
					ShowAllStates:  true,
					StateMapping: map[string]HwStateMapping{
						"ave_pwr_cap":   makeStateMapping("ave_pwr_cap", "warning"),
						"thermal_limit": makeStateMapping("thermal_limit", "critical"),
					},
				},
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				throttleMetric: func(dps pmetric.NumberDataPointSlice) {
					addStateDP(dps, "gpu0", true, map[string]string{
						"com.intel.speed.throttle_reason": "ave_pwr_cap",
						"hw.frequency.domain":             "gpu",
					})
					addStateDP(dps, "gpu0", true, map[string]string{
						"com.intel.speed.throttle_reason": "thermal_limit",
						"hw.frequency.domain":             "gpu",
					})
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "throttle.gpu", state: "ave_pwr_cap"}: {
						Name:     "throttle.gpu",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_WARNING,
						Reason:   "ave_pwr_cap"},
					{domain: "throttle.gpu", state: "thermal_limit"}: {
						Name:     "throttle.gpu",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_CRITICAL,
						Reason:   "thermal_limit"},
				},
			},
		},
		{
			name: "missing state attribute matched only by catch-all wildcard",
			statusMappings: []HwStatusMapping{
				{
					Metric:         throttleMetric,
					StateAttribute: "com.intel.speed.throttle_reason",
					HealthDomain:   "gpu.throttle",
					StateMapping: map[string]HwStateMapping{
						"ave_pwr_cap": makeStateMapping("ave_pwr_cap", "warning"),
						"*":           {Severity: "unknown", Reason: "missing"},
					},
				},
			},
			dataPoints: map[string]func(pmetric.NumberDataPointSlice){
				throttleMetric: func(dps pmetric.NumberDataPointSlice) {
					// hw.state is not the state attribute here
					addStatusDP(dps, "gpu0", "ave_pwr_cap", true)
				},
			},
			wantStatuses: map[string]healthStatuses{
				"gpu0": {
					{domain: "gpu.throttle"}: {
						Name:     "gpu.throttle",
						Severity: pb.SeverityLevel_SEVERITY_LEVEL_UNKNOWN,
						Reason:   "missing"},
				},
			},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			// Compile derived fields
			for i := range tt.statusMappings {
				require.NoError(t, tt.statusMappings[i].Validate())
			}
			translator := newMetricsTranslator(zap.NewNop().Sugar(), nil)
			translator.mappings = tt.statusMappings

			for _, name := range slices.Sorted(maps.Keys(tt.dataPoints)) {
				dps := pmetric.NewNumberDataPointSlice()
				tt.dataPoints[name](dps)
				translator.updateHealthStatus(name, dps)
			}

			require.Len(t, translator.health, len(tt.wantStatuses))
			for devID, wantDevStatuses := range tt.wantStatuses {
				gotDevStatuses := translator.health[devID]
				require.Len(t, gotDevStatuses, len(wantDevStatuses), "unexpected number of health entries for device %q", devID)
				for key, wantStatus := range wantDevStatuses {
					gotStatus := gotDevStatuses[key]
					require.NotNil(t, gotStatus, "expected health status for key %q not found", key)
					if diff := cmp.Diff(wantStatus, gotStatus, protocmp.Transform()); diff != "" {
						t.Errorf("unexpected health status for %q (-want +got):\n%s", key, diff)
					}
				}
			}
		})
	}
}

func TestUpdateMemoryInfo(t *testing.T) {
	addDataPoint := func(dps pmetric.NumberDataPointSlice, hwParent, memType, memLocation, subdeviceID string, size int64) {
		dp := dps.AppendEmpty()
		dp.SetIntValue(size)
		dp.Attributes().PutStr("hw.parent", hwParent)
		dp.Attributes().PutStr("hw.memory.type", memType)
		dp.Attributes().PutStr("hw.memory.location", memLocation)
		if subdeviceID != "" {
			dp.Attributes().PutStr("com.intel.subdevice_id", subdeviceID)
		}
	}

	tests := []struct {
		name     string
		setup    func(pmetric.NumberDataPointSlice)
		expected map[string][]*pb.MemoryInfo
	}{
		{
			name: "single memory module",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "", 8e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
				},
			},
		},
		{
			name: "receiver attributes keep tiles separate",
			setup: func(dps pmetric.NumberDataPointSlice) {
				for _, subdeviceID := range []string{"0", "1"} {
					dp := dps.AppendEmpty()
					dp.SetIntValue(1024)
					dp.Attributes().PutStr("hw.id", "gpu0")
					dp.Attributes().PutStr("hw.memory.type", "hbm")
					dp.Attributes().PutStr("hw.memory.location", "device")
					dp.Attributes().PutStr("com.intel.subdevice_id", subdeviceID)
				}
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 1024},
					{Type: "hbm", SubdeviceId: "1", Size: 1024},
				},
			},
		},
		{
			name: "multiple memory modules same type",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 4e9)
				addDataPoint(dps, "gpu0", "hbm", "device", "1", 4e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 4e9},
					{Type: "hbm", SubdeviceId: "1", Size: 4e9},
				},
			},
		},
		{
			name: "aggregation by type and subdevice",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 2e9)
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 2e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 4e9},
				},
			},
		},
		{
			name: "filter non-device memory",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "", 8e9)
				addDataPoint(dps, "gpu0", "ddr", "host", "", 16e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
				},
			},
		},
		{
			name: "multiple memory types",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "", 8e9)
				addDataPoint(dps, "gpu0", "sram", "device", "", 1e6)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
					{Type: "sram", SubdeviceId: "", Size: 1e6},
				},
			},
		},
		{
			name: "multiple devices",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 4e9)
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 4e9)
				addDataPoint(dps, "gpu1", "hbm", "device", "", 16e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 8e9},
				},
				"gpu1": {
					{Type: "hbm", SubdeviceId: "", Size: 16e9},
				},
			},
		},
		{
			name: "missing hw.parent attribute",
			setup: func(dps pmetric.NumberDataPointSlice) {
				// Valid metric
				addDataPoint(dps, "gpu0", "hbm", "device", "", 8e9)
				// Missing hw.parent attribute
				addDataPoint(dps, "", "hbm", "device", "", 4e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
				},
			},
		},
		{
			name: "VF memory should be skipped",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "", 8e9)
				addDataPoint(dps, "gpu0", "", "device", "", 2e9)
				dps.At(1).Attributes().PutStr("com.intel.vf_id", "1")
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
				},
			},
		},
		{
			name: "double value type",
			setup: func(dps pmetric.NumberDataPointSlice) {
				// Add double value
				dp := dps.AppendEmpty()
				dp.SetDoubleValue(8e9)
				dp.Attributes().PutStr("hw.parent", "gpu0")
				dp.Attributes().PutStr("hw.memory.type", "hbm")
				dp.Attributes().PutStr("hw.memory.location", "device")
				// Mix with int value
				addDataPoint(dps, "gpu0", "hbm", "device", "1", 4e9)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "", Size: 8e9},
					{Type: "hbm", SubdeviceId: "1", Size: 4e9},
				},
			},
		},
		{
			name: "negative size should be skipped",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 10)
				addDataPoint(dps, "gpu0", "hbm", "device", "1", -1)
				addDataPoint(dps, "gpu0", "sram", "device", "1", 20)
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 10},
					{Type: "sram", SubdeviceId: "1", Size: 20},
				},
			},
		},
		{
			name: "data point without a value should be skipped",
			setup: func(dps pmetric.NumberDataPointSlice) {
				addDataPoint(dps, "gpu0", "hbm", "device", "0", 10)
				// No value set at all, i.e. an "empty" value type.
				dp := dps.AppendEmpty()
				dp.Attributes().PutStr("hw.parent", "gpu0")
				dp.Attributes().PutStr("hw.memory.type", "hbm")
				dp.Attributes().PutStr("hw.memory.location", "device")
			},
			expected: map[string][]*pb.MemoryInfo{
				"gpu0": {
					{Type: "hbm", SubdeviceId: "0", Size: 10},
				},
			},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			translator := newMetricsTranslator(zap.NewNop().Sugar(), nil)

			dps := pmetric.NewNumberDataPointSlice()
			tt.setup(dps)

			translator.updateMemoryInfo("hw.memory.size", dps)

			require.Equal(t, len(tt.expected), len(translator.memory))
			for deviceID, expectedMemList := range tt.expected {
				actualMemList, exists := translator.memory[deviceID]
				require.True(t, exists, "device %s not found in memory map", deviceID)
				require.Len(t, actualMemList, len(expectedMemList))

				for i, expected := range expectedMemList {
					actual := actualMemList[i]
					if diff := cmp.Diff(expected, actual, protocmp.Transform()); diff != "" {
						t.Errorf("memory info mismatch at index %d (-want +got):\n%s", i, diff)
					}
				}
			}
		})
	}
}
