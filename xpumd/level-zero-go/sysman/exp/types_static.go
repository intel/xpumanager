// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
//

package exp

import (
	"github.com/intel/level-zero-go/internal/trace"
	"github.com/intel/level-zero-go/sysman"
)

// Device provides access to the experimental (Exp) device level Sysman API.
// The stable device API is available through the embedded sysman.Device.
type Device struct {
	*sysman.Device
	// handle is the Level Zero handle of the embedded sysman.Device, re-typed
	// for this package (cgo types are package-specific).
	handle deviceHandle
	// self wraps the sysman.Device without a trace context, also in the copies made by WithContext
	self *Device
}

// NewDevice returns a Device wrapping a sysman.Device instance, giving
// access to the experimental (Exp) device level Sysman API functionality.
// Returns nil if sysDevice is nil.
func NewDevice(sysDevice *sysman.Device) *Device {
	if sysDevice == nil {
		return nil
	}
	h := deviceHandle(sysDevice.Handle())
	// self has no trace context, so neither has the Device() of the enumerated VFs
	self := &Device{Device: sysDevice.WithoutTraceContext(), handle: h}
	self.self = self
	if sysDevice == self.Device {
		return self
	}
	return &Device{Device: sysDevice, handle: h, self: self}
}

// expWrapper is the set of the wrapper types, see WithContext. It keeps out types that embed a wrapper.
type expWrapper interface {
	Device | Ras | VirtualFunction
}

// Ras provides access to the experimental (Exp) RAS Sysman API functionality.
// The stable RAS API is available through the embedded sysman.Ras.
type Ras struct {
	*sysman.Ras
	// handle is the Level Zero handle of the embedded sysman.Ras, re-typed for
	// this package (cgo types are package-specific).
	handle rasHandle
}

// NewRas returns a Ras wrapping a sysman.Ras instance, giving
// access to the experimental (Exp) RAS Sysman API functionality.
// Returns nil if sysRas is nil.
func NewRas(sysRas *sysman.Ras) *Ras {
	if sysRas == nil {
		return nil
	}
	return &Ras{Ras: sysRas, handle: rasHandle(sysRas.Handle())}
}

// VirtualFunction is a VF (virtual function) enabled on the (PF) device.
// There is no stable-API counterpart to embed: VF management is exclusively
// an experimental API.
type VirtualFunction struct {
	// tc is first as a trailing zero-size field (untagged builds) would add padding
	tc     trace.Ctx
	handle vfHandle
	device *Device
}

// Device returns the (PF) device the VF is enabled on.
func (w *VirtualFunction) Device() *Device {
	return w.device
}
