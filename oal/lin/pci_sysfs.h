/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "pci_class.h"
#include "pci_link.h"
#include "pci_sriov.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

/**
 * @brief Reads the PCI subsystem device ID of a device from sysfs
 *
 * This is the ID lspci prints after the subsystem vendor, e.g. 0x1115 in
 * "Subsystem: Intel Corporation Device [8086:1115]". @p bdf is validated as a
 * canonical address before being used as a path component, so a malformed value
 * cannot escape @p pciDevRoot.
 *
 * @param [in] bdf        PCI BDF address of the device, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @return The subsystem device ID, or std::nullopt when @p bdf is not a well-formed BDF
 *         or its subsystem_device attribute is missing or not a "0x"-prefixed 16-bit hex value
 */
[[nodiscard]] std::optional<uint16_t>
getPciSubsystemDeviceId(std::string_view bdf, const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices");

/**
 * @brief Whether @p bdf is an Intel GPU, from sysfs and the kernel's module aliases alone
 *
 * PCI class alone does not tell: data center GPUs such as CRI report "processing
 * accelerator" (0x12), the same class as the NPU. An Intel device is a GPU when it is
 * display class (0x03), or a GPU kernel driver (xe, i915) is bound to it or claims it
 * through modules.alias - the table udev and modprobe match a device's modalias
 * against. Needs no working driver, so it identifies a GPU whose driver failed to
 * initialize it or declared it wedged, and it follows the installed kernel's device
 * support instead of a list kept here.
 *
 * @param [in] bdf          PCI BDF address of the device, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot   sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @param [in] modulesAlias modules.alias to match against; empty means the running kernel's,
 *                          /lib/modules/<release>/modules.alias
 * @retval true   vendor is 0x8086, and the device is display class or xe/i915 is bound to or claims it
 * @retval false  otherwise, including a malformed @p bdf or unreadable attributes
 */
[[nodiscard]] bool isIntelGpu(std::string_view bdf, const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices",
							  const std::filesystem::path &modulesAlias = {});

/**
 * @brief The Device/Port Type field of the PCI Express capability in @p config
 *
 * @param [in] config  The start of a function's configuration space, as sysfs "config" returns it
 * @retval type     bits 7:4 of the PCI Express Capabilities register, e.g. 0x9 for a root complex
 *                  integrated endpoint and 0x0 for an endpoint
 * @retval nullopt  @p config is shorter than the header, has no capability list, or no
 *                  PCI Express capability within the bytes given
 */
[[nodiscard]] std::optional<std::uint8_t> pcieDeviceType(std::span<const std::uint8_t> config) noexcept;

/**
 * @brief Whether @p bdf is a root complex integrated device, such as an iGPU, from sysfs alone
 *
 * Reads the PCI Express Device/Port Type from config space, the spec's definition of an
 * integrated endpoint. That needs CAP_SYS_ADMIN past the first 64 bytes; without it, falls
 * back to topology: an integrated endpoint sits directly under its host bridge, a discrete
 * GPU behind a root port. Needs no driver.
 *
 * @param [in] bdf        PCI BDF address of the device, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @retval true   the device type is a root complex integrated endpoint, or without config space
 *                access, its parent in /sys/devices is a host bridge (pciDDDD:BB)
 * @retval false  otherwise, including a malformed @p bdf or a missing device
 */
[[nodiscard]] bool isRootComplexIntegrated(std::string_view bdf,
										   const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices");

/**
 * @brief Resets one PCI function through sysfs and has its driver probe it again
 *
 * Unbinds the bound driver, writes the function's reset attribute (the kernel
 * picks the method and saves and restores the config space), then binds the
 * driver again - the sequence compute-runtime uses for an FLR. The re-probe is
 * what clears a wedged xe device: a reset under a bound driver leaves the
 * driver's wedged state in place. Needs no Level Zero.
 *
 * @param [in] bdf        PCI BDF address of the device, in canonical DDDD:BB:DD.F form
 * @param [in] pciBusRoot sysfs PCI bus directory holding devices/ and drivers/ (override in tests)
 * @retval {}                         the kernel accepted the reset and the driver was bound again; a
 *                                    sysfs bind probes synchronously, so the device is up on return
 * @retval errc::invalid_argument     @p bdf is not a canonical BDF
 * @retval errc::not_supported        the device has no reset attribute: no method can reset it alone
 * @retval other                      the errno of the failed unbind, reset or bind, e.g. permission_denied
 */
[[nodiscard]] std::error_code resetPciFunction(std::string_view bdf,
											   const std::filesystem::path &pciBusRoot = "/sys/bus/pci");

/**
 * @brief The GPUs Level Zero reports, in the order xpu-smi numbers them, from sysfs alone
 *
 * Predicts xpu-smi's device indices without initializing Level Zero, so a command that
 * runs without the driver (amc) can number devices the same way the others do:
 *  - First the GPUs the compute runtime opens: bound to xe or i915 and with a DRM render
 *    node, the device files it discovers GPUs through. The Level Zero loader returns
 *    discrete GPUs before integrated ones (isRootComplexIntegrated()), and xpu-smi sets
 *    ZE_ENABLE_PCI_ID_DEVICE_ORDER, so each of those two groups is in PCI address order.
 *  - Then the GPUs in survivability mode: bound to xe and carrying its survivability_mode
 *    attribute. Only sysman reports them, and xpu-smi numbers them after the others, also
 *    in PCI address order.
 *
 * @param [in] pciDevRoot sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @return The BDFs, spelled as sysfs names the devices; empty when none are found or
 *         @p pciDevRoot cannot be read
 */
[[nodiscard]] std::vector<std::string>
listLevelZeroGpus(const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices");

/**
 * @brief Counts the GPUs listLevelZeroGpus() lists, without ordering them
 *
 * Reads only driver links and sysfs attributes, never config space: reading config space
 * resumes a runtime-suspended device and can block on one that does not respond, and this
 * runs before the watchdog is armed.
 *
 * @param [in] pciDevRoot sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @return The number of GPUs; 0 when none are found or @p pciDevRoot cannot be read
 */
[[nodiscard]] std::size_t countLevelZeroGpus(const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices");

/**
 * @brief Reads the PCI class code of a device from sysfs
 *
 * The kernel prints the class attribute as "0x" and six hex digits, base class first, e.g.
 * "0x030000" for a VGA compatible display controller. @p bdf is validated as a canonical
 * address before being used as a path component.
 *
 * @param [in] bdf        PCI BDF address of the device, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory; getPciClassCode(bdf) reads live sysfs
 * @return The class code, or std::nullopt when @p bdf is not a well-formed BDF or its class
 *         attribute is missing or malformed
 */
[[nodiscard]] std::optional<PciClassCode> getPciClassCode(std::string_view bdf,
														  const std::filesystem::path &pciDevRoot);

/**
 * @brief isPciVirtualFunction() against a given sysfs tree: a VF has a physfn link to its PF
 *
 * @param [in] bdf        PCI BDF address of the function, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory
 * @return Whether the function is a VF; std::nullopt when @p bdf is malformed or not in @p pciDevRoot
 */
[[nodiscard]] std::optional<bool> isPciVirtualFunction(std::string_view bdf, const std::filesystem::path &pciDevRoot);

/**
 * @brief listPciVirtualFunctions() against a given sysfs tree: follows the PF's virtfn<N> links
 *
 * @param [in] pfBdf      PCI BDF address of the physical function, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory
 * @return The VFs in VF number order; empty when @p pfBdf is malformed or has no VFs
 */
[[nodiscard]] std::vector<PciVirtualFunction> listPciVirtualFunctions(std::string_view pfBdf,
																	  const std::filesystem::path &pciDevRoot);

/**
 * @brief getRootPortMaxLink() against a given sysfs tree
 *
 * @param [in] bdf        PCI BDF address of the function, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory, whose entries link to the device tree
 * @return The root port's max_link_speed (as a generation) and max_link_width
 */
[[nodiscard]] PcieLinkMax getRootPortMaxLink(std::string_view bdf, const std::filesystem::path &pciDevRoot);

/**
 * @brief getPcieAtomicOps() against a given sysfs tree
 *
 * @param [in] bdf        PCI BDF address of the function, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory
 * @return The AtomicOp bits of the PCI Express capability in the config attribute, or std::nullopt
 */
[[nodiscard]] std::optional<PcieAtomicOps> getPcieAtomicOps(std::string_view bdf,
															const std::filesystem::path &pciDevRoot);

/**
 * @brief The PCI functions that a power cycle of a GPU's PCIe slot resets besides the GPU
 */
struct SlotPeers
{
	std::vector<std::string> others;   ///< Devices besides the GPU card, which a cold reset warns about
	std::vector<std::string> sameCard; ///< Functions of the GPU card itself, which a cold reset is meant to reset
};

/**
 * @brief Lists the PCI functions below the root port of a GPU, which a cold reset of its slot resets with it
 *
 * Walks the sysfs device tree below the GPU's root port: a slot power cycle resets everything
 * there. PCI-to-PCI bridges, the ports of switches, are walked through and not listed, and
 * neither is the GPU.
 *
 * A function is the card's own when it sits below the PCIe switch built into the GPU - the
 * upstream port of the GPU's downstream port, both of the GPU's vendor and below the root port -
 * has the GPU's vendor, is not a virtual function, and is neither display (0x03) nor processing
 * accelerator (0x12) class, so it is not a GPU. Examples are the HD audio controller of a BMG
 * card and the security controller of a CRI card. Any other function is another device, and so
 * is one whose attributes cannot be read.
 *
 * @param [in] gpuBdf     PCI BDF address of the GPU, in canonical DDDD:BB:DD.F form
 * @param [in] pciDevRoot sysfs PCI device directory (defaults to live sysfs; override in tests)
 * @return The functions, each list sorted by BDF; both lists are empty when @p gpuBdf is malformed
 *         or cannot be resolved, or when the GPU has no port above it
 */
[[nodiscard]] SlotPeers listSlotPeers(std::string_view gpuBdf,
									  const std::filesystem::path &pciDevRoot = "/sys/bus/pci/devices");
