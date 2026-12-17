// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package intel

import (
	"testing"

	"github.com/intel/level-zero-go/core"
	th "github.com/intel/level-zero-go/internal/testhelper"
	"github.com/intel/level-zero-go/sysman"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// Driver config paths (relative to this package)
const (
	driverConfigDefault       = th.ConfigDefault
	driverConfigNoExtension   = "testdata/no_extension.yaml"
	driverConfigExtVersionErr = "testdata/unsupported_extension_version.yaml"
	driverConfigResolveErr    = "testdata/error_resolve.yaml"
	driverConfigTranslateErr  = "testdata/error_translate.yaml"
	driverConfigDriverErrs    = "testdata/error_driver.yaml"
	driverConfigDeviceGetErr  = "testdata/error_device_get.yaml"
	driverConfigRescanNoDevs  = "testdata/rescan_no_devices.yaml"
)

// getDriver reloads the stub with the given driver config file and returns intel.Driver
func getDriver(t *testing.T, path string) *Driver {
	t.Helper()
	th.LoadConfig(t, path)
	return NewDriver(th.GetIndexed(t, "driver", 0, sysman.DriverGet))
}

func TestNewDriver(t *testing.T) {
	assert.Nil(t, NewDriver(nil))

	th.LoadConfig(t, th.ConfigDefault)
	sysDriver := th.GetIndexed(t, "driver", 0, sysman.DriverGet)
	assert.Same(t, sysDriver, NewDriver(sysDriver).Driver)
}

func TestDriverRescanDevices(t *testing.T) {
	t.Run("ErrorNoExtension", func(t *testing.T) {
		_, err := getDriver(t, driverConfigNoExtension).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_UNSUPPORTED_FEATURE)
	})
	t.Run("ErrorExtensionVersion", func(t *testing.T) {
		// advertised version must be supported
		_, err := getDriver(t, driverConfigExtVersionErr).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_UNSUPPORTED_FEATURE)
	})
	t.Run("ErrorResolve", func(t *testing.T) {
		_, err := getDriver(t, driverConfigResolveErr).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_UNSUPPORTED_FEATURE)
	})
	t.Run("ErrorTranslate", func(t *testing.T) {
		_, err := getDriver(t, driverConfigTranslateErr).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_UNINITIALIZED)
	})
	t.Run("ErrorDeviceGet", func(t *testing.T) {
		// DeviceGet runs before the rescan
		_, err := getDriver(t, driverConfigDeviceGetErr).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_INSUFFICIENT_PERMISSIONS)
	})
	t.Run("ErrorFromDriver", func(t *testing.T) {
		_, err := getDriver(t, driverConfigDriverErrs).RescanDevices()
		require.ErrorIs(t, err, core.RESULT_ERROR_DEPENDENCY_UNAVAILABLE)
	})
	t.Run("Success", func(t *testing.T) {
		driver := getDriver(t, driverConfigDefault)
		devices, err := driver.DeviceGet()
		require.NoError(t, err)

		// same (loader) handles as from DeviceGet
		rescanned, err := driver.RescanDevices()
		require.NoError(t, err)
		require.Len(t, rescanned, len(devices))
		for i := range devices {
			assert.Equal(t, devices[i].Handle(), rescanned[i].Handle())
			_, err = rescanned[i].GetProperties()
			require.NoError(t, err)
		}
	})
	t.Run("SuccessNoDevices", func(t *testing.T) {
		// extension advertised but no devices
		rescanned, err := getDriver(t, driverConfigRescanNoDevs).RescanDevices()
		require.NoError(t, err)
		assert.Empty(t, rescanned)
	})
}
