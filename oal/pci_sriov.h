/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/** A virtual function of an SR-IOV physical function, as the OS reports it. */
struct PciVirtualFunction
{
	std::string bdf;	///< PCI address of the VF, in canonical DDDD:BB:DD.F form
	uint32_t vfNumber;	///< 1-based VF number, as vGPU commands number them
	std::string driver; ///< Bound kernel driver (e.g. "xe", "vfio-pci"); empty when none is bound
};

/**
 * @brief Whether a PCI function is an SR-IOV virtual function, from the OS alone.
 *
 * The function number does not tell: VFs past the first few, or with ARI, can have function 0.
 *
 * @param[in] bdf PCI address of the function, in canonical DDDD:BB:DD.F form.
 *
 * @retval true    The function is a VF.
 * @retval false   The function is not a VF.
 * @retval nullopt The OS cannot tell, e.g. @p bdf is malformed or names no PCI function.
 */
[[nodiscard]] std::optional<bool> isPciVirtualFunction(std::string_view bdf);

/**
 * @brief Lists the enabled virtual functions of an SR-IOV physical function, from the OS alone.
 *
 * Needs no driver bound to the VFs, so it lists VFs that Level Zero does not report, such as
 * ones bound to vfio-pci for a virtual machine.
 *
 * @param[in] pfBdf PCI address of the physical function, in canonical DDDD:BB:DD.F form.
 *
 * @return The VFs in VF number order; empty when there are none or the OS does not report them.
 */
[[nodiscard]] std::vector<PciVirtualFunction> listPciVirtualFunctions(std::string_view pfBdf);
