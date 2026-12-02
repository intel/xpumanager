/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Whether the PCIe slot of a GPU can be power-cycled, which a cold reset does.
 */

#pragma once

#include <cstdint>
#include <string>

/**
 * @brief Whether xpu-smi can power-cycle the PCIe slot of a GPU
 */
enum class SlotPowerSupport : uint16_t
{
	Supported,		   ///< The root port has a power controller and supports hot-plug, and the slot has a power control
	NoPowerController, ///< The root port's Slot Capabilities lack Power Controller Present or Hot-Plug Capable
	NoSlotControl,	   ///< The system offers no power control for the slot that xpu-smi can use
	Unknown,		   ///< The root port or its Slot Capabilities could not be read
};

/**
 * @brief How the PCIe slot of a GPU can be power-cycled, as read from the slot's root port
 */
struct SlotPowerInfo
{
	std::string rootPortBdf;							  ///< The root port read; empty when none was found
	std::string powerControl;							  ///< Power control looked for, e.g. a sysfs file; or empty
	uint32_t physicalSlot = 0;							  ///< Slot Capabilities: Physical Slot Number
	SlotPowerSupport support = SlotPowerSupport::Unknown; ///< The verdict
	bool powerController = false;						  ///< Slot Capabilities: Power Controller Present
	bool hotPlugCapable = false;						  ///< Slot Capabilities: Hot-Plug Capable
};
