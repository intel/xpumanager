//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package sysman

import (
	"fmt"
	"strconv"
	"strings"

	"go.opentelemetry.io/collector/pdata/pcommon"
	"go.uber.org/zap"

	l0sysman "github.com/intel/level-zero-go/sysman"
	l0sysmanexp "github.com/intel/level-zero-go/sysman/exp"
	"github.com/intel/xpumanager/xpumd/receiver/intelxpu/sysman/internal/metadata"
)

func init() {
	registerSubsystem("vf", enumVFs,
		onScrape((*vf).scrapeInfo, func(c *metadata.MetricsConfig) bool { return c.HwGpuVfInfo.Enabled }),
		onScrape((*vf).scrapeEngine, func(c *metadata.MetricsConfig) bool {
			return c.HwGpuUtilization.Enabled
		}).withInit((*vf).initEngine),
		onScrape((*vf).scrapeMemorySize, func(c *metadata.MetricsConfig) bool {
			return c.HwMemorySize.Enabled
		}),
		onScrape((*vf).scrapeMemory, func(c *metadata.MetricsConfig) bool {
			return c.HwMemoryUsage.Enabled || c.HwMemoryUtilization.Enabled
		}),
	)
}

// vfDeviceMemLocation is the hw.memory.location of the VF device memory quota.
// NOTE: the spec is ambiguous, but based on its name, VfDeviceMemSize is
// treated as the quota of the MEM_LOC_DEVICE memories.
var vfDeviceMemLocation = strings.ToLower(l0sysman.MEM_LOC_DEVICE.String())

// vf is an SR-IOV virtual function of a device, queried through its PF.
// Its metrics have the PF hw.id and the VF pci.bdf.
type vf struct {
	*l0sysmanexp.VirtualFunction
	logger     *zap.SugaredLogger
	attributes vfAttributes
	// infoName is the hw.name of the VF info metric
	infoName string
	// quotaName is the hw.name of the device memory quota
	quotaName    string
	constMetrics vfConstMetrics
	state        vfState
}

// vfConstMetrics holds VF metric values that are determined once and do not change afterwards.
type vfConstMetrics struct {
	// memSize is the VF device memory quota, zero if unknown
	memSize int64
}

type vfState struct {
	// engine counters of the previous scrape, in API order
	engines []l0sysmanexp.VfUtilEngineExp2
}

type vfAttributes struct {
	HwID   string `json:"hw.id"`
	PciBDF string `json:"pci.bdf"`
	VfID   string `json:"com.intel.vf_id"`
}

func enumVFs(d *device) []*vf {
	vfs, err := l0sysmanexp.NewDevice(d.Device).EnumEnabledVFExp()
	if err != nil {
		d.logger.Infow("Sysman VF enumeration failed: no VF metrics available", zap.Error(err), "device", d.attributes.HwName)
		return nil
	}
	instances := make([]*vf, 0, len(vfs))
	for i, v := range vfs {
		inst, err := newVF(v, d)
		if err != nil {
			d.logger.Errorw("Failed to create Sysman VF", "index", i+1, zap.Error(err))
			continue
		}
		instances = append(instances, inst)
	}

	d.logger.Infow("Sysman VFs", "created", len(instances), "enumerated", len(vfs))
	return instances
}

func newVF(api *l0sysmanexp.VirtualFunction, d *device) (*vf, error) {
	caps, err := api.GetCapabilitiesExp()
	if err != nil {
		return nil, fmt.Errorf("VF GetCapabilitiesExp() failed: %w", err)
	}
	id := strconv.FormatUint(uint64(caps.VfID), 10)
	return &vf{
		VirtualFunction: api,
		logger:          d.logger,
		attributes: vfAttributes{
			HwID:   d.attributes.HwID,
			PciBDF: pciBDF(caps.Address),
			VfID:   id,
		},
		infoName:     d.attributes.HwName + "-vf-" + id,
		quotaName:    "vf-" + id + "-mem-" + vfDeviceMemLocation,
		constMetrics: vfConstMetrics{memSize: int64(caps.VfDeviceMemSize)},
	}, nil
}

func (v *vf) namePrefix() string {
	return "vf-" + v.attributes.VfID
}

func (v *vf) scrapeInfo(mb *metadata.MetricsBuilder, ts pcommon.Timestamp) bool {
	mb.RecordHwGpuVfInfoDataPoint(ts, 1,
		v.attributes.HwID,
		v.infoName,
		v.attributes.PciBDF,
		v.attributes.VfID,
	)
	return true
}

// initEngine reads the initial counter values.
func (v *vf) initEngine() bool {
	engines, err := v.GetEngineUtilizationExp()
	if err != nil {
		v.logger.Infow("VF GetEngineUtilizationExp() failed: no VF engine metrics available", zap.Error(err), "attributes", v.attributes)
		return false
	}
	v.state.engines = engines
	return true
}

func (v *vf) scrapeEngine(mb *metadata.MetricsBuilder, ts pcommon.Timestamp) bool {
	engines, err := v.GetEngineUtilizationExp()
	if err != nil {
		v.logger.Errorw("VF GetEngineUtilizationExp() failed: VF engine metrics disabled", zap.Error(err), "attributes", v.attributes)
		return false
	}
	prev := v.state.engines
	v.state.engines = engines
	if len(prev) != len(engines) {
		v.logger.Debugw("VF engine count changed, samples skipped", "prev", len(prev), "cur", len(engines), "attributes", v.attributes)
		return true
	}

	for i, cur := range engines {
		if cur.VfEngineType != prev[i].VfEngineType {
			v.logger.Debugw("VF engine type changed, sample skipped", "index", i, "attributes", v.attributes)
			continue
		}
		// skip samples where either counter goes backwards
		sampleDiff, okS := u64CounterDiff(prev[i].SamplingCounterValue, cur.SamplingCounterValue)
		actDiff, okA := u64CounterDiff(prev[i].ActiveCounterValue, cur.ActiveCounterValue)
		if !okS || !okA {
			v.logger.Debugw("Invalid VF engine counter / activity value, sample skipped",
				"prev", prev[i], "cur", cur, "attributes", v.attributes)
			continue
		}
		if sampleDiff == 0 {
			continue
		}

		// NOTE: engine index (for hw.name) is the API order, assumed stable
		task := hwTypeString(cur.VfEngineType.String())
		mb.RecordHwGpuUtilizationDataPoint(ts, float64(actDiff)/float64(sampleDiff),
			v.attributes.HwID,
			fmt.Sprintf("%s-engine-%d-%s", v.namePrefix(), i+1, task),
			v.attributes.PciBDF,
			"", // no subdevice info for VFs
			v.attributes.VfID,
			task,
		)
	}
	return true
}

// scrapeMemorySize reports the VF device memory quota.
func (v *vf) scrapeMemorySize(mb *metadata.MetricsBuilder, ts pcommon.Timestamp) bool {
	if v.constMetrics.memSize == 0 {
		v.logger.Infow("No VF device memory quota: VF memory size metric unavailable / disabled", "attributes", v.attributes)
		return false
	}
	mb.RecordHwMemorySizeDataPoint(ts, v.constMetrics.memSize,
		v.attributes.HwID,
		v.quotaName,
		v.attributes.PciBDF,
		"", // no subdevice info for VFs
		v.attributes.VfID,
		vfDeviceMemLocation,
		"", // no memory type info for VFs
	)
	return true
}

// scrapeMemory reports the per-memory VF usage, and the device memory quota
// utilization, based on the summed device memory usage.
func (v *vf) scrapeMemory(mb *metadata.MetricsBuilder, ts pcommon.Timestamp) bool {
	mems, err := v.GetMemoryUtilizationExp()
	if err != nil {
		v.logger.Errorw("VF GetMemoryUtilizationExp() failed: VF memory metrics unavailable / disabled", zap.Error(err), "attributes", v.attributes)
		return false
	}

	var devUsage int64
	hasDeviceMem := false
	for i, mem := range mems {
		// NOTE: memory index (for hw.name) is the API order, assumed stable
		name := fmt.Sprintf("%s-mem-%d", v.namePrefix(), i+1)
		location := strings.ToLower(mem.VfMemLocation.String())
		usage := int64(mem.VfMemUtilized)
		mb.RecordHwMemoryUsageDataPoint(ts, usage,
			v.attributes.HwID,
			name,
			v.attributes.PciBDF,
			"", // no subdevice info for VFs
			v.attributes.VfID,
			location,
			"", // no memory type info for VFs
		)
		if mem.VfMemLocation == l0sysman.MEM_LOC_DEVICE {
			devUsage += usage
			hasDeviceMem = true
		}
	}

	if !hasDeviceMem || v.constMetrics.memSize == 0 {
		return true
	}
	// NOTE: over 1 if usage goes over the quota
	mb.RecordHwMemoryUtilizationDataPoint(ts, float64(devUsage)/float64(v.constMetrics.memSize),
		v.attributes.HwID,
		v.quotaName,
		v.attributes.PciBDF,
		"", // no subdevice info for VFs
		v.attributes.VfID,
		vfDeviceMemLocation,
		"", // no memory type info for VFs
	)
	return true
}
