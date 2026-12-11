//
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT

package sysman

import (
	"errors"
	"fmt"
	"time"

	"go.opentelemetry.io/collector/pdata/plog"
	"go.uber.org/zap"

	"github.com/intel/level-zero-go/core"
	l0sysman "github.com/intel/level-zero-go/sysman"
)

// The timeout bounds the search of the records (it's not a block/wait
// timeout). Set to negative to let it search all records.
const infoLogReadTimeout = -1 * time.Millisecond

// cperDataAvailableEvent is the driver scoped event that tells the info logs
// of the driver have records to read.
const cperDataAvailableEvent = l0sysman.EventTypeFlags(l0sysman.EVENT_TYPE_FLAG_INFO_LOG_CPER_DATA_AVAILABLE_EXT)

// infoLogSource represents one InfoLog of a Sysman driver plus a collection
// instance that its records are read from.
type infoLogSource struct {
	logger *zap.SugaredLogger
	// name identifies the info log in the logged messages.
	name string
	// instanceName is the name of the collection instance to use.
	instanceName string
	infoLog      *l0sysman.InfoLog
	// collection instance, nil when the collection hasn't been started or has been stopped.
	instance *l0sysman.InfoLogInstance
}

// enumInfoLogs enumerates the supported info logs of a driver.
func enumInfoLogs(drv *l0sysman.Driver, driverIndex int, cfg InfoLogsConfig,
	logger *zap.SugaredLogger) []*infoLogSource {
	infoLogs, err := drv.EnumInfoLogs()
	switch {
	case errors.Is(err, core.RESULT_ERROR_UNSUPPORTED_FEATURE):
		logger.Infow("No supported info log API: info logs not available", "driverIndex", driverIndex)
		return nil
	case err != nil:
		logger.Errorw("Driver EnumInfoLogs() failed: info logs not available", zap.Error(err),
			"driverIndex", driverIndex)
		return nil
	}

	var sources []*infoLogSource
	for i, infoLog := range infoLogs {
		name := fmt.Sprintf("infolog-%d-%d", driverIndex+1, i+1)

		props, err := infoLog.GetProperties()
		if err != nil {
			logger.Errorw("InfoLog GetProperties() failed: info log skipped", zap.Error(err), "infoLog", name)
			continue
		}
		// Only device-scoped CPER records are supported, skip anything else.
		// Logging just in case, we should never see anything else for now.
		if props.InfoLogFormat != l0sysman.INFO_LOG_FORMAT_EXT_CPER ||
			props.InfoLogType != l0sysman.INFO_LOG_TYPE_EXT_DEVICE {
			logger.Warnw("Unsupported info log format or type: info log skipped", "properties", props, "infoLog", name)
			continue
		}
		logger.Infow("Sysman info log found", "infoLog", name, "properties", props)

		// Without support for a named collection instance only the default buffer can be used
		instanceName := cfg.InstanceName
		if !props.IsNamedInstanceSupported.IsTrue() {
			logger.Warnw("Named collection instances not supported, using the default buffer of the driver",
				"infoLog", name, "instanceName", instanceName)
			instanceName = ""
		}
		sources = append(sources, &infoLogSource{logger: logger, name: name, instanceName: instanceName,
			infoLog: infoLog})
	}

	if len(sources) == 0 {
		logger.Infow("No supported info logs found: info logs not available", "driverIndex", driverIndex)
		return nil
	}
	logger.Infow("Using the info log API", "infoLogs", len(sources), "driverIndex", driverIndex)
	return sources
}

// startCollection starts the collections of the records of the info log.
func (s *infoLogSource) startCollection() error {
	if s.collecting() {
		return nil
	}
	// A zero buffer size leaves the size of the collection buffer to the driver
	instance, err := s.infoLog.CreateInstance(s.instanceName, 0)
	if err != nil {
		return err
	}

	s.instance = instance
	s.logger.Infow("Info log collection started", "infoLog", s.name, "instanceName", s.instanceName,
		"bufferSizeKb", instance.BufferSizeInKb)
	return nil
}

// collecting tells whether the records of the info log are collected.
func (s *infoLogSource) collecting() bool {
	return s.instance != nil
}

// stopCollection stops the collection of the records of the info log.
func (s *infoLogSource) stopCollection() {
	if !s.collecting() {
		return
	}
	if err := s.instance.Delete(); err != nil {
		s.logger.Warnw("InfoLogInstance Delete() failed", zap.Error(err), "infoLog", s.name)
	}
	s.instance = nil
}

// read returns the records pending in the info log collection instance, nil
// when the collection is not running, plus the number of records that the
// driver reported as dropped since the previous read. An unknown drop count is
// reported as one (i.e. the lower bound).
func (s *infoLogSource) read() ([]l0sysman.InfoLogRecord, int64) {
	if !s.collecting() {
		return nil, 0
	}

	records, status, err := s.instance.ReadWithMetadata(infoLogReadTimeout)
	// The records read are valid despite the warning, the drops are in the status
	if errors.Is(err, core.RESULT_WARNING_DROPPED_DATA) {
		err = nil
	}
	dropped := status.DroppedRecordCount
	droppedLog := any(dropped)
	if dropped < 0 {
		droppedLog = "unknown"
		dropped = 1
	}

	if err != nil {
		s.logger.Errorw("InfoLogInstance ReadWithMetadata() failed: records no longer collected",
			zap.Error(err), "infoLog", s.name)
		// Stop the collection to prevent flooding the logs. The failure reason tends
		// to persist and we get the event as long as pending log records exist.
		// TODO: consider a recovery mechanism by re-creating the instance after a back-off
		s.stopCollection()
		// The driver reports the dropped records also when the read fails
		return nil, dropped
	}
	if dropped > 0 {
		// The collection buffer of the driver overflowed and it lost records. What
		// was read is valid, so only warn about the loss.
		s.logger.Warnw("Info log records dropped by the driver: collection buffer overflowed",
			"infoLog", s.name, "droppedRecords", droppedLog, "records", len(records))
	}

	return records, dropped
}

// infoLogSeverity maps the type of an info log record to an OTel log severity level.
func infoLogSeverity(recordType l0sysman.InfoLogRecordTypeExt) plog.SeverityNumber {
	switch recordType {
	case l0sysman.INFO_LOG_RECORD_TYPE_EXT_INFORMATIONAL:
		return plog.SeverityNumberInfo
	case l0sysman.INFO_LOG_RECORD_TYPE_EXT_ERROR_CORRECTED:
		return plog.SeverityNumberWarn
	case l0sysman.INFO_LOG_RECORD_TYPE_EXT_ERROR_FATAL:
		return plog.SeverityNumberFatal
	// INFO_LOG_RECORD_TYPE_EXT_ERROR_RECOVERABLE and INFO_LOG_RECORD_TYPE_EXT_UNKNOWN
	default:
		return plog.SeverityNumberError
	}
}
