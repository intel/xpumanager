//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package intelxpuinfo

import (
	"cmp"
	"maps"
	"slices"
	"strings"

	"go.opentelemetry.io/collector/pdata/pcommon"
	"go.opentelemetry.io/collector/pdata/pmetric"
	"go.uber.org/zap"

	pb "github.com/intel/xpumanager/xpumd/exporter/intelxpuinfo/api/deviceinfo/v1alpha2"
)

// Attribute names. Must be in sync with the intelxpu receiver.
const (
	hwIDAttribute              = "hw.id"
	hwParentAttribute          = "hw.parent"
	hwModelAttribute           = "hw.model"
	hwFirmwareVersionAttribute = "hw.firmware_version"
	hwMemoryLocationAttribute  = "hw.memory.location"
	hwMemoryTypeAttribute      = "hw.memory.type"
	pciBDFAttribute            = "pci.bdf"
	pciDeviceIDAttribute       = "pci.device_id"
	pciVendorIDAttribute       = "pci.vendor_id"
	subdeviceIDAttribute       = "com.intel.subdevice_id"
	vfIDAttribute              = "com.intel.vf_id"
)

// metricsTranslator translates OpenTelemetry metrics into the gRPC API format.
type metricsTranslator struct {
	logger *zap.SugaredLogger
	resp   map[string]*pb.DeviceHealth

	// helpers for quick'n'easy lookups
	health   map[string]healthStatuses
	memory   map[string][]*pb.MemoryInfo
	mappings []HwStatusMapping
	// healthMetrics are the metric names handled by the status mappings
	healthMetrics map[string]struct{}
}

type healthStatusKey struct {
	domain string
	state  string
}

// healthStatuses contains health status entries for a specific device
type healthStatuses map[healthStatusKey]*pb.HealthStatus

func newMetricsTranslator(logger *zap.SugaredLogger, cfg *Config) *metricsTranslator {
	if cfg == nil {
		cfg = &Config{}
	}
	return &metricsTranslator{
		logger:        logger,
		resp:          make(map[string]*pb.DeviceHealth),
		health:        make(map[string]healthStatuses),
		memory:        make(map[string][]*pb.MemoryInfo),
		mappings:      cfg.HwStatusMappings,
		healthMetrics: cfg.healthMetrics(),
	}
}

func (t *metricsTranslator) translate(md pmetric.Metrics) *pb.DeviceHealthResponse {
	rms := md.ResourceMetrics()
	for _, rm := range rms.All() {
		sms := rm.ScopeMetrics()
		for _, sm := range sms.All() {
			metrics := sm.Metrics()
			for _, metric := range metrics.All() {
				t.processMetric(metric)
			}
		}
	}

	t.fillHealthData()
	t.fillMemoryData()

	devices := make([]*pb.DeviceHealth, len(t.resp))

	// Sort for reproducibility
	for i, id := range slices.Sorted(maps.Keys(t.resp)) {
		devices[i] = t.resp[id]
	}
	return &pb.DeviceHealthResponse{
		Devices: devices,
	}
}

func (t *metricsTranslator) fillHealthData() {
	for id, health := range t.health {
		resp := t.resp[id]
		if resp == nil {
			t.logger.Errorw("no metadata for device, likely not a GPU, skipping...", hwIDAttribute, id)
			continue
		}

		// Sort for reproducibility
		for _, k := range slices.SortedFunc(maps.Keys(health), func(a, b healthStatusKey) int {
			return cmp.Or(cmp.Compare(a.domain, b.domain), cmp.Compare(a.state, b.state))
		}) {
			resp.Health = append(resp.Health, health[k])
		}
	}
}

func (t *metricsTranslator) fillMemoryData() {
	for id, memList := range t.memory {
		resp := t.resp[id]
		if resp == nil {
			t.logger.Errorw("no metadata for device, likely not a GPU, skipping...", hwIDAttribute, id)
			continue
		}

		// Sort for reproducibility (data is aggregated by type and subdevice ID)
		slices.SortFunc(memList, func(a, b *pb.MemoryInfo) int {
			return cmp.Or(
				cmp.Compare(a.Type, b.Type),
				cmp.Compare(a.SubdeviceId, b.SubdeviceId),
			)
		})

		resp.Info.Memory = memList
	}
}

func (t *metricsTranslator) processMetric(metric pmetric.Metric) {
	var dps pmetric.NumberDataPointSlice

	switch metric.Type() {
	case pmetric.MetricTypeGauge:
		dps = metric.Gauge().DataPoints()
	case pmetric.MetricTypeSum:
		dps = metric.Sum().DataPoints()
	default:
		return
	}

	name := metric.Name()
	switch name {
	case "hw.gpu.info":
		t.updateMetadata(name, dps)
	case "hw.memory.size":
		t.updateMemoryInfo(name, dps)
	}

	// Any metric, including the ones above, can be a status mapping source
	if _, ok := t.healthMetrics[name]; ok {
		t.updateHealthStatus(name, dps)
	}
}

func (t *metricsTranslator) updateMetadata(metricName string, dps pmetric.NumberDataPointSlice) {
	for _, dp := range dps.All() {
		attrs := dp.Attributes()

		hwIDVal, _ := attrs.Get(hwIDAttribute)
		id := hwIDVal.Str()
		if id == "" {
			// Missing hardware ID
			t.logger.Errorw("missing or empty hw.id attribute", "metric", metricName, "attributes", attrs.AsRaw())
			continue
		}

		resp := t.resp[id]
		if resp == nil {
			resp = &pb.DeviceHealth{
				Info: &pb.DeviceInformation{},
			}
			t.resp[id] = resp
		}

		modelVal, _ := attrs.Get(hwModelAttribute)

		resp.Info.Uuid = id
		resp.Info.Model = modelVal.Str()

		pciDeviceIDVal, _ := attrs.Get(pciDeviceIDAttribute)
		pciVendorIDVal, _ := attrs.Get(pciVendorIDAttribute)
		pciBDFVal, _ := attrs.Get(pciBDFAttribute)

		resp.Info.Pci = &pb.PciInfo{
			Bdf:      pciBDFVal.Str(),
			DeviceId: pciDeviceIDVal.Str(),
			VendorId: pciVendorIDVal.Str(),
		}

		fwVersionVal, _ := attrs.Get(hwFirmwareVersionAttribute)
		resp.Info.Firmwares = t.parseFirmwares(fwVersionVal.Str())
	}
}

func (t *metricsTranslator) parseFirmwares(fwVersionStr string) []*pb.FirmwareInfo {
	var firmwares []*pb.FirmwareInfo
	for fwEntry := range strings.SplitSeq(fwVersionStr, ",") {
		if fwEntry == "" {
			continue
		}
		fwParts := strings.SplitN(fwEntry, ":", 4)
		if len(fwParts) != 4 {
			t.logger.Errorw("unexpected firmware version format", "fwVersionStr", fwVersionStr)
			continue
		}
		firmwares = append(firmwares, &pb.FirmwareInfo{
			Name:        fwParts[1],
			SubdeviceId: fwParts[2],
			Version:     fwParts[3],
		})
	}
	return firmwares
}

// getParentID returns hw.parent if available, otherwise it fallbacks to hw.id
func (t *metricsTranslator) getParentID(metricName string, attrs pcommon.Map) string {
	hwParentVal, _ := attrs.Get(hwParentAttribute)
	id := hwParentVal.Str()

	if id == "" {
		// Missing or empty hw.parent -> fallback to hw.id
		hwIDVal, _ := attrs.Get(hwIDAttribute)
		id = hwIDVal.Str()
		if id == "" {
			// Missing hardware ID
			t.logger.Errorw("missing or empty hw.parent & hw.id attributes", "metric", metricName, "attributes", attrs.AsRaw())
		}
	}
	return id
}

func (t *metricsTranslator) updateHealthStatus(metricName string, dps pmetric.NumberDataPointSlice) {
	for _, dp := range dps.All() {
		attrs := dp.Attributes()

		if dp.ValueType() != pmetric.NumberDataPointValueTypeInt {
			// Value should be integer
			t.logger.Errorw("unexpected data point value type for health status metric", "valueType", dp.ValueType(), "metric", metricName, "attributes", attrs.AsRaw())
			continue
		}
		if dp.IntValue() == 0 {
			// This state is not active
			continue
		}

		id := t.getParentID(metricName, attrs)
		if id == "" {
			continue
		}

		health := t.health[id]
		if health == nil {
			health = make(healthStatuses)
			t.health[id] = health
		}

		t.updateDeviceHealthStatus(health, metricName, attrs, t.mappings)
	}
}

func (t *metricsTranslator) updateDeviceHealthStatus(statuses healthStatuses, metricName string, attrs pcommon.Map, mappings []HwStatusMapping) {
	m, ok := matchHwStatusMapping(mappings, metricName, attrs)
	if !ok {
		return
	}

	healthDomain, err := m.healthDomainFor(attrs)
	if err != nil {
		t.logger.Debug("failed to determine health domain, skipping health status",
			"metric", metricName, "attributes", attrs.AsRaw(),
			"health_domain_template", m.HealthDomain, "error", err)
		return
	}

	// A missing attribute gives an empty state, matched only by "*"
	stateVal, _ := attrs.Get(m.stateAttribute())
	state := stateVal.Str()
	sm, ok := m.healthStatusFor(state)
	if !ok {
		return
	}

	reason := sm.Reason
	if reason == "" {
		reason = state
	}

	key := healthStatusKey{domain: healthDomain}
	if m.ShowAllStates {
		key.state = state
	}

	if status, exists := statuses[key]; !exists {
		statuses[key] = &pb.HealthStatus{
			Name:     healthDomain,
			Severity: sm.severityLevel,
			Reason:   reason,
			Message:  sm.Message,
		}
	} else if sm.severityLevel > status.Severity {
		// Pick the worst severity level if multiple statuses exist for the same domain
		statuses[key].Severity = sm.severityLevel
		statuses[key].Reason = reason
		statuses[key].Message = sm.Message
	}
}

// matchHwStatusMapping returns the first mapping for metricName whose
// filters match attrs.
func matchHwStatusMapping(mappings []HwStatusMapping, metricName string, attrs pcommon.Map) (*HwStatusMapping, bool) {
	for i := range mappings {
		if mappings[i].metricName() != metricName {
			continue
		}
		if mappings[i].Filters.Match(attrs) {
			return &mappings[i], true
		}
	}
	return nil, false
}

func (t *metricsTranslator) updateMemoryInfo(metricName string, dps pmetric.NumberDataPointSlice) {
	for _, dp := range dps.All() {
		attrs := dp.Attributes()

		// Filter for on-device memory only
		memLocationVal, _ := attrs.Get(hwMemoryLocationAttribute)
		if memLocationVal.Str() != "device" {
			continue
		}

		// VF memory is a quota of the PF memory
		if vfIDVal, _ := attrs.Get(vfIDAttribute); vfIDVal.Str() != "" {
			continue
		}

		id := t.getParentID(metricName, attrs)
		if id == "" {
			continue
		}

		var size int64
		switch dp.ValueType() {
		case pmetric.NumberDataPointValueTypeInt:
			size = dp.IntValue()
		case pmetric.NumberDataPointValueTypeDouble:
			size = int64(dp.DoubleValue())
		default:
			t.logger.Errorw("unexpected data point value type for memory size metric", "valueType", dp.ValueType(), "metric", metricName, "attributes", attrs.AsRaw())
			continue
		}

		if size < 0 {
			t.logger.Warnw("negative memory size value, skipped", "value", size, "metric", metricName, "attributes", attrs.AsRaw())
			continue
		}

		memTypeVal, _ := attrs.Get(hwMemoryTypeAttribute)
		subdeviceIdVal, _ := attrs.Get(subdeviceIDAttribute)

		t.aggregateMemoryInfo(id, memTypeVal.Str(), subdeviceIdVal.Str(), uint64(size))
	}
}

func (t *metricsTranslator) aggregateMemoryInfo(deviceID, memType, subdeviceId string, size uint64) {
	memList := t.memory[deviceID]

	// Find existing entry with matching type and subdevice_id
	for _, mem := range memList {
		if mem.Type == memType && mem.SubdeviceId == subdeviceId {
			mem.Size += size
			return
		}
	}

	// Create new entry
	t.memory[deviceID] = append(memList, &pb.MemoryInfo{
		Type:        memType,
		SubdeviceId: subdeviceId,
		Size:        size,
	})
}
