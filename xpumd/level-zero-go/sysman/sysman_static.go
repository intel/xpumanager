// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

//go:generate ../hack/generate-stringer.sh

package sysman

import (
	"fmt"
	"runtime"
	"time"
	"unsafe"

	"github.com/intel/level-zero-go/core"
	"github.com/intel/level-zero-go/internal"
)

func boolToByte(b bool) byte {
	if b {
		return 1
	}
	return 0
}

// Init wraps the zesInit function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/global.html#zesinit
func Init(flags InitFlags) error {
	ret := zesInit(untraced, flags)
	return ret.ToError()
}

// DriverGet wraps the zesDriverGet function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zesdriverget
func DriverGet() ([]*Driver, error) {
	count := uint32(0)
	if ret := zesDriverGet(untraced, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]driverHandle, count)
	ret := zesDriverGet(untraced, &count, handles)
	handles = internal.TrimToCount(handles, count)
	if ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}

	// Create wrappers and populate extensions for each driver
	drivers := make([]*Driver, len(handles))
	for i, handle := range handles {
		driver := &Driver{}
		driver.setHandle(handle)
		drivers[i] = driver

		extProps, ret := driver.GetExtensionProperties()
		if ret != nil {
			// TODO: should we somehow communicate if error != RESULT_ERROR_UNSUPPORTED_FEATURE?
			// For now just ignore and assume no extensions
			continue
		}

		driver.extensions = make(extensionTable, len(extProps))
		for _, ext := range extProps {
			driver.extensions[ext.Name.String()] = ext.Version
		}
	}

	return drivers, nil
}

// GetExtensionProperties wraps the zesDriverGetExtensionProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zesdrivergetextensionproperties
func (z *Driver) GetExtensionProperties() ([]DriverExtensionProperties, error) {
	count := uint32(0)
	if ret := zesDriverGetExtensionProperties(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	extensions := make([]DriverExtensionProperties, count)
	ret := zesDriverGetExtensionProperties(z.tc, z.handle, &count, extensions)
	extensions = internal.TrimToCount(extensions, count)
	return extensions, ret.ToError()
}

// DeviceGet wraps the zesDeviceGet function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceget
func (z *Driver) DeviceGet() ([]*Device, error) {
	count := uint32(0)
	if ret := zesDeviceGet(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]deviceHandle, count)
	ret := zesDeviceGet(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	if ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}

	// Create the wrappers (without a trace context), passing the driver extensions to the devices
	devices := make([]*Device, len(handles))
	for i, handle := range handles {
		device := &Device{extensions: z.extensions}
		device.self = device
		device.setHandle(handle)
		devices[i] = device
	}

	return devices, nil
}

// EventListen wraps the zesDriverEventListen function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zesdrivereventlisten
func (z *Driver) EventListen(timeout time.Duration, devices []*Device) (uint32, []EventTypeFlags, error) {
	handles := wrappersToHandles[Device](devices)
	var numEvents uint32
	events := make([]EventTypeFlags, len(handles))
	ms := internal.DurationToMillisecondsUint32(timeout)
	ret := zesDriverEventListen(z.tc, z.handle, ms, uint32(len(handles)), handles, &numEvents, events)
	return numEvents, events, ret.ToError()
}

// EventListenEx wraps the zesDriverEventListenEx function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zesdrivereventlistenex
func (z *Driver) EventListenEx(timeout time.Duration, devices []*Device) (uint32, []EventTypeFlags, error) {
	handles := wrappersToHandles[Device](devices)
	var numEvents uint32
	events := make([]EventTypeFlags, len(handles))
	ms := internal.DurationToMillisecondsUint64(timeout)
	ret := zesDriverEventListenEx(z.tc, z.handle, ms, uint32(len(handles)), handles, &numEvents, events)
	return numEvents, events, ret.ToError()
}

// GetProperties wraps the zesDriverGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/driver.html#zesdrivergetproperties
func (z *Driver) GetProperties() (DriverProperties, error) {
	props := DriverProperties{stype: _STRUCTURE_TYPE_DRIVER_PROPERTIES}
	ret := zesDriverGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// EventRegisterExt wraps the zesDriverEventRegisterExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/driver.html#zesdrivereventregisterext
//
// It registers the driver scoped events, e.g.
// EVENT_TYPE_FLAG_INFO_LOG_CPER_DATA_AVAILABLE_EXT, that EventListenExt
// reports. The events are driver scoped, i.e. not tied to a device: the
// underlying event source is shared by all devices of the driver. Only driver
// scoped events are accepted, the device scoped ones must be registered per
// device with Device.EventRegister.
//
// Only EventListenExt reports the driver scoped events, EventListen and
// EventListenEx never do, as there is no device to report them against.
//
// Calling this function while another thread is blocked in EventListenExt
// updates that call, so an event registered after a listen has started can
// still be reported by it.
func (z *Driver) EventRegisterExt(events EventTypeFlags) error {
	ret := zesDriverEventRegisterExt(z.tc, z.handle, events)
	return ret.ToError()
}

// EventListenExt wraps the zesDriverEventListenExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/driver.html#zesdrivereventlistenext
//
// It extends EventListenEx with the driver scoped events registered with
// EventRegisterExt, returned as the third return value. Unlike the device
// scoped events, which are returned per device in the order of the devices
// argument, the driver scoped events have no device to be reported against, so
// a driver scoped event which occurs without any device scoped event returns a
// count of zero: both return values must be checked.
//
// The devices argument may be empty to listen for driver scoped events only. A
// zero timeout returns immediately and a negative one blocks until an event
// occurs.
//
// The function must not be called from simultaneous threads with the same driver.
func (z *Driver) EventListenExt(timeout time.Duration,
	devices []*Device) (uint32, []EventTypeFlags, EventTypeFlags, error) {
	handles := wrappersToHandles[Device](devices)
	var numEvents uint32
	var driverEvents EventTypeFlags
	events := make([]EventTypeFlags, len(handles))
	ms := internal.DurationToMillisecondsUint64(timeout)
	ret := zesDriverEventListenExt(z.tc, z.handle, ms, uint32(len(handles)), handles, &numEvents, events, &driverEvents)
	return numEvents, events, driverEvents, ret.ToError()
}

// GetProperties wraps the zesDeviceGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicegetproperties
func (z *Device) GetProperties() (DeviceProperties, error) {
	props := DeviceProperties{
		DeviceExtProperties: DeviceExtProperties{
			stype: _STRUCTURE_TYPE_DEVICE_EXT_PROPERTIES,
		},
	}

	var pinner runtime.Pinner
	pinner.Pin(&props.DeviceExtProperties)
	defer pinner.Unpin()

	props.DeviceBaseProperties.pnext = unsafe.Pointer(&props.DeviceExtProperties)

	// Chained on the DeviceExtProperties extension that is always present
	var extProps oemSerialIdExtProperties
	hasOemSerialId := z.extensions.has(OEM_SERIAL_ID_EXT_NAME, uint32(OEM_SERIAL_ID_EXT_VERSION_CURRENT))
	if hasOemSerialId {
		extProps.stype = _STRUCTURE_TYPE_OEM_SERIAL_ID_EXT_PROPERTIES
		pinner.Pin(&extProps)

		//nolint:staticcheck // could remove embedded field from selector
		props.DeviceExtProperties.pnext = unsafe.Pointer(&extProps)
	}

	ret := zesDeviceGetProperties(z.tc, z.handle, &props.DeviceBaseProperties)

	if hasOemSerialId && ret == core.RESULT_SUCCESS {
		length := min(int(extProps.Length), len(extProps.OemSerialId))
		props.OemSerialId = string(extProps.OemSerialId[:length])
	}

	return props, ret.ToError()
}

// GetState wraps the zesDeviceGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicegetstate
func (z *Device) GetState() (DeviceState, error) {
	state := DeviceState{}

	var pinner runtime.Pinner
	defer pinner.Unpin()

	if z.extensions.has(DEVICE_EXT_STATE_NAME, uint32(DEVICE_EXT_STATE_VERSION_CURRENT)) {
		state.ExtendedState = &DeviceExtState{
			stype: _STRUCTURE_TYPE_DEVICE_EXT_STATE,
		}
		pinner.Pin(state.ExtendedState)

		//nolint:staticcheck // could remove embedded field from selector
		state.DeviceBaseState.pnext = unsafe.Pointer(state.ExtendedState)
	}

	ret := zesDeviceGetState(z.tc, z.handle, &state.DeviceBaseState)

	return state, ret.ToError()
}

// GetHealthStatusExt wraps the zesDeviceGetHealthStatusExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/device.html#zesdevicegethealthstatusext
func (z *Device) GetHealthStatusExt() (DeviceHealthStatusExt, error) {
	var health DeviceHealthStatusExt
	ret := zesDeviceGetHealthStatusExt(z.tc, z.handle, &health)
	return health, ret.ToError()
}

// SetHealthStatusExt wraps the zesDeviceSetHealthStatusExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/device.html#zesdevicesethealthstatusext
func (z *Device) SetHealthStatusExt(health DeviceHealthStatusExt) error {
	ret := zesDeviceSetHealthStatusExt(z.tc, z.handle, health)
	return ret.ToError()
}

// Reset wraps the zesDeviceReset function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicereset
func (z *Device) Reset(force bool) error {
	ret := zesDeviceReset(z.tc, z.handle, boolToByte(force))
	return ret.ToError()
}

// ResetExt wraps the zesDeviceResetExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/device.html#zesdeviceresetext
func (z *Device) ResetExt(properties *ResetProperties) error {
	ret := zesDeviceResetExt(z.tc, z.handle, properties)
	return ret.ToError()
}

// ProcessesGetState wraps the zesDeviceProcessesGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceprocessesgetstate
func (z *Device) ProcessesGetState() ([]ProcessState, error) {
	count := uint32(0)
	if ret := zesDeviceProcessesGetState(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	processes := make([]ProcessState, count)
	ret := zesDeviceProcessesGetState(z.tc, z.handle, &count, processes)
	processes = internal.TrimToCount(processes, count)
	return processes, ret.ToError()
}

// EventRegister wraps the zesDeviceEventRegister function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceeventregister
//
// The method has a built-in fallback to handle cases where the backend driver:
// a) does not recognize some of the event flags (e.g. due to older driver version) and returns ERROR_INVALID_ENUMERATION
// b) does not support some event and returns ERROR_UNSUPPORTED_ENUMERATION
// In this case the method tries to register each flag individually. The method
// returns the successfully registered set of flags.
func (z *Device) EventRegister(flags EventTypeFlags) (EventTypeFlags, error) {
	// Fastpath: try to register all requested flags
	ret := zesDeviceEventRegister(z.tc, z.handle, flags)
	if ret == core.RESULT_SUCCESS {
		return flags, nil
	}
	if flags <= EventTypeFlags(1) || (ret != core.RESULT_ERROR_INVALID_ENUMERATION && ret != core.RESULT_ERROR_UNSUPPORTED_ENUMERATION) {
		// No flags to retry individually, or an error other than invalid/unsupported enumeration occurred
		return 0, ret.ToError()
	}

	// Slowpath: iteratively register bit-by-bit
	// NOTE: this may leave us in partially registered state, but there's no way to roll back
	// (there's no way to know the original state before any registration attempts)
	var registered EventTypeFlags
	for _, flag := range flags.Bits() {
		f := EventTypeFlags(flag)
		if ret := zesDeviceEventRegister(z.tc, z.handle, f); ret != core.RESULT_SUCCESS {
			if ret == core.RESULT_ERROR_INVALID_ENUMERATION || ret == core.RESULT_ERROR_UNSUPPORTED_ENUMERATION {
				continue
			}
			// Unexpected (other than invalid/unsupported enumeration) error
			return 0, ret.ToError()
		}
		registered |= f
	}
	ret = zesDeviceEventRegister(z.tc, z.handle, registered)
	if ret != core.RESULT_SUCCESS {
		return 0, ret.ToError()
	}
	return registered, nil
}

// PciGetProperties wraps the zesDevicePciGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicepcigetproperties
func (z *Device) PciGetProperties() (PciProperties, error) {
	var props PciProperties

	if z.extensions.has(PCI_LINK_SPEED_DOWNGRADE_EXT_NAME, uint32(PCI_LINK_SPEED_DOWNGRADE_EXT_VERSION_CURRENT)) {
		props.LinkSpeedDowngrade = &PciLinkSpeedDowngradeExtProperties{
			stype: _STRUCTURE_TYPE_PCI_LINK_SPEED_DOWNGRADE_EXT_PROPERTIES,
		}

		pinner := runtime.Pinner{}
		pinner.Pin(props.LinkSpeedDowngrade)
		defer pinner.Unpin()

		//nolint:staticcheck // could remove embedded field from selector
		props.PciBaseProperties.pnext = unsafe.Pointer(props.LinkSpeedDowngrade)
	}

	ret := zesDevicePciGetProperties(z.tc, z.handle, &props.PciBaseProperties)
	return props, ret.ToError()
}

// PciGetState wraps the zesDevicePciGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicepcigetstate
func (z *Device) PciGetState() (PciState, error) {
	var state PciState

	if z.extensions.has(PCI_LINK_SPEED_DOWNGRADE_EXT_NAME, uint32(PCI_LINK_SPEED_DOWNGRADE_EXT_VERSION_CURRENT)) {
		state.LinkSpeedDowngrade = &PciLinkSpeedDowngradeExtState{
			stype: _STRUCTURE_TYPE_PCI_LINK_SPEED_DOWNGRADE_EXT_STATE,
		}

		pinner := runtime.Pinner{}
		pinner.Pin(state.LinkSpeedDowngrade)
		defer pinner.Unpin()

		//nolint:staticcheck // could remove embedded field from selector
		state.PciBaseState.pnext = unsafe.Pointer(state.LinkSpeedDowngrade)
	}
	ret := zesDevicePciGetState(z.tc, z.handle, &state.PciBaseState)
	return state, ret.ToError()
}

// PciGetBars wraps the zesDevicePciGetBars function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicepcigetbars
func (z *Device) PciGetBars() ([]PciBarProperties, error) {
	count := uint32(0)
	if ret := zesDevicePciGetBars(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	bars := make([]PciBarProperties, count)
	ret := zesDevicePciGetBars(z.tc, z.handle, &count, bars)
	bars = internal.TrimToCount(bars, count)
	return bars, ret.ToError()
}

// PciGetStats wraps the zesDevicePciGetStats function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdevicepcigetstats
func (z *Device) PciGetStats() (PciStats, error) {
	var stats PciStats
	ret := zesDevicePciGetStats(z.tc, z.handle, &stats)
	return stats, ret.ToError()
}

// PciLinkSpeedUpdateExt wraps the zesDevicePciLinkSpeedUpdateExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/device.html#zesdevicepcilinkspeedupdateext
func (z *Device) PciLinkSpeedUpdateExt(shouldDowngrade bool) (DeviceAction, error) {
	var pendingAction DeviceAction
	ret := zesDevicePciLinkSpeedUpdateExt(z.tc, z.handle, boolToByte(shouldDowngrade), &pendingAction)
	return pendingAction, ret.ToError()
}

// SetOverclockWaiver wraps the zesDeviceSetOverclockWaiver function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdevicesetoverclockwaiver
func (z *Device) SetOverclockWaiver() error {
	ret := zesDeviceSetOverclockWaiver(z.tc, z.handle)
	return ret.ToError()
}

// GetOverclockDomains wraps the zesDeviceGetOverclockDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdevicegetoverclockdomains
func (z *Device) GetOverclockDomains() (OverclockDomains, error) {
	var domains uint32
	ret := zesDeviceGetOverclockDomains(z.tc, z.handle, &domains)
	return OverclockDomains(domains), ret.ToError()
}

// GetOverclockControls wraps the zesDeviceGetOverclockControls function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdevicegetoverclockcontrols
func (z *Device) GetOverclockControls(domainType OverclockDomain) (OverclockControls, error) {
	var controls uint32
	ret := zesDeviceGetOverclockControls(z.tc, z.handle, domainType, &controls)
	return OverclockControls(controls), ret.ToError()
}

// ResetOverclockSettings wraps the zesDeviceResetOverclockSettings function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceresetoverclocksettings
func (z *Device) ResetOverclockSettings(onShippedState bool) error {
	ret := zesDeviceResetOverclockSettings(z.tc, z.handle, boolToByte(onShippedState))
	return ret.ToError()
}

// ReadOverclockState wraps the zesDeviceReadOverclockState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdevicereadoverclockstate
func (z *Device) ReadOverclockState() (OverclockState, error) {
	var (
		mode          OverclockMode
		waiverSetting byte
		state         byte
		pendingAction PendingAction
		pendingReset  byte
	)
	ret := zesDeviceReadOverclockState(z.tc, z.handle, &mode, &waiverSetting, &state, &pendingAction, &pendingReset)
	return OverclockState{
		Mode:          mode,
		WaiverSetting: waiverSetting != 0,
		State:         state != 0,
		PendingAction: pendingAction,
		PendingReset:  pendingReset != 0,
	}, ret.ToError()
}

// EccAvailable wraps the zesDeviceEccAvailable function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceeccavailable
func (z *Device) EccAvailable() (bool, error) {
	var available byte
	ret := zesDeviceEccAvailable(z.tc, z.handle, &available)
	return available != 0, ret.ToError()
}

// EccConfigurable wraps the zesDeviceEccConfigurable function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceeccconfigurable
func (z *Device) EccConfigurable() (bool, error) {
	var configurable byte
	ret := zesDeviceEccConfigurable(z.tc, z.handle, &configurable)
	return configurable != 0, ret.ToError()
}

// GetEccState wraps the zesDeviceGetEccState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdevicegeteccstate
func (z *Device) GetEccState() (EccProperties, error) {
	props := EccProperties{}

	if z.extensions.has(DEVICE_ECC_DEFAULT_PROPERTIES_EXT_NAME, uint32(DEVICE_ECC_DEFAULT_PROPERTIES_EXT_VERSION_CURRENT)) {
		props.ExtendedProperties = &DeviceEccDefaultPropertiesExt{
			stype: _STRUCTURE_TYPE_DEVICE_ECC_DEFAULT_PROPERTIES_EXT,
		}
		var pinner runtime.Pinner
		pinner.Pin(props.ExtendedProperties)
		defer pinner.Unpin()

		//nolint:staticcheck // could remove embedded field from selector
		props.DeviceEccProperties.pnext = unsafe.Pointer(props.ExtendedProperties)
	}

	ret := zesDeviceGetEccState(z.tc, z.handle, &props.DeviceEccProperties)

	return props, ret.ToError()
}

// SetEccState wraps the zesDeviceSetEccState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceseteccstate
func (z *Device) SetEccState(newState DeviceEccDesc) (DeviceEccProperties, error) {
	var state DeviceEccProperties
	ret := zesDeviceSetEccState(z.tc, z.handle, &newState, &state)
	return state, ret.ToError()
}

// EnumOverclockDomains wraps the zesDeviceEnumOverclockDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device-2.html#zesdeviceenumoverclockdomains
func (z *Device) EnumOverclockDomains() ([]*Overclock, error) {
	count := uint32(0)
	if ret := zesDeviceEnumOverclockDomains(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]overclockHandle, count)
	ret := zesDeviceEnumOverclockDomains(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Overclock](handles, z), ret.ToError()
}

// FabricPortGetMultiPortThroughput wraps the zesFabricPortGetMultiPortThroughput function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetmultiportthroughput
func (z *Device) FabricPortGetMultiPortThroughput(ports []*FabricPort) ([]FabricPortThroughput, error) {
	handles := wrappersToHandles[FabricPort](ports)
	count := uint32(len(handles))
	throughputs := make([]FabricPortThroughput, count)
	// The underlying zesFabricPortGetMultiPortThroughput passes ptrs to the C
	// code as pointer-to-pointer. Thus, all elements of the slice must be pinned.
	ptrs := make([]*FabricPortThroughput, count)
	var pinner runtime.Pinner
	defer pinner.Unpin()
	for i := range throughputs {
		pinner.Pin(&throughputs[i])
		ptrs[i] = &throughputs[i]
	}
	ret := zesFabricPortGetMultiPortThroughput(z.tc, z.handle, count, handles, ptrs)
	return throughputs, ret.ToError()
}

// GetDomainProperties wraps the zesOverclockGetDomainProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetdomainproperties
func (z *Overclock) GetDomainProperties() (OverclockProperties, error) {
	var props OverclockProperties
	ret := zesOverclockGetDomainProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetDomainVFProperties wraps the zesOverclockGetDomainVFProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetdomainvfproperties
func (z *Overclock) GetDomainVFProperties() (VfProperty, error) {
	var props VfProperty
	ret := zesOverclockGetDomainVFProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetDomainControlProperties wraps the zesOverclockGetDomainControlProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetdomaincontrolproperties
func (z *Overclock) GetDomainControlProperties(domainControl OverclockControl) (ControlProperty, error) {
	var props ControlProperty
	ret := zesOverclockGetDomainControlProperties(z.tc, z.handle, domainControl, &props)
	return props, ret.ToError()
}

// GetControlCurrentValue wraps the zesOverclockGetControlCurrentValue function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetcontrolcurrentvalue
func (z *Overclock) GetControlCurrentValue(domainControl OverclockControl) (float64, error) {
	var value float64
	ret := zesOverclockGetControlCurrentValue(z.tc, z.handle, domainControl, &value)
	return value, ret.ToError()
}

// GetControlPendingValue wraps the zesOverclockGetControlPendingValue function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetcontrolpendingvalue
func (z *Overclock) GetControlPendingValue(domainControl OverclockControl) (float64, error) {
	var value float64
	ret := zesOverclockGetControlPendingValue(z.tc, z.handle, domainControl, &value)
	return value, ret.ToError()
}

// SetControlUserValue wraps the zesOverclockSetControlUserValue function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclocksetcontroluservalue
func (z *Overclock) SetControlUserValue(domainControl OverclockControl, value float64) (PendingAction, error) {
	var pendingAction PendingAction
	ret := zesOverclockSetControlUserValue(z.tc, z.handle, domainControl, value, &pendingAction)
	return pendingAction, ret.ToError()
}

// GetControlState wraps the zesOverclockGetControlState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetcontrolstate
func (z *Overclock) GetControlState(domainControl OverclockControl) (ControlState, PendingAction, error) {
	var (
		state         ControlState
		pendingAction PendingAction
	)
	ret := zesOverclockGetControlState(z.tc, z.handle, domainControl, &state, &pendingAction)
	return state, pendingAction, ret.ToError()
}

// GetVFPointValues wraps the zesOverclockGetVFPointValues function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclockgetvfpointvalues
func (z *Overclock) GetVFPointValues(vfType VfType, arrayType VfArrayType, pointIndex uint32) (uint32, error) {
	var value uint32
	ret := zesOverclockGetVFPointValues(z.tc, z.handle, vfType, arrayType, pointIndex, &value)
	return value, ret.ToError()
}

// SetVFPointValues wraps the zesOverclockSetVFPointValues function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/overclock.html#zesoverclocksetvfpointvalues
func (z *Overclock) SetVFPointValues(vfType VfType, pointIndex uint32, value uint32) error {
	ret := zesOverclockSetVFPointValues(z.tc, z.handle, vfType, pointIndex, value)
	return ret.ToError()
}

// EnumDiagnosticTestSuites wraps the zesDeviceEnumDiagnosticTestSuites function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumdiagnostictestsuites
func (z *Device) EnumDiagnosticTestSuites() ([]*Diagnostics, error) {
	count := uint32(0)
	if ret := zesDeviceEnumDiagnosticTestSuites(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]diagHandle, count)
	ret := zesDeviceEnumDiagnosticTestSuites(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Diagnostics](handles, z), ret.ToError()
}

// GetProperties wraps the zesDiagnosticsGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/diagnostics.html#zesdiagnosticsgetproperties
func (z *Diagnostics) GetProperties() (DiagProperties, error) {
	var props DiagProperties
	ret := zesDiagnosticsGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetTests wraps the zesDiagnosticsGetTests function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/diagnostics.html#zesdiagnosticsgettests
// TODO: static type for DiagTest that contains golang strings
func (z *Diagnostics) GetTests() ([]DiagTest, error) {
	count := uint32(0)
	if ret := zesDiagnosticsGetTests(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	tests := make([]DiagTest, count)
	ret := zesDiagnosticsGetTests(z.tc, z.handle, &count, tests)
	tests = internal.TrimToCount(tests, count)
	return tests, ret.ToError()
}

// RunTests wraps the zesDiagnosticsRunTests function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/diagnostics.html#zesdiagnosticsruntests
func (z *Diagnostics) RunTests(startIdx, endIdx uint32) (DiagResult, error) {
	var result DiagResult
	ret := zesDiagnosticsRunTests(z.tc, z.handle, startIdx, endIdx, &result)
	return result, ret.ToError()
}

// EnumEngineGroups wraps the zesDeviceEnumEngineGroups function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumenginegroups
func (z *Device) EnumEngineGroups() ([]*Engine, error) {
	count := uint32(0)
	if ret := zesDeviceEnumEngineGroups(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]engineHandle, count)
	ret := zesDeviceEnumEngineGroups(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	engines := handlesToWrappers[Engine](handles, z)
	return engines, ret.ToError()
}

// GetProperties wraps the zesEngineGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/engine.html#zesenginegetproperties
func (z *Engine) GetProperties() (EngineProperties, error) {
	props := EngineProperties{}

	if z.device.extensions.has(ENGINE_ACTIVITY_EXT_NAME, uint32(ENGINE_ACTIVITY_EXT_VERSION_CURRENT)) {
		props.ExtendedProperties = &EngineExtProperties{
			stype: _STRUCTURE_TYPE_ENGINE_EXT_PROPERTIES,
		}
		pinner := runtime.Pinner{}
		pinner.Pin(props.ExtendedProperties)
		defer pinner.Unpin()

		//nolint:staticcheck // could remove embedded field from selector
		props.EngineBaseProperties.pnext = unsafe.Pointer(props.ExtendedProperties)
	}

	ret := zesEngineGetProperties(z.tc, z.handle, &props.EngineBaseProperties)

	return props, ret.ToError()
}

// GetActivity wraps the zesEngineGetActivity function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/engine.html#zesenginegetactivity
func (z *Engine) GetActivity() (EngineStats, error) {
	var stats EngineStats
	ret := zesEngineGetActivity(z.tc, z.handle, &stats)
	return stats, ret.ToError()
}

// GetActivityExt wraps the zesEngineGetActivityExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/engine.html#zesenginegetactivityext
func (z *Engine) GetActivityExt() ([]EngineStats, error) {
	count := uint32(0)
	if ret := zesEngineGetActivityExt(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	stats := make([]EngineStats, count)
	ret := zesEngineGetActivityExt(z.tc, z.handle, &count, stats)
	stats = internal.TrimToCount(stats, count)
	return stats, ret.ToError()
}

// EnumFabricPorts wraps the zesDeviceEnumFabricPorts function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumfabricports
func (z *Device) EnumFabricPorts() ([]*FabricPort, error) {
	count := uint32(0)
	if ret := zesDeviceEnumFabricPorts(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]fabricPortHandle, count)
	ret := zesDeviceEnumFabricPorts(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[FabricPort](handles, z), ret.ToError()
}

// GetProperties wraps the zesFabricPortGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetproperties
func (z *FabricPort) GetProperties() (FabricPortProperties, error) {
	var props FabricPortProperties
	ret := zesFabricPortGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetLinkType wraps the zesFabricPortGetLinkType function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetlinktype
func (z *FabricPort) GetLinkType() (FabricLinkType, error) {
	var linkType FabricLinkType
	ret := zesFabricPortGetLinkType(z.tc, z.handle, &linkType)
	return linkType, ret.ToError()
}

// GetConfig wraps the zesFabricPortGetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetconfig
func (z *FabricPort) GetConfig() (FabricPortConfig, error) {
	var config FabricPortConfig
	ret := zesFabricPortGetConfig(z.tc, z.handle, &config)
	return config, ret.ToError()
}

// SetConfig wraps the zesFabricPortSetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportsetconfig
func (z *FabricPort) SetConfig(config *FabricPortConfig) error {
	ret := zesFabricPortSetConfig(z.tc, z.handle, config)
	return ret.ToError()
}

// GetState wraps the zesFabricPortGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetstate
func (z *FabricPort) GetState() (FabricPortState, error) {
	var state FabricPortState
	ret := zesFabricPortGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// GetThroughput wraps the zesFabricPortGetThroughputRaw function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetthroughput
func (z *FabricPort) GetThroughput() (FabricPortThroughput, error) {
	var throughput FabricPortThroughput
	ret := zesFabricPortGetThroughput(z.tc, z.handle, &throughput)
	return throughput, ret.ToError()
}

// GetFabricErrorCounters wraps the zesFabricPortGetFabricErrorCounters function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fabric_port.html#zesfabricportgetfabricerrorcounters
func (z *FabricPort) GetFabricErrorCounters() (FabricPortErrorCounters, error) {
	var counters FabricPortErrorCounters
	ret := zesFabricPortGetFabricErrorCounters(z.tc, z.handle, &counters)
	return counters, ret.ToError()
}

// EnumFans wraps the zesDeviceEnumFans function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumfans
func (z *Device) EnumFans() ([]*Fan, error) {
	count := uint32(0)
	if ret := zesDeviceEnumFans(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]fanHandle, count)
	ret := zesDeviceEnumFans(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Fan](handles, z), ret.ToError()
}

// GetProperties wraps the zesFanGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfangetproperties
func (z *Fan) GetProperties() (FanProperties, error) {
	var props FanProperties
	ret := zesFanGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetConfig wraps the zesFanGetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfangetconfig
func (z *Fan) GetConfig() (FanConfig, error) {
	var config FanConfig
	ret := zesFanGetConfig(z.tc, z.handle, &config)
	return config, ret.ToError()
}

// SetDefaultMode wraps the zesFanSetDefaultMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfansetdefaultmode
func (z *Fan) SetDefaultMode() error {
	ret := zesFanSetDefaultMode(z.tc, z.handle)
	return ret.ToError()
}

// SetFixedSpeedMode wraps the zesFanSetFixedSpeedMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfansetfixedspeedmode
func (z *Fan) SetFixedSpeedMode(speed FanSpeed) error {
	ret := zesFanSetFixedSpeedMode(z.tc, z.handle, &speed)
	return ret.ToError()
}

// SetSpeedTableMode wraps the zesFanSetSpeedTableMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfansetspeedtablemode
func (z *Fan) SetSpeedTableMode(speedTable *FanSpeedTable) error {
	ret := zesFanSetSpeedTableMode(z.tc, z.handle, speedTable)
	return ret.ToError()
}

// GetState wraps the zesFanGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/fan.html#zesfangetstate
func (z *Fan) GetState(units FanSpeedUnits) (int32, error) {
	var speed int32
	ret := zesFanGetState(z.tc, z.handle, units, &speed)
	return speed, ret.ToError()
}

// EnumFirmwares wraps the zesDeviceEnumFirmwares function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumfirmwares
func (z *Device) EnumFirmwares() ([]*Firmware, error) {
	count := uint32(0)
	if ret := zesDeviceEnumFirmwares(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]firmwareHandle, count)
	ret := zesDeviceEnumFirmwares(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Firmware](handles, z), ret.ToError()
}

// GetProperties wraps the zesFirmwareGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/firmware.html#zesfirmwaregetproperties
func (z *Firmware) GetProperties() (FirmwareProperties, error) {
	var props FirmwareProperties
	ret := zesFirmwareGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// Flash wraps the zesFirmwareFlash function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/firmware.html#zesfirmwareflash
// TODO: what a good way to handle FW blobs, size??
func (z *Firmware) Flash(firmwareImage []byte) error {
	ret := zesFirmwareFlash(z.tc, z.handle, unsafe.Pointer(&firmwareImage[0]), uint32(len(firmwareImage)))
	return ret.ToError()
}

// GetFlashProgress wraps the zesFirmwareGetFlashProgress function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/firmware.html#zesfirmwaregetflashprogress
func (z *Firmware) GetFlashProgress() (uint32, error) {
	var progress uint32
	ret := zesFirmwareGetFlashProgress(z.tc, z.handle, &progress)
	return progress, ret.ToError()
}

// GetConsoleLogs wraps the zesFirmwareGetConsoleLogs function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/firmware.html#zesfirmwaregetconsolelogs
func (z *Firmware) GetConsoleLogs() (string, error) {
	var (
		size uint64
		logs string
	)
	// Get size
	ret := zesFirmwareGetConsoleLogs(z.tc, z.handle, &size, nil)
	if ret != core.RESULT_SUCCESS {
		return "", ret.ToError()
	}
	if size == 0 {
		return "", nil
	}
	// Get logs
	buf := make([]byte, size)
	ret = zesFirmwareGetConsoleLogs(z.tc, z.handle, &size, &buf[0])
	if ret != core.RESULT_SUCCESS {
		return "", ret.ToError()
	}
	logs = string(internal.TrimToCount(buf, size))
	return logs, nil
}

// EnumFrequencyDomains wraps the zesDeviceEnumFrequencyDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumfrequencydomains
func (z *Device) EnumFrequencyDomains() ([]*Frequency, error) {
	count := uint32(0)
	if ret := zesDeviceEnumFrequencyDomains(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]freqHandle, count)
	ret := zesDeviceEnumFrequencyDomains(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Frequency](handles, z), ret.ToError()
}

// GetProperties wraps the zesFrequencyGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencygetproperties
func (z *Frequency) GetProperties() (FreqProperties, error) {
	var props FreqProperties
	ret := zesFrequencyGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetAvailableClocks wraps the zesFrequencyGetAvailableClocks function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencygetavailableclocks
func (z *Frequency) GetAvailableClocks() ([]float64, error) {
	count := uint32(0)
	if ret := zesFrequencyGetAvailableClocks(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	clocks := make([]float64, count)
	ret := zesFrequencyGetAvailableClocks(z.tc, z.handle, &count, clocks)
	clocks = internal.TrimToCount(clocks, count)
	return clocks, ret.ToError()
}

// GetRange wraps the zesFrequencyGetRange function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencygetrange
func (z *Frequency) GetRange() (FreqRange, error) {
	var freqRange FreqRange
	ret := zesFrequencyGetRange(z.tc, z.handle, &freqRange)
	return freqRange, ret.ToError()
}

// SetRange wraps the zesFrequencySetRange function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencysetrange
func (z *Frequency) SetRange(freqRange *FreqRange) error {
	ret := zesFrequencySetRange(z.tc, z.handle, freqRange)
	return ret.ToError()
}

// GetState wraps the zesFrequencyGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencygetstate
func (z *Frequency) GetState() (FreqState, error) {
	var state FreqState
	ret := zesFrequencyGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// GetThrottleTime wraps the zesFrequencyGetThrottleTime function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/frequency.html#zesfrequencygetthrottletime
func (z *Frequency) GetThrottleTime() (FreqThrottleTime, error) {
	var throttleTime FreqThrottleTime
	ret := zesFrequencyGetThrottleTime(z.tc, z.handle, &throttleTime)
	return throttleTime, ret.ToError()
}

// EnumLeds wraps the zesDeviceEnumLeds function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumleds
func (z *Device) EnumLeds() ([]*Led, error) {
	count := uint32(0)
	if ret := zesDeviceEnumLeds(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]ledHandle, count)
	ret := zesDeviceEnumLeds(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Led](handles, z), ret.ToError()
}

// GetProperties wraps the zesLedGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/led.html#zesledgetproperties
func (z *Led) GetProperties() (LedProperties, error) {
	var props LedProperties
	ret := zesLedGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetState wraps the zesLedGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/led.html#zesledgetstate
func (z *Led) GetState() (LedState, error) {
	var state LedState
	ret := zesLedGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// SetState wraps the zesLedSetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/led.html#zesledsetstate
func (z *Led) SetState(enable bool) error {
	ret := zesLedSetState(z.tc, z.handle, boolToByte(enable))
	return ret.ToError()
}

// SetColor wraps the zesLedSetColor function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/led.html#zesledsetcolor
func (z *Led) SetColor(color LedColor) error {
	ret := zesLedSetColor(z.tc, z.handle, &color)
	return ret.ToError()
}

// EnumMemoryModules wraps the zesDeviceEnumMemoryModules function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenummemorymodules
func (z *Device) EnumMemoryModules() ([]*Memory, error) {
	count := uint32(0)
	if ret := zesDeviceEnumMemoryModules(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]memHandle, count)
	ret := zesDeviceEnumMemoryModules(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Memory](handles, z), ret.ToError()
}

// GetProperties wraps the zesMemoryGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/memory.html#zesmemorygetproperties
func (z *Memory) GetProperties() (MemProperties, error) {
	var props MemProperties

	var pinner runtime.Pinner
	defer pinner.Unpin()

	var vendorInfo memoryVendorInfoExtProperties
	hasExtension := z.device.extensions.has(MEMORY_VENDOR_INFO_EXT_NAME, uint32(MEMORY_VENDOR_INFO_EXT_VERSION_CURRENT))
	if hasExtension {
		vendorInfo.stype = _STRUCTURE_TYPE_MEMORY_VENDOR_INFO_EXT_PROPERTIES
		pinner.Pin(&vendorInfo)

		//nolint:staticcheck // could remove embedded field from selector
		props.MemBaseProperties.pnext = unsafe.Pointer(&vendorInfo)
	}

	ret := zesMemoryGetProperties(z.tc, z.handle, &props.MemBaseProperties)

	if hasExtension && ret == core.RESULT_SUCCESS {
		length := min(int(vendorInfo.Length), len(vendorInfo.VendorName))
		props.VendorId = vendorInfo.VendorId
		props.VendorName = string(vendorInfo.VendorName[:length])
	}

	return props, ret.ToError()
}

// GetState wraps the zesMemoryGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/memory.html#zesmemorygetstate
func (z *Memory) GetState() (MemState, error) {
	var state MemState
	ret := zesMemoryGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// GetBandwidth wraps the zesMemoryGetBandwidth function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/memory.html#zesmemorygetbandwidth
func (z *Memory) GetBandwidth() (MemBandwidth, error) {
	var bandwidth MemBandwidth
	ret := zesMemoryGetBandwidth(z.tc, z.handle, &bandwidth)
	return bandwidth, ret.ToError()
}

// EnumPerformanceFactorDomains wraps the zesDeviceEnumPerformanceFactorDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumperformancefactordomains
func (z *Device) EnumPerformanceFactorDomains() ([]*Performance, error) {
	count := uint32(0)
	if ret := zesDeviceEnumPerformanceFactorDomains(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]perfHandle, count)
	ret := zesDeviceEnumPerformanceFactorDomains(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Performance](handles, z), ret.ToError()
}

// GetProperties wraps the zesPerformanceFactorGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/performance_factor.html#zesperformancefactorgetproperties
func (z *Performance) GetProperties() (PerfProperties, error) {
	var props PerfProperties
	ret := zesPerformanceFactorGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetConfig wraps the zesPerformanceFactorGetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/performance_factor.html#zesperformancefactorgetconfig
func (z *Performance) GetConfig() (float64, error) {
	var factor float64
	ret := zesPerformanceFactorGetConfig(z.tc, z.handle, &factor)
	return factor, ret.ToError()
}

// SetConfig wraps the zesPerformanceFactorSetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/performance_factor.html#zesperformancefactorsetconfig
func (z *Performance) SetConfig(factor float64) error {
	ret := zesPerformanceFactorSetConfig(z.tc, z.handle, factor)
	return ret.ToError()
}

// EnumPowerDomains wraps the zesDeviceEnumPowerDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumpowerdomains
func (z *Device) EnumPowerDomains() ([]*Power, error) {
	count := uint32(0)
	if ret := zesDeviceEnumPowerDomains(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]pwrHandle, count)
	ret := zesDeviceEnumPowerDomains(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	powers := handlesToWrappers[Power](handles, z)
	return powers, ret.ToError()
}

// GetProperties wraps the zesPowerGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetproperties
func (z *Power) GetProperties() (PowerProperties, error) {
	props := PowerProperties{}

	if z.device.extensions.has(POWER_LIMITS_EXT_NAME, uint32(POWER_LIMITS_EXT_VERSION_CURRENT)) {
		props.ExtendedProperties = &PowerExtProperties{
			stype:        _STRUCTURE_TYPE_POWER_EXT_PROPERTIES,
			DefaultLimit: &PowerLimitExtDesc{},
		}

		pinner := runtime.Pinner{}
		pinner.Pin(props.ExtendedProperties)
		pinner.Pin(props.ExtendedProperties.DefaultLimit)
		defer pinner.Unpin()

		//nolint:staticcheck // could remove embedded field from selector
		props.PowerBaseProperties.pnext = unsafe.Pointer(props.ExtendedProperties)
	}

	ret := zesPowerGetProperties(z.tc, z.handle, &props.PowerBaseProperties)

	return props, ret.ToError()
}

// GetEnergyCounter wraps the zesPowerGetEnergyCounter function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetenergycounter
func (z *Power) GetEnergyCounter() (PowerEnergyCounter, error) {
	var counter PowerEnergyCounter
	ret := zesPowerGetEnergyCounter(z.tc, z.handle, &counter)
	return counter, ret.ToError()
}

// GetEnergyThreshold wraps the zesPowerGetEnergyThreshold function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetenergythreshold
func (z *Power) GetEnergyThreshold() (EnergyThreshold, error) {
	var threshold EnergyThreshold
	ret := zesPowerGetEnergyThreshold(z.tc, z.handle, &threshold)
	return threshold, ret.ToError()
}

// SetEnergyThreshold wraps the zesPowerSetEnergyThreshold function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowersetenergythreshold
func (z *Power) SetEnergyThreshold(threshold float64) error {
	ret := zesPowerSetEnergyThreshold(z.tc, z.handle, threshold)
	return ret.ToError()
}

// GetUsage wraps the zesPowerGetUsage function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetusage
//
// Returns the instantaneous and average power usage in milliwatts for the power domain.
func (z *Power) GetUsage() (PowerUsage, error) {
	var instant, average uint32
	ret := zesPowerGetUsage(z.tc, z.handle, &instant, &average)
	return PowerUsage{InstantPower: instant, AveragePower: average}, ret.ToError()
}

// GetUsageInstant wraps the zesPowerGetUsage function, only querying the
// instantaneous power usage:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetusage
//
// Returns the instantaneous power usage in milliwatts for the power domain.
// Computing the average power usage may cause the driver to wait for an
// averaging interval to elapse, so prefer this method over GetUsage when the
// average power usage is not needed.
func (z *Power) GetUsageInstant() (uint32, error) {
	var instant uint32
	ret := zesPowerGetUsage(z.tc, z.handle, &instant, nil)
	return instant, ret.ToError()
}

// GetLimitsExt wraps the zesPowerGetLimitsExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/power.html#zespowergetlimitsext
func (z *Power) GetLimitsExt() ([]PowerLimitExtDesc, error) {
	count := uint32(0)
	if ret := zesPowerGetLimitsExt(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	limits := make([]PowerLimitExtDesc, count)
	ret := zesPowerGetLimitsExt(z.tc, z.handle, &count, limits)
	limits = internal.TrimToCount(limits, count)
	return limits, ret.ToError()
}

// SetLimitsExt wraps the zesPowerSetLimitsExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/power.html#zespowersetlimitsext
func (z *Power) SetLimitsExt(limits []PowerLimitExtDesc) error {
	count := uint32(len(limits))
	ret := zesPowerSetLimitsExt(z.tc, z.handle, &count, limits)
	return ret.ToError()
}

// GetLimitsExt2 wraps the zesPowerGetLimitsExt2 function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowergetlimitsext2
// Returns the power limit in milliwatts for the power domain.
func (z *Power) GetLimitsExt2() (uint32, error) {
	var limit uint32
	ret := zesPowerGetLimitsExt2(z.tc, z.handle, &limit)
	return limit, ret.ToError()
}

// SetLimitsExt2 wraps the zesPowerSetLimitsExt2 function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/power.html#zespowersetlimitsext2
// Sets the power limit in milliwatts for the power domain.
func (z *Power) SetLimitsExt2(limitMw uint32) error {
	ret := zesPowerSetLimitsExt2(z.tc, z.handle, limitMw)
	return ret.ToError()
}

// EnumPsus wraps the zesDeviceEnumPsus function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumpsus
func (z *Device) EnumPsus() ([]*Psu, error) {
	count := uint32(0)
	if ret := zesDeviceEnumPsus(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]psuHandle, count)
	ret := zesDeviceEnumPsus(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Psu](handles, z), ret.ToError()
}

// GetProperties wraps the zesPsuGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/psu.html#zespsugetproperties
func (z *Psu) GetProperties() (PsuProperties, error) {
	var props PsuProperties
	ret := zesPsuGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetState wraps the zesPsuGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/psu.html#zespsugetstate
func (z *Psu) GetState() (PsuState, error) {
	var state PsuState
	ret := zesPsuGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// EnumRasErrorSets wraps the zesDeviceEnumRasErrorSets function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumraserrorsets
func (z *Device) EnumRasErrorSets() ([]*Ras, error) {
	count := uint32(0)
	if ret := zesDeviceEnumRasErrorSets(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]rasHandle, count)
	ret := zesDeviceEnumRasErrorSets(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Ras](handles, z), ret.ToError()
}

// GetProperties wraps the zesRasGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/ras.html#zesrasgetproperties
func (z *Ras) GetProperties() (RasProperties, error) {
	var props RasProperties
	ret := zesRasGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetConfig wraps the zesRasGetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/ras.html#zesrasgetconfig
func (z *Ras) GetConfig() (RasConfig, error) {
	var config RasConfig
	ret := zesRasGetConfig(z.tc, z.handle, &config)
	return config, ret.ToError()
}

// SetConfig wraps the zesRasSetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/ras.html#zesrassetconfig
func (z *Ras) SetConfig(config *RasConfig) error {
	ret := zesRasSetConfig(z.tc, z.handle, config)
	return ret.ToError()
}

// GetState wraps the zesRasGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/ras.html#zesrasgetstate
func (z *Ras) GetState(resetCounters bool) (RasState, error) {
	var state RasState
	ret := zesRasGetState(z.tc, z.handle, boolToByte(resetCounters), &state)
	return state, ret.ToError()
}

// EnumSchedulers wraps the zesDeviceEnumSchedulers function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumschedulers
func (z *Device) EnumSchedulers() ([]*Scheduler, error) {
	count := uint32(0)
	if ret := zesDeviceEnumSchedulers(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]schedHandle, count)
	ret := zesDeviceEnumSchedulers(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Scheduler](handles, z), ret.ToError()
}

// GetProperties wraps the zesSchedulerGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulergetproperties
func (z *Scheduler) GetProperties() (SchedProperties, error) {
	var props SchedProperties
	ret := zesSchedulerGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetCurrentMode wraps the zesSchedulerGetCurrentMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulergetcurrentmode
func (z *Scheduler) GetCurrentMode() (SchedMode, error) {
	var mode SchedMode
	ret := zesSchedulerGetCurrentMode(z.tc, z.handle, &mode)
	return mode, ret.ToError()
}

// GetTimeoutModeProperties wraps the zesSchedulerGetTimeoutModeProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulergettimeoutmodeproperties
func (z *Scheduler) GetTimeoutModeProperties(getDefaults bool) (SchedTimeoutProperties, error) {
	var props SchedTimeoutProperties
	ret := zesSchedulerGetTimeoutModeProperties(z.tc, z.handle, boolToByte(getDefaults), &props)
	return props, ret.ToError()
}

// GetTimesliceModeProperties wraps the zesSchedulerGetTimesliceModeProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulergettimeslicemodeproperties
func (z *Scheduler) GetTimesliceModeProperties(getDefaults bool) (SchedTimesliceProperties, error) {
	var props SchedTimesliceProperties
	ret := zesSchedulerGetTimesliceModeProperties(z.tc, z.handle, boolToByte(getDefaults), &props)
	return props, ret.ToError()
}

// SetTimeoutMode wraps the zesSchedulerSetTimeoutMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulersettimeoutmode
func (z *Scheduler) SetTimeoutMode(properties *SchedTimeoutProperties) (bool, error) {
	var needReload byte
	ret := zesSchedulerSetTimeoutMode(z.tc, z.handle, properties, &needReload)
	return needReload != 0, ret.ToError()
}

// SetTimesliceMode wraps the zesSchedulerSetTimesliceMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulersettimeslicemode
func (z *Scheduler) SetTimesliceMode(properties *SchedTimesliceProperties) (bool, error) {
	var needReload byte
	ret := zesSchedulerSetTimesliceMode(z.tc, z.handle, properties, &needReload)
	return needReload != 0, ret.ToError()
}

// SetExclusiveMode wraps the zesSchedulerSetExclusiveMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/scheduler.html#zesschedulersetexclusivemode
func (z *Scheduler) SetExclusiveMode() (bool, error) {
	var needReload byte
	ret := zesSchedulerSetExclusiveMode(z.tc, z.handle, &needReload)
	return needReload != 0, ret.ToError()
}

// EnumStandbyDomains wraps the zesDeviceEnumStandbyDomains function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumstandbydomains
func (z *Device) EnumStandbyDomains() ([]*Standby, error) {
	count := uint32(0)
	if ret := zesDeviceEnumStandbyDomains(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]standbyHandle, count)
	ret := zesDeviceEnumStandbyDomains(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Standby](handles, z), ret.ToError()
}

// GetProperties wraps the zesStandbyGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/standby.html#zesstandbygetproperties
func (z *Standby) GetProperties() (StandbyProperties, error) {
	var props StandbyProperties
	ret := zesStandbyGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetMode wraps the zesStandbyGetMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/standby.html#zesstandbygetmode
func (z *Standby) GetMode() (StandbyPromoMode, error) {
	var mode StandbyPromoMode
	ret := zesStandbyGetMode(z.tc, z.handle, &mode)
	return mode, ret.ToError()
}

// SetMode wraps the zesStandbySetMode function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/standby.html#zesstandbysetmode
func (z *Standby) SetMode(mode StandbyPromoMode) error {
	ret := zesStandbySetMode(z.tc, z.handle, mode)
	return ret.ToError()
}

// EnumTemperatureSensors wraps the zesDeviceEnumTemperatureSensors function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/device.html#zesdeviceenumtemperaturesensors
func (z *Device) EnumTemperatureSensors() ([]*Temperature, error) {
	count := uint32(0)
	if ret := zesDeviceEnumTemperatureSensors(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]tempHandle, count)
	ret := zesDeviceEnumTemperatureSensors(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)
	return handlesToWrappers[Temperature](handles, z), ret.ToError()
}

// GetProperties wraps the zesTemperatureGetProperties function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/temperature.html#zestemperaturegetproperties
func (z *Temperature) GetProperties() (TempProperties, error) {
	var props TempProperties
	ret := zesTemperatureGetProperties(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// GetConfig wraps the zesTemperatureGetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/temperature.html#zestemperaturegetconfig
func (z *Temperature) GetConfig() (TempConfig, error) {
	var config TempConfig
	ret := zesTemperatureGetConfig(z.tc, z.handle, &config)
	return config, ret.ToError()
}

// SetConfig wraps the zesTemperatureSetConfig function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/temperature.html#zestemperaturesetconfig
func (z *Temperature) SetConfig(config *TempConfig) error {
	ret := zesTemperatureSetConfig(z.tc, z.handle, config)
	return ret.ToError()
}

// GetState wraps the zesTemperatureGetState function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/apis/temperature.html#zestemperaturegetstate
func (z *Temperature) GetState() (float64, error) {
	var state float64
	ret := zesTemperatureGetState(z.tc, z.handle, &state)
	return state, ret.ToError()
}

// EnumInfoLogs wraps the zesDriverEnumInfoLogsExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/driver.html#zesdriverenuminfologsext
//
// It returns core.RESULT_ERROR_UNSUPPORTED_FEATURE if the driver does not
// advertise the info logs extension.
func (z *Driver) EnumInfoLogs() ([]*InfoLog, error) {
	if !z.extensions.has(INFO_LOGS_EXT_NAME, uint32(INFO_LOGS_EXT_VERSION_CURRENT)) {
		return nil, core.RESULT_ERROR_UNSUPPORTED_FEATURE
	}

	count := uint32(0)
	if ret := zesDriverEnumInfoLogsExt(z.tc, z.handle, &count, nil); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	handles := make([]infoLogHandle, count)
	ret := zesDriverEnumInfoLogsExt(z.tc, z.handle, &count, handles)
	handles = internal.TrimToCount(handles, count)

	infoLogs := make([]*InfoLog, len(handles))
	for i, handle := range handles {
		infoLog := &InfoLog{}
		infoLog.setHandle(handle)
		infoLogs[i] = infoLog
	}
	return infoLogs, ret.ToError()
}

// GetProperties wraps the zesInfoLogGetPropertiesExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/info_log.html#zesinfologgetpropertiesext
func (z *InfoLog) GetProperties() (InfoLogExtProperties, error) {
	props := InfoLogExtProperties{stype: _STRUCTURE_TYPE_INFO_LOG_EXT_PROPERTIES}
	ret := zesInfoLogGetPropertiesExt(z.tc, z.handle, &props)
	return props, ret.ToError()
}

// CreateInstance wraps the zesInfoLogCreateInstanceExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/info_log.html#zesinfologcreateinstanceext
//
// It creates a collection instance of the info log, which collects records for
// the caller to read with InfoLogInstance.ReadWithMetadata. An empty
// instanceName selects the default, global buffer of the info log, which may be
// shared with other consumers and carry data from other sources. A named
// instance collects into a buffer of its own, which requires the
// IsNamedInstanceSupported property, and holds the name until the instance is
// deleted: creating another instance with the same name, in this or in another
// process, fails with core.RESULT_ERROR_HANDLE_OBJECT_IN_USE.
//
// The bufferSizeInKb argument requests the size of the collection buffer, in
// kilobytes. A zero value asks the driver to use its default size, and a
// non-zero one may be rounded to the closest size that the driver supports.
// The applied size is reported back in the BufferSizeInKb field of the
// returned instance.
//
// The instance must be deleted with InfoLogInstance.Delete when it is not
// needed anymore.
//
// NOTE: not thread-safe, must not be called from simultaneous threads.
func (z *InfoLog) CreateInstance(instanceName string, bufferSizeInKb uint32) (*InfoLogInstance, error) {
	desc := infoLogInstanceExtDesc{stype: _STRUCTURE_TYPE_INFO_LOG_INSTANCE_EXT_DESC, PBufferSizeInKb: &bufferSizeInKb}
	var pinner runtime.Pinner
	pinner.Pin(&bufferSizeInKb)
	defer pinner.Unpin()

	var handle infoLogInstanceHandle
	if ret := zesInfoLogCreateInstanceExt(z.tc, z.handle, instanceName, &desc, &handle); ret != core.RESULT_SUCCESS {
		return nil, ret.ToError()
	}
	instance := &InfoLogInstance{BufferSizeInKb: bufferSizeInKb}
	instance.setHandle(handle)
	return instance, nil
}

type infoLogCollectFunc func(traceCtx, infoLogInstanceHandle, uint64, *uint32, []byte, *uint32, []InfoLogMetadataExt,
	*InfoLogReadStatusExt) core.Result

// collect asks the collection instance what it holds and then reads (or peeks) that.
//
// NOTE/TODO: we could consider never returning RESULT_WARNING_DROPPED_DATA to
// the caller (we can make status.DroppedRecordCount reliable). That would
// simplify the error handling on that side. The only reason this was not done
// is that it can mask a driver bug that returns RESULT_WARNING_DROPPED_DATA
// with DroppedRecordCount=0 (that should never happen as unknown drop count is
// denoted by -1).
func (z *InfoLogInstance) collect(timeout time.Duration,
	collect infoLogCollectFunc) ([]InfoLogRecord, InfoLogReadStatusExt, error) {
	ms := internal.DurationToMillisecondsUint64(timeout)

	droppedRecordCount := func(ret core.Result, status InfoLogReadStatusExt) int64 {
		if ret == core.RESULT_SUCCESS {
			return 0
		}
		return status.DroppedRecordCount
	}

	// A query call (zero size or count) reports what the instance holds without
	// consuming it. It may report core.RESULT_WARNING_DROPPED_DATA, too.
	var size, count uint32
	// NOTE: the spec explicitly requires that the application must set stype
	status := InfoLogReadStatusExt{stype: _STRUCTURE_TYPE_INFO_LOG_READ_STATUS_EXT}
	queryRet := collect(z.tc, z.handle, ms, &size, nil, &count, nil, &status)
	status.DroppedRecordCount = droppedRecordCount(queryRet, status)
	if queryRet != core.RESULT_SUCCESS && queryRet != core.RESULT_WARNING_DROPPED_DATA {
		return nil, status, queryRet.ToError()
	}
	if count == 0 || size == 0 {
		return nil, status, queryRet.ToError()
	}
	queryDropped := status.DroppedRecordCount

	// NOTE: what the query above reports is a non-consuming snapshot, while the
	// call below consumes what it returns. I.e. records may arrive in between and
	// the buffers sized here do not account for them. That is harmless, a record
	// that does not fit is not consumed but left for the next call, which the
	// HasDataToRead field of the read status reports.
	buf := make([]byte, size)
	metadata := make([]InfoLogMetadataExt, count)
	for i := range metadata {
		// NOTE: the spec explicitly requires that the application must set stype for each element
		metadata[i].stype = _STRUCTURE_TYPE_INFO_LOG_METADATA_EXT
	}

	status = InfoLogReadStatusExt{stype: _STRUCTURE_TYPE_INFO_LOG_READ_STATUS_EXT}
	ret := collect(z.tc, z.handle, ms, &size, buf, &count, metadata, &status)
	readDropped := droppedRecordCount(ret, status)

	// Each call reports the drops since the previous one, so the counts add up.
	// A drop that the query could not count (-1) is reported by the read.
	switch {
	case queryDropped < 0:
		status.DroppedRecordCount = readDropped
	case readDropped < 0:
		status.DroppedRecordCount = -1
	default:
		status.DroppedRecordCount = queryDropped + readDropped
		if ret == core.RESULT_SUCCESS {
			// Propagate the warning from the query (if any)
			ret = queryRet
		}
	}
	if ret != core.RESULT_SUCCESS && ret != core.RESULT_WARNING_DROPPED_DATA {
		return nil, status, ret.ToError()
	}

	// The Offset and LengthOfData fields of the metadata locate each record in buf
	records := make([]InfoLogRecord, count)
	for i, meta := range metadata[:count] {
		end := int(meta.Offset) + int(meta.LengthOfData)
		if end > int(size) {
			return nil, status, fmt.Errorf(
				"invalid info log metadata from the driver: record %d at offset %d with length %d is outside the %d bytes read: %w",
				i, meta.Offset, meta.LengthOfData, size, core.RESULT_ERROR_UNKNOWN)
		}
		records[i] = InfoLogRecord{Metadata: meta, Data: buf[meta.Offset:end]}
	}
	return records, status, ret.ToError()
}

// ReadWithMetadata wraps the zesInfoLogInstanceReadWithMetadataExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/info_log_instance.html#zesinfologinstancereadwithmetadataext
//
// It reads the records that the collection instance holds, with their
// metadata, and the status of the read. Reading consumes the records, i.e.
// subsequent calls do not return the same records again.
//
// The timeout bounds the search for the records, it is not a wait for records
// to arrive: the driver returns as soon as it has searched what the instance
// holds. A zero timeout returns immediately, without searching, and a negative
// one searches everything that the instance holds. A timeout too short to reach
// the first record returns no records with HasDataToRead set, and retries with
// the same timeout may keep doing so: use a longer (or a negative) timeout then.
//
// The HasDataToRead field of the status tells whether the instance still holds
// records, e.g. because one of them did not fit in the read buffer, i.e.
// whether it is worth reading again. DroppedRecordCount counts the records
// dropped since the previous call. It is non-zero (or -1 for "unknown") only
// when data was dropped, also when an error is returned.
//
// A core.RESULT_ERROR_UNKNOWN error means that the driver located a record
// outside the data that it read, i.e. the metadata does not match the data.
//
// NOTE: not thread-safe, see the note on the InfoLogInstance type.
func (z *InfoLogInstance) ReadWithMetadata(timeout time.Duration) ([]InfoLogRecord, InfoLogReadStatusExt, error) {
	return z.collect(timeout, zesInfoLogInstanceReadWithMetadataExt)
}

// PeekWithMetadata wraps the zesInfoLogInstancePeekWithMetadataExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/info_log_instance.html#zesinfologinstancepeekwithmetadataext
//
// It is ReadWithMetadata without consuming the records: they are handed out
// again by the calls that follow. Peeking requires the IsPeekDataSupported
// property, otherwise it fails with core.RESULT_ERROR_UNSUPPORTED_FEATURE.
//
// A core.RESULT_ERROR_UNKNOWN error means that the driver located a record
// outside the data that it read, i.e. the metadata does not match the data.
//
// NOTE: not thread-safe, see the note on the InfoLogInstance type.
func (z *InfoLogInstance) PeekWithMetadata(timeout time.Duration) ([]InfoLogRecord, InfoLogReadStatusExt, error) {
	return z.collect(timeout, zesInfoLogInstancePeekWithMetadataExt)
}

// Delete wraps the zesInfoLogInstanceDeleteExt function:
// https://oneapi-src.github.io/level-zero-spec/level-zero/latest/sysman/api/extensions/info_log_instance.html#zesinfologinstancedeleteext
//
// It stops the collection into the instance and releases its resources,
// including the name that it held, if any. The records that the instance has
// not handed out are lost. No other call may be in progress on the instance,
// and it must not be used anymore after this, not even to delete it again.
func (z *InfoLogInstance) Delete() error {
	ret := zesInfoLogInstanceDeleteExt(z.tc, z.handle)
	return ret.ToError()
}
