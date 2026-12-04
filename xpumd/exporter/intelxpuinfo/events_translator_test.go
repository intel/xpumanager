//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package intelxpuinfo

import (
	"testing"

	"github.com/google/go-cmp/cmp"
	"github.com/stretchr/testify/assert"
	"go.opentelemetry.io/collector/pdata/plog"
	"go.uber.org/zap"
	"google.golang.org/protobuf/testing/protocmp"

	"github.com/intel/xpumanager/xpumd/common"
	pb "github.com/intel/xpumanager/xpumd/exporter/intelxpuinfo/api/deviceinfo/v1alpha2"
)

func TestOtelSevToProto(t *testing.T) {
	tests := []struct {
		severity plog.SeverityNumber
		expected pb.EventSeverityLevel
	}{
		// OTel severities come in groups of four; the lowest and the highest of
		// a group must both map to the same proto level.
		{plog.SeverityNumberFatal4, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_FATAL},
		{plog.SeverityNumberFatal, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_FATAL},
		{plog.SeverityNumberFatal - 1, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_ERROR},
		{plog.SeverityNumberError, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_ERROR},
		{plog.SeverityNumberError - 1, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_WARN},
		{plog.SeverityNumberWarn, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_WARN},
		{plog.SeverityNumberWarn - 1, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_INFO},
		{plog.SeverityNumberInfo, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_INFO},
		{plog.SeverityNumberInfo - 1, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_DEBUG},
		{plog.SeverityNumberDebug, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_DEBUG},
		{plog.SeverityNumberDebug - 1, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_TRACE},
		{plog.SeverityNumberTrace, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_TRACE},
		{plog.SeverityNumberUnspecified, pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_UNSPECIFIED},
	}

	for _, tt := range tests {
		t.Run(tt.severity.String(), func(t *testing.T) {
			assert.Equal(t, tt.expected, otelSevToProto(tt.severity))
		})
	}
}

func TestTranslateEvents(t *testing.T) {
	ld := plog.NewLogs()
	rl := ld.ResourceLogs().AppendEmpty()
	records := rl.ScopeLogs().AppendEmpty().LogRecords()

	// Not an event
	records.AppendEmpty().Body().SetStr("plain log")

	// Event without hw.id
	lr := records.AppendEmpty()
	lr.SetEventName(common.EventNamePrefix + "DEVICE_ATTACH")

	lr = records.AppendEmpty()
	lr.SetEventName(common.EventNamePrefix + "DEVICE_DETACH")
	lr.SetSeverityNumber(plog.SeverityNumberError)
	lr.Body().SetStr("DEVICE_DETACH")
	attrs := lr.Attributes()
	attrs.PutStr(hwIDAttribute, "uuid-0")
	attrs.PutStr(hwModelAttribute, "Super 3000")
	attrs.PutStr(pciBDFAttribute, "0000:05:00.0")
	attrs.PutStr(pciDeviceIDAttribute, "0bd5")
	attrs.PutStr(pciVendorIDAttribute, "8086")

	lr = records.AppendEmpty()
	lr.SetEventName(common.EventNamePrefix + "INFO_LOG.CPER")
	lr.Body().SetEmptyBytes().FromRaw([]byte("CPER"))
	lr.Attributes().PutStr(hwIDAttribute, "uuid-1")

	want := []*pb.DeviceEventResponse{
		{
			Device: &pb.DeviceIdentification{
				Uuid:  "uuid-0",
				Model: "Super 3000",
				Pci:   &pb.PciInfo{Bdf: "0000:05:00.0", DeviceId: "0bd5", VendorId: "8086"},
			},
			Reason:   "device_detach",
			Message:  "DEVICE_DETACH",
			Severity: pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_ERROR,
		},
		{
			Device:   &pb.DeviceIdentification{Uuid: "uuid-1", Pci: &pb.PciInfo{}},
			Reason:   "info_log.cper",
			Message:  "binary record, 4 bytes",
			Severity: pb.EventSeverityLevel_EVENT_SEVERITY_LEVEL_UNSPECIFIED,
		},
	}
	got := translateEvents(ld, zap.NewNop().Sugar())
	assert.Empty(t, cmp.Diff(want, got, protocmp.Transform()))
}
