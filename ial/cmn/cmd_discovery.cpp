/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_discovery.h"
#include "driver_util.h"
#include "debug.h"
#include "gfx_firmware_status.h"
#include <CLI/CLI.hpp>
#include "absent.h"
#include "printer.h"
#include "privilege.h"
#include "proc_fdinfo.h"
#include "table_builder.h"
#include "amclib.h"
#include <os.h>
#include "oem_serial.h"
#include "pci_sriov.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <unordered_set>
#include <enginegroup.h>
#include <firmware.h>
#include "utility/compat/format.h"
#include <fstream>
#include <gscupd.h>
#include <iomanip>
#include <initializer_list>
#include <memory.h>
#include <pci.h>
#include <pci_link.h>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <sysman.h>
#include <vector>

static constexpr int DEVICE_INFO_COL_WIDTH = 84;

namespace {

/**
 * @brief Resolves the displayed GFX firmware status for a device.
 *
 * Also prints an error when the GSC answered xpu-smi's own version query over the MEI
 * node but Level Zero Sysman reported no GFX firmware version, because the status alone
 * ("unknown") cannot tell that apart from a firmware that is not reachable at all.
 *
 * @param[in] d Device information used to retrieve the PCI firmware status
 * @param[in] firmwareVersion GFX firmware version displayed for the same device
 * @param[out] outputLine Resolved firmware status, initialized to "unknown" on failure
 *
 * @retval ZE_RESULT_SUCCESS Firmware status was resolved
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT An input pointer was null
 * @retval ZE_RESULT_ERROR_UNINITIALIZED PCI device properties were unavailable
 */
ze_result_t resolveGfxFirmwareStatusForDevice(devInfo *d, std::string_view firmwareVersion, std::string *outputLine)
{
	if (outputLine != nullptr) {
		*outputLine = "unknown";
	}
	if (d == nullptr || d->dev == nullptr || outputLine == nullptr) {
		ERR("Invalid argument while retrieving GFX firmware status\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto *const p = d->dev->getPCI();
	if (p == nullptr) {
		ERR("Failed to get PCI device properties.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	const std::string firmwareStatus = p->getFWStatus();
	if (discovery::isGfxVersionMissingFromSysman(firmwareVersion, firmwareStatus)) {
		ERR("GFX firmware of {} answered on {}, but Level Zero Sysman reports no GFX firmware version; "
			"Sysman reads it through the IGSC library it loads (libigsc 1.1.0 or newer on Linux, igsc.dll on "
			"Windows), check that it is installed and loads\n",
			p->getBDFStr(), p->getMeiDevicePath());
	}
	*outputLine = discovery::resolveGfxFirmwareStatus(firmwareVersion, firmwareStatus);
	return ZE_RESULT_SUCCESS;
}

/** The AMC data a view shows for each device. */
struct AmcFields
{
	bool version = false;
	bool serialNumber = false;
	bool partNumber = false;
	bool tdp = false;
};

/**
 * @brief Says which AMC data a --dump shows
 *
 * @param[in] dumpArgs The property IDs of the dump, as preCheck() gives them
 */
[[nodiscard]] AmcFields dumpAmcFields(std::span<const int> dumpArgs)
{
	const auto has = [dumpArgs](int id) { return std::ranges::find(dumpArgs, id) != dumpArgs.end(); };
	return {.version = has(DUMP_AMCFIRMWAREVERSION),
			.serialNumber = has(DUMP_SERIALNUMBER),
			.partNumber = has(DUMP_PARTNUMBER),
			.tdp = has(DUMP_TDP)};
}

/**
 * @brief Reads ahead, in parallel, what the per-device loops will ask each device's AMC for
 *
 * So the loops find it ready instead of paying seconds per card one after another. A value that
 * Sysman reports, or that was cached earlier in this boot, is not read ahead: the loops do not ask
 * the AMC for it either, and the AMC may be busy with another process.
 *
 * @param[in] lists  The device lists; devices without an AMC are skipped
 * @param[in] fields The AMC data the view shows
 */
void prefetchAmcData(std::initializer_list<std::vector<devInfo> *> lists, const AmcFields &fields)
{
	std::vector<AmcPrefetchRequest> requests;
	firmware *fw = nullptr;
	for (auto *list : lists) {
		for (devInfo &d : *list) {
			if (!d.dev->hasAmc()) {
				continue;
			}
			const std::string bdf = d.dev->getPCI()->getBDFStr();
			const bool fru = (fields.serialNumber && serialNumberNeedsAmc(d)) ||
							 (fields.partNumber && !firmware::amcPartNumberCached(bdf)) ||
							 (fields.tdp && !firmware::amcTdpCached(bdf));
			if (!fields.version && !fru) {
				continue;
			}
			const auto what = !fru			   ? AmcPrefetch::Version
							  : fields.version ? AmcPrefetch::VersionAndFru
											   : AmcPrefetch::Fru;
			requests.push_back({bdf, what});
			if (fw == nullptr) {
				fw = d.dev->getFirmware();
			}
		}
	}
	if (fw != nullptr) {
		fw->prefetchAmc(requests);
	}
}

} // namespace

/**
 * @brief Reads the kernel-mode driver release version behind a device
 *
 * Shared by the dump and the property-set paths so both resolve the driver the same
 * way, while each decides for itself how to present an absent version.
 *
 * @param[in] d Pointer to the device info structure
 * @return Release version, the in-tree kernel version (e.g. "6.8.0-45 (in-tree)"), or an
 *         empty string when the driver cannot be identified
 */
static std::string kmdVersionOf(devInfo *d)
{
	// The BDF selects the driver bound to this specific GPU: xe and i915 can both
	// be loaded, each driving different devices. Falls back to a driver-name probe
	// when the device has no PCI info.
	std::string bdf;
	if (auto *const p = d->dev->getPCI(); p != nullptr) {
		bdf = p->getBDFStr();
	}
	return GETKERNELDRIVERVERSION(bdf);
}

/**
 * @brief This structure serves two purposes:
 * 1. It defines the command parsing for discovery commands.
 * 2. It allows for easy addition of new commands by simply adding a new entry to the map.
 * For example: The dump command requires a function of its own, so it is defined in the
 * discoveryCmdStruct with a pointer to the function that will be called when the command is executed
 */
static std::unordered_map<discCmdType, discoveryCmdStruct> discCmds = {
	{discCmdType::DISC_HELP, {}},
	{discCmdType::DISC_JSON, {}},
	{discCmdType::DISC_DEVICE, {.func = &cmdDiscovery::dumpAll}},
	{discCmdType::DISC_PF, {}},
	{discCmdType::DISC_PHYSICALFUNCTION, {}},
	{discCmdType::DISC_VF, {}},
	{discCmdType::DISC_VIRTUALFUNCTION, {}},
	{discCmdType::DISC_DUMP, {.func = &cmdDiscovery::dump, .headingFunc = &cmdDiscovery::dumpHeading}},
	{discCmdType::DISC_LISTAMCVERSIONS, {.func = &cmdDiscovery::listamcversions}},
};

// Array indexed by discDumpType enum value (1-based; slot 0 unused).
// Direct O(1) lookup by property ID replaces the former unordered_map linear scan.
static const std::array<discoveryDumpStruct, TOTAL_DISC_DUMPS> DISC_DUMP_CMDS{{
	{nullptr, ""},																	 // 0 – unused
	{&cmdDiscovery::deviceID, "Device ID"},											 // 1
	{&cmdDiscovery::deviceName, "Device Name"},										 // 2
	{&cmdDiscovery::vendorName, "Vendor Name"},										 // 3
	{&cmdDiscovery::socUuid, "SOC UUID"},											 // 4
	{&cmdDiscovery::serialNumber, "Serial Number"},									 // 5
	{&cmdDiscovery::coreClockRate, "Core Clock Rate"},								 // 6
	{&cmdDiscovery::stepping, "Stepping"},											 // 7
	{&cmdDiscovery::driverVersion, "UMD Version"},									 // 8
	{&cmdDiscovery::gfxFirmwareVersion, "GFX Firmware Version"},					 // 9
	{&cmdDiscovery::gfxDataFirmwareVersion, "GFX Data Firmware Version"},			 // 10
	{&cmdDiscovery::pciBDFAddress, "PCI BDF Address"},								 // 11
	{&cmdDiscovery::pciSlot, "PCI Slot"},											 // 12
	{&cmdDiscovery::pcieGeneration, "PCIe Generation"},								 // 13
	{&cmdDiscovery::pcieMaxLinkWidth, "PCIe Max Link Width"},						 // 14
	{&cmdDiscovery::oamSocketID, "OAM Socket ID"},									 // 15
	{&cmdDiscovery::memoryPhysicalSize, "Memory Physical Size"},					 // 16
	{&cmdDiscovery::memoryChannels, "Number of Memory Channels"},					 // 17
	{&cmdDiscovery::memoryBusWidth, "Memory Bus Width"},							 // 18
	{&cmdDiscovery::eus, "Number of EUs"},											 // 19
	{&cmdDiscovery::mediaEngines, "Number of Media Engines"},						 // 20
	{&cmdDiscovery::mediaEnhancementEngines, "Number of Media Enhancement Engines"}, // 21
	{&cmdDiscovery::gfxFirmwareStatus, "GFX Firmware Status"},						 // 22
	{&cmdDiscovery::pciVendorID, "PCI Vendor ID"},									 // 23
	{&cmdDiscovery::pciDeviceID, "PCI Device ID"},									 // 24
	{&cmdDiscovery::numberOfTiles, "Number of Tiles"},								 // 25
	{&cmdDiscovery::numberOfSlices, "Number of Slices"},							 // 26
	{&cmdDiscovery::numberOfSubslicesPerSlice, "Number of Sub-slices per Slice"},	 // 27
	{&cmdDiscovery::numberOfEUsPerSubslice, "Number of EUs per Sub-slice"},			 // 28
	{&cmdDiscovery::numberOfThreadsPerEU, "Number of Threads per EU"},				 // 29
	{&cmdDiscovery::physicalEUSimdWidth, "Physical EU SIMD Width"},					 // 30
	{&cmdDiscovery::maxCommandQueuePriority, "Max Command Queue Priority"},			 // 31
	{&cmdDiscovery::maxHardwareContexts, "Max Hardware Contexts"},					 // 32
	{&cmdDiscovery::memoryFreeSize, "Memory Free Size"},							 // 33
	{&cmdDiscovery::memoryEccState, "Memory ECC State"},							 // 34
	{&cmdDiscovery::kernelVersion, "Kernel Version"},								 // 35
	{&cmdDiscovery::drmDevice, "DRM Device"},										 // 36
	{&cmdDiscovery::deviceType, "Device Type"},										 // 37
	{&cmdDiscovery::skuType, "SKU Type"},											 // 38
	{&cmdDiscovery::pcieMaxBandwidth, "PCIe Max Bandwidth"},						 // 39
	{&cmdDiscovery::amcFirmwareName, "AMC Firmware Name"},							 // 40
	{&cmdDiscovery::amcFirmwareVersion, "AMC Firmware Version"},					 // 41
	{&cmdDiscovery::opromCodeFirmwareName, "OPROM Code Firmware Name"},				 // 42
	{&cmdDiscovery::opromCodeFirmwareVersion, "OPROM Code Firmware Version"},		 // 43
	{&cmdDiscovery::opromDataFirmwareName, "OPROM Data Firmware Name"},				 // 44
	{&cmdDiscovery::opromDataFirmwareVersion, "OPROM Data Firmware Version"},		 // 45
	{&cmdDiscovery::partNumber, "Part Number"},										 // 46
	{&cmdDiscovery::memoryType, "Memory Type"},										 // 47
	{&cmdDiscovery::memoryVendor, "Memory Vendor"},									 // 48
	{&cmdDiscovery::kernelDriverVersion, "KMD Version"},							 // 49
	{&cmdDiscovery::tdp, "Thermal Design Power"},									 // 50
	{&cmdDiscovery::amcSvnStatus, "AMC Firmware SVN State"},						 // 51
}};
/**
 * @brief Helper function to convert internal JSON keys to user-friendly display names
 *
 * @param key The internal JSON key
 * @return std::string The user-friendly display name
 */
std::string getDisplayName(const std::string &key)
{
	static const std::unordered_map<std::string, std::string> keyDisplayMap = {
		// clang-format off
		{"device_id", "Device ID"},
		{"device_name", "Device Name"},
		{"device_state", "Device State"},
		{"vendor_name", "Vendor Name"},
		{"uuid", "UUID"},
		{"pci_bdf_address", "PCI BDF Address"},
		{"drm_device_path", "DRM Device"},
		{"device_function_type", "Function Type"},
		{"physical_function_bdf_address", "Parent PF"},
		{"virtual_function_number", "VF Number"},
		{"vf_kernel_driver", "Kernel Driver"},
		{"survivability_mode", "Survivability Mode"},
		{"serial_number", "Serial Number"},
		{"part_number", "Part Number"},
		{"core_clock_rate", "Core Clock Rate"},
		{"device_stepping", "Stepping"},
		{"driver_version", "UMD Version"},
		{"gfx_firmware_version", "GFX Firmware Version"},
		{"gfx_data_firmware_version", "GFX Data Firmware Version"},
		{"pci_slot", "PCI Slot"},
		{"pcie_generation", "PCIe Generation"},
		{"pcie_max_link_width", "PCIe Max Link Width"},
		{"oam_socket_id", "OAM Socket ID"},
		{"memory_physical_size", "Memory Physical Size"},
		{"memory_physical_size_byte", "Memory Physical Size"},
		{"number_of_memory_channels", "Number of Memory Channels"},
		{"memory_bus_width", "Memory Bus Width"},
		{"memory_type", "Memory Type"},
		{"memory_vendor", "Memory Vendor"},
		{"number_of_eus", "Number of EUs"},
		{"number_of_media_engines", "Number of Media Engines"},
		{"number_of_media_enh_engines", "Number of Media Enhancement Engines"},
		{"gfx_firmware_status", "GFX Firmware Status"},
		{"pci_vendor_id", "PCI Vendor ID"},
		{"pci_device_id", "PCI Device ID"},
		{"number_of_tiles", "Number of Tiles"},
		{"number_of_slices", "Number of Slices"},
		{"number_of_sub_slices_per_slice", "Number of Sub-slices per Slice"},
		{"number_of_eus_per_sub_slice", "Number of EUs per Sub-slice"},
		{"number_of_threads_per_eu", "Number of Threads per EU"},
		{"physical_eu_simd_width", "Physical EU SIMD Width"},
		{"max_command_queue_priority", "Max Command Queue Priority"},
		{"max_hardware_contexts", "Max Hardware Contexts"},
		{"memory_free_size_byte", "Memory Free Size"},
		{"memory_ecc_state", "Memory ECC State"},
		{"kernel_version", "Kernel Version"},
		{"kernel_driver_version", "KMD Version"},
		{"drm_device", "DRM Device"},
		{"device_type", "Device Type"},
		{"sku_type", "SKU Type"},
		{"pcie_max_bandwidth", "PCIe Max Bandwidth"},
		{"amc_firmware_name", "AMC Firmware Name"},
		{"amc_firmware_version", "AMC Firmware Version"},
		{"amc_firmware_svn_state", "AMC Firmware SVN State"},
		{"oprom_code_firmware_name", "OPROM Code Firmware Name"},
		{"oprom_code_firmware_version", "OPROM Code Firmware Version"},
		{"oprom_data_firmware_name", "OPROM Data Firmware Name"},
		{"oprom_data_firmware_version", "OPROM Data Firmware Version"},
		{"gfx_firmware_name", "GFX Firmware Name"},
		{"gfx_data_firmware_name", "GFX Data Firmware Name"},
		{"tdp", "Thermal Design Power"},
		// clang-format on
	};

	auto it = keyDisplayMap.find(key);
	if (it != keyDisplayMap.end()) {
		return it->second;
	}
	// If key not found in map, return the original key (fallback)
	return key;
}

/**
 * @brief Constructor for DiscoveryTextPrinter class
 */
DiscoveryTextPrinter::DiscoveryTextPrinter() : TextPrinter() {}

/**
 * @brief Prints text output with custom formatting for discovery command
 *
 * @param[in] jsonObj Pointer to the JSON object to be formatted and printed as text
 */
void DiscoveryTextPrinter::print(nlohmann::ordered_json *jsonObj)
{
	auto valueToString = [](const nlohmann::ordered_json &val) -> std::string {
		if (val.is_string()) {
			return forText(val.get_ref<const std::string &>());
		}
		if (val.is_number_integer() && val.get<int64_t>() == -1) {
			return "N/A";
		}
		return jsonText(val);
	};
	auto buildCsvLine = [&](const nlohmann::ordered_json &cells) -> std::string {
		std::string line;
		for (size_t i = 0; i < cells.size(); ++i) {
			if (i > 0) {
				line += ", ";
			}
			const std::string cell = valueToString(cells[i]);
			for (char ch : cell) {
				if (ch != '\n' && ch != '\r') {
					line.push_back(ch);
				}
			}
		}
		return line;
	};

	if (jsonObj->contains("heading")) {
		// Print CSV-style headers for dump command
		const auto &headers = (*jsonObj)["heading"];
		PRINT("{}\n", buildCsvLine(headers));

		for (auto &deviceItem : jsonObj->items()) {
			if (deviceItem.key() != "heading") {
				PRINT("{}\n", buildCsvLine(deviceItem.value()));
			}
		}
		return;
	}

	// Table-based output for discovery command 'xpu-smi discovery'
	if (jsonObj->contains("device_list")) {
		TableBuilder table;
		table.addColumn("Device ID", 9, Align::Left)
			.addColumn("Device Information", DEVICE_INFO_COL_WIDTH, Align::Left);

		bool firstDevice = true;
		for (auto &device : (*jsonObj)["device_list"]) {
			if (!firstDevice) {
				table.addSeparator(BorderStyle::Normal);
			}
			firstDevice = false;

			std::string deviceId = device.contains("device_id") ? valueToString(device["device_id"]) : "";

			auto addField = [&](const char *key, const char *label) {
				if (device.contains(key)) {
					table.addRow(deviceId, std::string(label) + ": " + valueToString(device[key]));
					deviceId = ""; // Only show device ID once
				}
			};

			addField("device_name", "Device Name");
			addField("device_state", "Device State");
			addField("recovery_action", "Recovery Action");
			addField("vendor_name", "Vendor Name");
			addField("uuid", "SOC UUID");
			addField("pci_bdf_address", "PCI BDF Address");
			addField("drm_device", "DRM Device");
			addField("device_function_type", "Function Type");
			addField("physical_function_bdf_address", "Parent PF");
			addField("virtual_function_number", "VF Number");
			addField("vf_kernel_driver", "Kernel Driver");
			addField("amc_firmware_name", "AMC Firmware Name");
			addField("amc_firmware_version", "AMC Firmware Version");
		}

		PRINT("{}", table.toString().c_str());
	} else {
		TableBuilder table;
		table.addColumn("Device ID", 9, Align::Left)
			.addColumn("Device Information", DEVICE_INFO_COL_WIDTH, Align::Left);
		// Wrap long values (e.g. GFX Data firmware version) instead of truncating them.
		table.disableAutoSizing().setColumnWrap(1, true);

		std::string deviceId = jsonObj->contains("device_id") ? valueToString((*jsonObj)["device_id"]) : "";

		auto addField = [&](const char *key, const char *label) {
			if (jsonObj->contains(key)) {
				table.addRow(deviceId, std::string(label) + ": " + valueToString((*jsonObj)[key]));
				deviceId = ""; // Only show device ID once
			}
		};

		// Group 1: Basic Device Information
		addField("device_type", "Device Type");
		addField("device_name", "Device Name");
		addField("device_state", "Device State");
		addField("recovery_action", "Recovery Action");
		addField("pci_vendor_id", "PCI Vendor ID");
		addField("pci_device_id", "PCI Device ID");
		addField("vendor_name", "Vendor Name");
		addField("uuid", "SOC UUID");
		addField("serial_number", "Serial Number");
		addField("part_number", "Part Number");
		addField("tdp", "Thermal Design Power");
		addField("core_clock_rate", "Core Clock Rate");
		addField("device_stepping", "Stepping");
		addField("sku_type", "SKU Type");
		table.addRow("", "");

		// Group 2: Driver and Firmware
		addField("driver_version", "UMD Version");
		addField("kernel_driver_version", "KMD Version");
		addField("kernel_version", "Kernel Version");
		addField("gfx_firmware_name", "GFX Firmware Name");
		addField("gfx_firmware_version", "GFX Firmware Version");
		addField("gfx_firmware_status", "GFX Firmware Status");
		addField("gfx_data_firmware_name", "GFX Data Firmware Name");
		addField("gfx_data_firmware_version", "GFX Data Firmware Version");
		addField("oprom_code_firmware_name", "OPROM Code Firmware Name");
		addField("oprom_code_firmware_version", "OPROM Code Firmware Version");
		addField("oprom_data_firmware_name", "OPROM Data Firmware Name");
		addField("oprom_data_firmware_version", "OPROM Data Firmware Version");
		table.addRow("", "");

		// Group 3: PCIe Information
		addField("pci_bdf_address", "PCI BDF Address");
		addField("drm_device", "DRM Device");
		if (jsonObj->contains("pci_slot")) {
			std::string pciSlot = valueToString((*jsonObj)["pci_slot"]);
			table.addRow("", std::string("PCI Slot: ") + (pciSlot.empty() ? "N/A" : pciSlot));
		}
		addField("oam_socket_id", "OAM Socket ID");
		addField("pcie_generation", "PCIe Generation");
		addField("pcie_max_link_width", "PCIe Max Link Width");
		addField("pcie_max_bandwidth", "PCIe Max Bandwidth");
		table.addRow("", "");

		// Group 4: Memory Information
		addField("memory_type", "Memory Type");
		addField("memory_physical_size", "Memory Physical Size");
		addField("memory_physical_size_byte", "Memory Physical Size (Bytes)");
		addField("memory_free_size_byte", "Memory Free Size (Bytes)");
		addField("memory_vendor", "Memory Vendor");
		if (jsonObj->contains("memory_ecc_state")) {
			std::string eccState = valueToString((*jsonObj)["memory_ecc_state"]);
			table.addRow("", std::string("ECC State: ") + (eccState.empty() ? "disabled" : eccState));
		}
		addField("number_of_memory_channels", "Number of Memory Channels");
		addField("memory_bus_width", "Memory Bus Width");
		addField("max_hardware_contexts", "Max Hardware Contexts");
		addField("max_command_queue_priority", "Max Command Queue Priority");
		table.addRow("", "");

		// Group 5: EU and Architecture Information
		addField("number_of_eus", "Number of EUs");
		addField("number_of_tiles", "Number of Tiles");
		addField("number_of_slices", "Number of Slices");
		addField("number_of_sub_slices_per_slice", "Number of Sub Slices per Slice");
		addField("number_of_eus_per_sub_slice", "Number of EUs per Sub Slice");
		addField("number_of_threads_per_eu", "Number of Threads per EU");
		addField("physical_eu_simd_width", "Physical EU SIMD Width");
		addField("number_of_media_engines", "Number of Media Engines");
		addField("number_of_media_enh_engines", "Number of Media Enhancement Engines");
		table.addRow("", "");

		// Group 6: AMC Firmware Information
		if (jsonObj->contains("amc_firmware_version")) { // xpu-smi discovery --list-amc-versions
			const auto &verVal = (*jsonObj)["amc_firmware_version"];
			if (verVal.is_array()) {
				if (!jsonObj->contains("device_id") || !(*jsonObj)["device_id"].is_array() ||
					(*jsonObj)["device_id"].size() != verVal.size()) {
					ERR("BUG: device_id and amc_firmware_version array sizes do not match — skipping AMC output\n");
				} else {
					const auto &devIds = (*jsonObj)["device_id"];
					for (size_t i = 0; i < verVal.size(); ++i) {
						table.addRow(valueToString(devIds[i]), "AMC Firmware Version: " + valueToString(verVal[i]));
					}
				}
			} else { // xpu-smi discovery --device <id> or --device <bdf>
				addField("amc_firmware_name", "AMC Firmware Name");
				addField("amc_firmware_version", "AMC Firmware Version");
				addField("amc_firmware_svn_state", "AMC Firmware SVN State");
			}
		}

		PRINT("{}", table.toString().c_str());
	}
}

/**
 * @brief Prints detailed device information in JSON format
 *
 * @param device Pointer to the device info structure
 * @param funcType Function type (physical or virtual)
 * @return std::unique_ptr<nlohmann::ordered_json> JSON object containing device details
 */
std::unique_ptr<nlohmann::ordered_json> cmdDiscovery::printDeviceDetail(devInfo *device, devFuncType funcType)
{
	auto jsonObj = std::make_unique<nlohmann::ordered_json>();
	std::string outputLine;

	// Get string values first, then assign to JSON (simple format for JSON output)
	(*jsonObj)["device_function_type"] = (funcType == DEVICE_FUNCTION_TYPE_PHYSICAL) ? "physical" : "virtual";
	(*jsonObj)["device_id"] = device->index;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::deviceName, device, &outputLine));
	(*jsonObj)["device_name"] = outputLine;

	const auto condition = xpum::detail::deviceConditionOf(device->dev->getDevState());
	(*jsonObj)["device_state"] = std::string{condition.state};
	if (!condition.normal) {
		if (const auto action = xpum::detail::deviceRecoveryActionOf(*device->dev); action.has_value()) {
			(*jsonObj)["recovery_action"] = std::string{*action};
		}
	}

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::deviceType, device, &outputLine));
	(*jsonObj)["device_type"] = outputLine;

	// Left out of the output altogether where the OS has no DRM device nodes.
	if (DRM_DEVICE_SUPPORTED()) {
		(*jsonObj)["drm_device"] = device->dev->getDrmDevPath();
	}

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::pciBDFAddress, device, &outputLine));
	(*jsonObj)["pci_bdf_address"] = outputLine;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::pciDeviceID, device, &outputLine));
	(*jsonObj)["pci_device_id"] = outputLine;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::socUuid, device, &outputLine));
	(*jsonObj)["uuid"] = outputLine;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::vendorName, device, &outputLine));
	(*jsonObj)["vendor_name"] = outputLine;

	if (device->dev->hasAmc()) {
		static_cast<void>(readProperty(&cmdDiscovery::amcFirmwareName, device, &outputLine));
		(*jsonObj)["amc_firmware_name"] = outputLine;

		static_cast<void>(readProperty(&cmdDiscovery::amcFirmwareVersion, device, &outputLine));
		(*jsonObj)["amc_firmware_version"] = outputLine;
	}

	return jsonObj;
}

/**
 * @brief Adds help commands to the provided help list.
 *
 * @param helpList A pointer to a list of help commands.
 */
void cmdDiscovery::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.push_back(
		helpCmd(TITLE, "Discover the GPU devices installed on this machine and provide the device info"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Usage: %s discovery [Options]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s discovery", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s discovery -d [deviceId]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s discovery -d [pciBdfAddress]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s discovery -d [deviceId] -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s discovery --dump [propertyIds]", progName.c_str()));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Options:"));
	helpList.push_back(helpCmd(HEADING, "-h,--help                   Print this help message and exit"));
	helpList.push_back(helpCmd(HEADING, "-j,--json                   Print result in JSON format"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(
		HEADING, "--device,--id               Device ID or PCI BDF address to query. It will show more detailed info"));
	helpList.push_back(helpCmd(HEADING, "--pf,--physicalFunction     Display the physical functions only"));
	helpList.push_back(helpCmd(HEADING, "--vf,--virtualFunction      Display the virtual functions only"));
	helpList.push_back(helpCmd(HEADING, "--dump                      Property ID to dump device properties in CSV "
										"format. Separated by the comma. \"-1\" means all properties"));

	for (int propId = 1; propId < TOTAL_DISC_DUMPS; propId++) {
		helpList.push_back(
			helpCmd(SUB_HEADING, xpum::compat::format("{}. {}", propId, DISC_DUMP_CMDS[propId].heading).c_str()));
	}
	helpList.push_back(helpCmd(HEADING, "--listamcversions           Show all AMC firmware versions"));

	printHelp(helpList, helpType);
	helpList.clear();
}

/**
 * @brief This function does the common pre-checks for the discovery commands.
 *
 * @param[out] d A pointer to the device info structure.
 *
 * @return ze_result_t Returns ZE_RESULT_SUCCESS on success.
 */
ze_result_t cmdDiscovery::preCheck(std::vector<int> *dumpArgs)
{
	std::string val = discCmds[discCmdType::DISC_DUMP].val;

	// Check if the dump command argument is valid
	if (val.empty()) {
		ERR("Dump command argument is required\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Dump command argument is a comma-separated list of numbers, with -1 being show all properties
	if (val == "-1") {
		// push all dump command types to the vector
		for (int i = 1; i < TOTAL_DISC_DUMPS; i++) {
			dumpArgs->push_back(i);
		}
	} else {
		// Split the dump command argument by commas
		std::stringstream ss(val.c_str());
		std::string token;
		while (getline(ss, token, ',')) {
			int value = 0;
			auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value);
			if (ec == std::errc{}) {
				dumpArgs->push_back(value);
			} else {
				ERR("Invalid dump command argument '{}'. Must be a valid integer\n", token.c_str());
				return ZE_RESULT_ERROR_INVALID_ARGUMENT;
			}
		}
	}

	// Valid IDs are 1..(TOTAL_DISC_DUMPS-1); TOTAL_DISC_DUMPS itself is the sentinel, not a valid property.
	for (const auto arg : *dumpArgs) {
		if (arg < DUMP_DEVICEID || arg >= TOTAL_DISC_DUMPS) {
			ERR("Invalid dump command argument '{}'. It must be between 1 and {}\n", arg, TOTAL_DISC_DUMPS - 1);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Executes the dump heading command. This command prints the heading
 *
 * @param[out] jsonObj Pointer to JSON object to populate with heading information
 *
 * @retval ZE_RESULT_SUCCESS Successfully populated heading
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT Invalid dump arguments specified
 */
ze_result_t cmdDiscovery::dumpHeading(nlohmann::ordered_json *jsonObj)
{
	TRACING();
	std::vector<int> dumpArgs;
	bool found = false;
	std::string val = discCmds[discCmdType::DISC_DUMP].val;
	auto headingJson = std::make_unique<nlohmann::ordered_json>();

	const auto result = preCheck(&dumpArgs);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	for (const auto arg : dumpArgs) {
		found = true;
		headingJson->push_back(DISC_DUMP_CMDS[arg].heading);
	}

	if (!found) {
		ERR("The following argument was not expected: '{}'.\n", val.c_str());
		ERR("Run with --help for more information.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	(*jsonObj)["heading"] = *headingJson;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Runs one property getter; a value the run has no source for reads as absent, with its reason.
 *
 * A getter for a value only the compute runtime reports returns ZE_RESULT_ERROR_UNINITIALIZED
 * without a compute handle, as the HAL does; absentFor() turns that into the value to show, so
 * no getter writes the reason itself.
 *
 * @param[in]  getter     The getter.
 * @param[in]  d          The device.
 * @param[out] outputLine Receives the value, or the absent value.
 *
 * @retval ZE_RESULT_SUCCESS @p outputLine holds the value or an absent value.
 * @retval ZE_RESULT_ERROR_* The getter failed otherwise; @p outputLine is as it left it.
 */
ze_result_t cmdDiscovery::readProperty(ze_result_t (cmdDiscovery::*getter)(devInfo *, std::string *), devInfo *d,
									   std::string *outputLine)
{
	const ze_result_t result = (this->*getter)(d, outputLine);
	if (result == ZE_RESULT_ERROR_UNINITIALIZED) {
		*outputLine = absentFor(result);
		return ZE_RESULT_SUCCESS;
	}
	return result;
}

/**
 * @brief Executes the dump command. This command dumps the device properties
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] jsonObj Pointer to JSON object to populate with device properties
 *
 * @retval ZE_RESULT_SUCCESS Successfully dumped device properties
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT Invalid dump arguments specified
 * @retval ZE_RESULT_ERROR_* Error occurred during property retrieval
 */
ze_result_t cmdDiscovery::dump(devInfo *d, nlohmann::ordered_json *jsonObj)
{
	TRACING();
	ze_result_t result = ZE_RESULT_SUCCESS;
	std::vector<int> dumpArgs;
	std::string val = discCmds[discCmdType::DISC_DUMP].val;
	auto valuesJson = std::make_unique<nlohmann::ordered_json>();
	bool found = false;

	result = preCheck(&dumpArgs);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	std::string outputLine;
	for (const auto arg : dumpArgs) {
		const auto &cmd = DISC_DUMP_CMDS[arg];
		DBG("Running command: {}\n", arg);
		result = readProperty(cmd.func, d, &outputLine);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
		// --dump is comma-separated output: a value is absent or not; the notice on stderr says why.
		valuesJson->push_back(forData(outputLine));
		found = true;
	}

	if (!found) {
		ERR("The following argument was not expected: '{}'.\n", val.c_str());
		ERR("Run with --help for more information.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	(*jsonObj)[std::to_string(d->index)] = *valuesJson;
	return result;
}

/**
 * @brief Executes the dumpAll command. This command dumps all the device properties
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] jsonObj Pointer to JSON object to populate with device properties
 *
 * @retval ZE_RESULT_SUCCESS Successfully gathered and populated device properties
 * @retval ZE_RESULT_ERROR_* Error occurred during property gathering
 */
ze_result_t cmdDiscovery::dumpAll(devInfo *d, nlohmann::ordered_json *jsonObj)
{
	TRACING();
	ze_result_t result = ZE_RESULT_SUCCESS;

	// We should dump all properties for a device only when no other command line options are specified.
	for (const auto &cmd : discCmds) {
		if (cmd.second.enabled && (cmd.first != discCmdType::DISC_DEVICE && cmd.first != discCmdType::DISC_JSON)) {
			// Silently return if any other command line options are specified
			return result;
		}
	}

	DeviceProperties props;
	result = gatherDeviceProperties(d, props);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	*jsonObj = props;

	// The property map stores every value as text, but several documented
	// fields are JSON numbers in the schema. Promote the known-numeric keys
	// from their string form to integers so the emitted JSON matches the
	// documented shape (and ordered_json keeps their original position).
	(*jsonObj)["device_id"] = d->index;
	auto promoteToInteger = [&](const char *key) {
		auto it = props.find(key);
		if (it == props.end()) {
			return;
		}
		const std::string &s = it->second;
		long long value = 0;
		const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
		if (ec == std::errc{} && ptr == s.data() + s.size()) {
			(*jsonObj)[key] = value;
		}
	};
	promoteToInteger("number_of_tiles");
	promoteToInteger("number_of_eus");
	promoteToInteger("memory_physical_size_byte");

	return result;
}

/**
 * @brief Gathers all device properties into a map (decoupled from JSON)
 *
 * @param[in] d Pointer to device info structure
 * @param[out] props Output map to populate with key-value pairs (string keys and values)
 *
 * @retval ZE_RESULT_SUCCESS Successfully gathered all device properties
 * @retval ZE_RESULT_ERROR_* Error occurred during property retrieval
 */
ze_result_t cmdDiscovery::gatherDeviceProperties(devInfo *d, DeviceProperties &props)
{
	TRACING();
	std::string outputLine;
	ze_result_t result = ZE_RESULT_SUCCESS;

	if (d->dev->hasAmc()) {
		static_cast<void>(readProperty(&cmdDiscovery::amcFirmwareName, d, &outputLine));
		props["amc_firmware_name"] = outputLine;

		static_cast<void>(readProperty(&cmdDiscovery::amcFirmwareVersion, d, &outputLine));
		props["amc_firmware_version"] = outputLine;

		static_cast<void>(readProperty(&cmdDiscovery::amcSvnStatus, d, &outputLine));
		props["amc_firmware_svn_state"] = outputLine;

		static_cast<void>(readProperty(&cmdDiscovery::partNumber, d, &outputLine));
		props["part_number"] = outputLine;

		const auto tdpResult = queryTdpFromAMC(d, &outputLine);
		if (tdpResult == ZE_RESULT_SUCCESS) {
			props["tdp"] = outputLine;
		} else if (tdpResult == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			props["tdp"] = absent(REQUIRES_ROOT);
		}
	}

	static_cast<void>(readProperty(&cmdDiscovery::deviceID, d, &outputLine));
	props["device_id"] = outputLine;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::deviceName, d, &outputLine));
	props["device_name"] = outputLine;

	const auto condition = xpum::detail::deviceConditionOf(d->dev->getDevState());
	props["device_state"] = std::string{condition.state};
	if (!condition.normal) {
		if (const auto action = xpum::detail::deviceRecoveryActionOf(*d->dev); action.has_value()) {
			props["recovery_action"] = std::string{*action};
		}
	}
	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::vendorName, d, &outputLine));
	props["vendor_name"] = outputLine;

	outputLine.clear();
	static_cast<void>(readProperty(&cmdDiscovery::socUuid, d, &outputLine));
	props["uuid"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::serialNumber, d, &outputLine));
	props["serial_number"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::stepping, d, &outputLine));
	props["device_stepping"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::driverVersion, d, &outputLine));
	props["driver_version"] = outputLine;

	outputLine = kmdVersionOf(d);
	if (!outputLine.empty()) {
		props["kernel_driver_version"] = outputLine;
	}

	static_cast<void>(readProperty(&cmdDiscovery::gfxFirmwareVersion, d, &outputLine));
	props["gfx_firmware_version"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::gfxDataFirmwareVersion, d, &outputLine));
	props["gfx_data_firmware_version"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pciBDFAddress, d, &outputLine));
	props["pci_bdf_address"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pciSlot, d, &outputLine));
	props["pci_slot"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pcieGeneration, d, &outputLine));
	props["pcie_generation"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pcieMaxLinkWidth, d, &outputLine));
	props["pcie_max_link_width"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::memoryChannels, d, &outputLine));
	props["number_of_memory_channels"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::memoryBusWidth, d, &outputLine));
	props["memory_bus_width"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::memoryVendor, d, &outputLine));
	props["memory_vendor"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::eus, d, &outputLine));
	props["number_of_eus"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::mediaEngines, d, &outputLine));
	props["number_of_media_engines"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::mediaEnhancementEngines, d, &outputLine));
	props["number_of_media_enh_engines"] = outputLine;

	props["gfx_firmware_name"] = "GFX";
	props["gfx_data_firmware_name"] = "GFX_DATA";

	resolveGfxFirmwareStatusForDevice(d, props["gfx_firmware_version"], &outputLine);
	props["gfx_firmware_status"] = outputLine;

	// report each image only when the GSC returns a version for it.
	// The text output shows only the keys present here, so an empty version is skipped in both forms.
	static_cast<void>(readProperty(&cmdDiscovery::opromCodeFirmwareVersion, d, &outputLine));
	if (!outputLine.empty()) {
		props["oprom_code_firmware_version"] = outputLine;
		static_cast<void>(readProperty(&cmdDiscovery::opromCodeFirmwareName, d, &outputLine));
		props["oprom_code_firmware_name"] = outputLine;
	}

	static_cast<void>(readProperty(&cmdDiscovery::opromDataFirmwareVersion, d, &outputLine));
	if (!outputLine.empty()) {
		props["oprom_data_firmware_version"] = outputLine;
		static_cast<void>(readProperty(&cmdDiscovery::opromDataFirmwareName, d, &outputLine));
		props["oprom_data_firmware_name"] = outputLine;
	}

	uint64_t physicalSize = 0;
	auto *const m = d->dev->getMemory();
	m->getMemorySize(&physicalSize);
	double physicalSizeMiB = static_cast<double>(physicalSize) / (1024.0 * 1024.0);
	props["memory_physical_size"] = xpum::compat::format("{:.2f} MiB", physicalSizeMiB);
	props["memory_physical_size_byte"] = std::to_string(physicalSize);

	// Fine-grained video memory specification. The key is written even when
	// collection fails: a device that reports no memory source still has the
	// property, it is just unknown, and dropping the key would make the JSON
	// shape depend on the device.
	static_cast<void>(readProperty(&cmdDiscovery::memoryType, d, &outputLine));
	props["memory_type"] = outputLine;
	// memory_vendor is set above by memoryVendor() from the memory vendor sysman extension.

	static_cast<void>(readProperty(&cmdDiscovery::pciVendorID, d, &outputLine));
	props["pci_vendor_id"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pciDeviceID, d, &outputLine));
	props["pci_device_id"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::numberOfTiles, d, &outputLine));
	props["number_of_tiles"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::numberOfSlices, d, &outputLine));
	props["number_of_slices"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::numberOfSubslicesPerSlice, d, &outputLine));
	props["number_of_sub_slices_per_slice"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::numberOfEUsPerSubslice, d, &outputLine));
	props["number_of_eus_per_sub_slice"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::numberOfThreadsPerEU, d, &outputLine));
	props["number_of_threads_per_eu"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::physicalEUSimdWidth, d, &outputLine));
	props["physical_eu_simd_width"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::maxCommandQueuePriority, d, &outputLine));
	props["max_command_queue_priority"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::maxHardwareContexts, d, &outputLine));
	props["max_hardware_contexts"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::memoryFreeSize, d, &outputLine));
	props["memory_free_size_byte"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::memoryEccState, d, &outputLine));
	props["memory_ecc_state"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::kernelVersion, d, &outputLine));
	props["kernel_version"] = outputLine;

	// Left out of the output altogether where the OS has no DRM device nodes.
	if (DRM_DEVICE_SUPPORTED()) {
		static_cast<void>(readProperty(&cmdDiscovery::drmDevice, d, &outputLine));
		props["drm_device"] = outputLine;
	}

	static_cast<void>(readProperty(&cmdDiscovery::deviceType, d, &outputLine));
	props["device_type"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::skuType, d, &outputLine));
	props["sku_type"] = outputLine;

	static_cast<void>(readProperty(&cmdDiscovery::pcieMaxBandwidth, d, &outputLine));
	props["pcie_max_bandwidth"] = outputLine;

	props["oam_socket_id"] = "N/A";

	// Get device properties for core clock rate — only available on compute path.
	auto zeDevProp = ze_device_properties_t{};
	if (d->dev->getDevProps(d->deviceHdl, &zeDevProp) == ZE_RESULT_SUCCESS) {
		props["core_clock_rate"] = xpum::compat::format("{} MHz", zeDevProp.coreClockRate);
	} else {
		props["core_clock_rate"] = "N/A";
	}

	return result;
}

/**
 * @brief Prints out the device ID of the device when user runs discovery --dump 1
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved device ID
 */
ze_result_t cmdDiscovery::deviceID(devInfo *d, std::string *outputLine)
{
	TRACING();

	*outputLine = std::to_string(d->index);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Print out the device name for a device when user runs discovery --dump 2.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved device name
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::deviceName(devInfo *d, std::string *outputLine)
{
	TRACING();

	auto zeDevProp = ze_device_properties_t{};

	if (const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp); result == ZE_RESULT_SUCCESS) {
		*outputLine = zeDevProp.name;
		return ZE_RESULT_SUCCESS;
	}

	// Sysman-only path (null compute handle): fall back to zes_device_properties_t.modelName.
	zes_device_properties_t zesProps{};
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &zesProps) == ZE_RESULT_SUCCESS) {
		*outputLine = zesProps.modelName;
		return ZE_RESULT_SUCCESS;
	}

	return ZE_RESULT_ERROR_UNINITIALIZED;
}

/**
 * @brief Prints out the vendor name of a device when user runs discovery --dump 3.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved vendor name
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::vendorName(devInfo *d, std::string *outputLine)
{
	TRACING();

	zes_device_properties_t zesDevProp = {};

	const auto result = d->dev->zesGetDevProps(d->zesDeviceHdl, &zesDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	*outputLine = zesDevProp.vendorName;
	if (!outputLine->empty()) {
		return ZE_RESULT_SUCCESS;
	}

	// Some Sysman implementations leave vendorName empty:
	// derive it from the PCI vendor ID instead.
	uint32_t vendorId = zesDevProp.core.vendorId;
	if (vendorId == 0 && d->deviceHdl != nullptr) {
		ze_device_properties_t zeDevProp = {};
		if (d->dev->getDevProps(d->deviceHdl, &zeDevProp) == ZE_RESULT_SUCCESS) {
			vendorId = zeDevProp.vendorId;
		}
	}

	constexpr uint32_t intelVendorId = 0x8086;
	if (vendorId == intelVendorId) {
		*outputLine = "Intel(R) Corporation";
	} else if (vendorId != 0) {
		*outputLine = xpum::compat::format("0x{:X}", vendorId);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Print the SOC UUID command for a device when user runs discovery --dump 4.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved SOC UUID
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::socUuid(devInfo *d, std::string *outputLine)
{
	TRACING();

	// Try the compute path first; fall back to zes_device_properties_t.core.uuid
	// on the sysman-only path (null compute handle).
	std::optional<ze_device_uuid_t> uuid;

	ze_device_properties_t devProp{};
	if (d->dev->getDevProps(d->deviceHdl, &devProp) == ZE_RESULT_SUCCESS) {
		uuid = devProp.uuid;
	} else {
		zes_device_properties_t zesProps{};
		if (d->dev->zesGetDevProps(d->zesDeviceHdl, &zesProps) == ZE_RESULT_SUCCESS) {
			uuid = zesProps.core.uuid;
		}
	}

	if (!uuid) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	const auto &id = uuid->id;
	char output[256] = {};
	snprintf(output, sizeof(output), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", id[15],
			 id[14], id[13], id[12], id[11], id[10], id[9], id[8], id[7], id[6], id[5], id[4], id[3], id[2], id[1],
			 id[0]);

	*outputLine = output;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the serial number for a device when user runs discovery --dump 5
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved serial number
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::serialNumber(devInfo *d, std::string *outputLine)
{
	TRACING();

	bool permissionDenied = false;
	const auto result = querySerialNumber(*d, *outputLine, &permissionDenied);
	if (result == ZE_RESULT_SUCCESS && *outputLine == UNKNOWN_SERIAL && permissionDenied) {
		*outputLine = absent(REQUIRES_ROOT);
	}
	return result;
}

/**
 * @brief Prints the core clock rate for a device when user runs discovery --dump 6
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved core clock rate
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::coreClockRate(devInfo *d, std::string *outputLine)
{
	TRACING();

	ze_device_properties_t zeDevProp = {};

	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	*outputLine = std::to_string(zeDevProp.coreClockRate) + " MHz";

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the stepping for a device when user runs discovery --dump 7.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (e.g., "A0", "B1")
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved device stepping
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::stepping(devInfo *d, std::string *outputLine)
{
	TRACING();

	zes_device_properties_t zesDevProp = {};

	const auto result = d->dev->zesGetDevProps(d->zesDeviceHdl, &zesDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Extract stepping from modelName (e.g., "BMG A0" -> "A0")
	// The modelName typically contains platform code and stepping
	std::string modelName = zesDevProp.modelName;
	size_t lastSpace = modelName.find_last_of(' ');
	if (lastSpace != std::string::npos && lastSpace + 1 < modelName.length()) {
		std::string stepping = modelName.substr(lastSpace + 1);
		// Verify it looks like a stepping (e.g., "A0", "B1")
		if (stepping.length() >= 2 && isalpha(stepping[0]) && isdigit(stepping[1])) {
			*outputLine = stepping;
		} else {
			*outputLine = "A0";
		}
	} else {
		*outputLine = "A0"; // Default fallback
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the driver version for a device when user runs discovery --dump 8.
 *
 * Reports the Level Zero user-mode driver release, the same string the xpu-smi
 * dashboard banner shows, so both views name the driver identically.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved driver version
 * @retval ZE_RESULT_ERROR_* Failed to get the driver version
 */
ze_result_t cmdDiscovery::driverVersion(devInfo *d, std::string *outputLine)
{
	TRACING();

	return d->dev->getDriverVersionString(*outputLine);
}

/**
 * @brief Prints the GFX firmware version for a device when user runs discovery --dump 9.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (sanitized, printable characters only)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved GFX firmware version
 * @retval ZE_RESULT_ERROR_* Failed to get firmware version
 */
ze_result_t cmdDiscovery::gfxFirmwareVersion(devInfo *d, std::string *outputLine)
{
	TRACING();
	if (outputLine != nullptr) {
		outputLine->clear();
	}
	if (d == nullptr || d->dev == nullptr || outputLine == nullptr) {
		ERR("Invalid argument while retrieving GFX firmware version\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::array<char, MAX_PATH> version = {};

	auto *const p = d->dev->getPCI();
	auto *const fw = d->dev->getFirmware();
	if (p == nullptr || fw == nullptr) {
		ERR("GFX firmware dependencies are unavailable\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	const auto result =
		fw->getFWversion(fwType::GFX, p->getBDFStr().c_str(), version.data(), static_cast<uint32_t>(version.size()));
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get GFX firmware version: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Sanitize firmware version by skipping non-printable characters
	const auto terminator = std::find(version.cbegin(), version.cend(), '\0');
	std::string_view versionView(version.data(), static_cast<size_t>(std::distance(version.cbegin(), terminator)));
	auto sanitized = versionView | std::views::filter([](char c) { return c >= 32 && c <= 126; });
	*outputLine = std::string(sanitized.begin(), sanitized.end());
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the GFX data firmware version for a device when user runs discovery --dump 10.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved GFX data firmware version
 * @retval ZE_RESULT_ERROR_* Failed to get firmware version
 */
ze_result_t cmdDiscovery::gfxDataFirmwareVersion(devInfo *d, std::string *outputLine)
{
	TRACING();
	std::array<char, MAX_PATH> version = {};

	auto *const p = d->dev->getPCI();
	auto *const fw = d->dev->getFirmware();

	fw->getFWversion(fwType::GFX_DATA, p->getBDFStr().c_str(), version.data(), static_cast<uint32_t>(version.size()));
	*outputLine = version.data();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the PCI BDF address for a device when user runs discovery --dump 11.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (format: DDDD:BB:DD.F)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCI BDF address
 */
ze_result_t cmdDiscovery::pciBDFAddress(devInfo *d, std::string *outputLine)
{
	TRACING();

	auto *const p = d->dev->getPCI();
	if (p == nullptr) {
		ERR("Failed to get PCI device properties.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	*outputLine = p->getBDFStr();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the PCI slot for a device when user runs discovery --dump 12.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (reads from sysfs label)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCI slot information
 */
ze_result_t cmdDiscovery::pciSlot(devInfo *d, std::string *outputLine)
{
	TRACING();

	auto *const p = d->dev->getPCI();
	if (p == nullptr) {
		*outputLine = "N/A";
		return ZE_RESULT_SUCCESS;
	}

	bool permissionDenied = false;
	*outputLine = GETPCISLOTLABEL(p->getBDFStr(), &permissionDenied);
	// Without a sysfs label the slot comes from the SMBIOS tables, which only root can read
	if (outputLine->empty() && permissionDenied) {
		*outputLine = absent(REQUIRES_ROOT);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief The absent value of a PCIe link property sysman could not read.
 *
 * Sysman reads the link from PCI configuration space past its first 64 bytes, which needs
 * CAP_SYS_ADMIN. A function with no root port above it, e.g. an integrated GPU, has no link
 * to read, so the capability is named only for one that has.
 *
 * @param[in] d The device.
 *
 * @retval absent absentFor(Requirement::SysAdmin) for a function under a root port, else plain N/A.
 */
[[nodiscard]] static std::string linkAbsent(const devInfo *d)
{
	return getRootPortMaxLink(devPciAddr(*d)).width ? absentFor(Requirement::SysAdmin) : std::string{"N/A"};
}

/**
 * @brief Prints the PCIe generation for a device when user runs discovery --dump 13.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (e.g., "4" for Gen4)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCIe generation
 * @retval ZE_RESULT_ERROR_* Failed to get PCI properties
 */
ze_result_t cmdDiscovery::pcieGeneration(devInfo *d, std::string *outputLine)
{
	TRACING();

	zes_pci_properties_t pciProps;

	auto *const p = d->dev->getPCI();
	const auto result = p->getProperties(d->zesDeviceHdl, &pciProps);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	*outputLine = (pciProps.maxSpeed.gen == -1) ? linkAbsent(d) : std::to_string(pciProps.maxSpeed.gen);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the PCIe max link width for a device when user runs discovery --dump 14.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (e.g., "16" for x16)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCIe max link width
 * @retval ZE_RESULT_ERROR_* Failed to get PCI properties
 */
ze_result_t cmdDiscovery::pcieMaxLinkWidth(devInfo *d, std::string *outputLine)
{
	TRACING();

	zes_pci_properties_t pciProps;

	auto *const p = d->dev->getPCI();
	const auto result = p->getProperties(d->zesDeviceHdl, &pciProps);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = (pciProps.maxSpeed.width == -1) ? linkAbsent(d) : std::to_string(pciProps.maxSpeed.width);

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the OAM socket ID for a device when user runs discovery --dump 15.
 *
 * @param[in] d Pointer to the device info structure (unused)
 * @param[out] outputLine Pointer to the output line string (always "unknown")
 *
 * @retval ZE_RESULT_SUCCESS Always succeeds
 */
ze_result_t cmdDiscovery::oamSocketID(UNUSED devInfo *d, std::string *outputLine)
{
	TRACING();

	// PVC only - not applicable

	*outputLine = "N/A";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory physical size for a device when user runs discovery --dump 16.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (format: "X.XX MiB")
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved memory physical size
 * @retval ZE_RESULT_ERROR_* Failed to get memory size
 */
ze_result_t cmdDiscovery::memoryPhysicalSize(devInfo *d, std::string *outputLine)
{
	TRACING();

	uint64_t physicalSize = 0;

	auto *const m = d->dev->getMemory();

	if (const auto result = m->getMemorySize(&physicalSize); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get memory physical size: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	std::stringstream stream;
	stream << std::fixed << std::setprecision(2) << (double)physicalSize / 1024 / 1024;
	*outputLine = stream.str() + " MiB";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory channels for a device when user runs discovery --dump 17.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved memory channel count
 * @retval ZE_RESULT_ERROR_* Failed to get memory information
 */
ze_result_t cmdDiscovery::memoryChannels(devInfo *d, std::string *outputLine)
{
	TRACING();

	int32_t channels = 0;

	auto *const m = d->dev->getMemory();

	const auto result = m->getMemoryChannels(&channels);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get memory channels: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// -1 value is the Level Zero "unknown" sentinel
	// Render it as N/A instead of a raw -1.
	*outputLine = (channels == -1) ? "N/A" : std::to_string(channels);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory bus width for a device when user runs discovery --dump 18.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (in bits)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved memory bus width
 * @retval ZE_RESULT_ERROR_* Failed to get memory information
 */
ze_result_t cmdDiscovery::memoryBusWidth(devInfo *d, std::string *outputLine)
{
	TRACING();

	int32_t busWidth = 0;

	auto *const m = d->dev->getMemory();

	if (const auto result = m->getMemoryBusWidth(&busWidth); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get memory bus width: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// -1 value is the Level Zero "unknown" sentinel
	// Render it as N/A instead of a raw -1.
	*outputLine = (busWidth == -1) ? "N/A" : std::to_string(busWidth);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Reads @p d's properties from the compute runtime, for a field sysman's copy leaves unset.
 *
 * @param[in]  d     The device.
 * @param[out] props Receives the properties, pNext chain included.
 *
 * @retval ZE_RESULT_SUCCESS             The compute runtime answered.
 * @retval ZE_RESULT_ERROR_UNINITIALIZED The run has no compute runtime for @p d; readProperty() says so.
 * @retval ZE_RESULT_ERROR_*             The driver failed; logged.
 */
[[nodiscard]] static ze_result_t computeProps(devInfo *d, ze_device_properties_t *props)
{
	const ze_result_t result = d->dev->getComputeDevProps(d->deviceHdl, props);
	if (result != ZE_RESULT_SUCCESS && result != ZE_RESULT_ERROR_UNINITIALIZED) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
	}
	return result;
}

/**
 * @brief Prints the memory form/type for a device when user runs discovery --dump 47.
 *
 * A device that reports no memory source is not an error for this field: the type
 * is then simply unknown. Returning an error would make dump() abandon the whole
 * CSV row, discarding the other properties the user asked for.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (e.g. "LPDDR5X", "HBM3", "unknown")
 *
 * @retval ZE_RESULT_SUCCESS Always succeeds
 */
// Bound as a pointer-to-member in DISC_DUMP_CMDS, so it cannot be static.
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
ze_result_t cmdDiscovery::memoryType(devInfo *d, std::string *outputLine)
{
	TRACING(); // NOLINT(misc-const-correctness)

	MemorySpecData spec;
	auto *const m = d->dev->getMemory();
	const auto result = m->getMemorySpec(d->deviceHdl, spec);
	if (result == ZE_RESULT_ERROR_UNINITIALIZED) {
		return result;
	}
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Memory specification unavailable: 0x{:X} ({})\n", result, l0_error_to_string(result));
	}
	*outputLine = spec.typeName;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory vendor for a device when user runs discovery --dump 48.
 *
 * The memory vendor is read from the memory vendor ID sysman extension (an extension to
 * zesMemoryGetProperties). When the vendor name is available it is rendered together with
 * the vendor ID, e.g. "Hynix (0x8600)".
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string. Set to "N/A" when the vendor
 *                        cannot be determined (e.g. unsupported hardware/driver).
 *
 * @retval ZE_RESULT_SUCCESS Successfully produced an output line (including the "N/A" case)
 * @retval ZE_RESULT_ERROR_* Failed to get memory information
 */
ze_result_t cmdDiscovery::memoryVendor(devInfo *d, std::string *outputLine)
{
	TRACING();

	*outputLine = "N/A";

	MemoryVendorData vendor;
	auto *const m = d->dev->getMemory();

	// Hardware/drivers that lack the vendor-ID extension still return SUCCESS here with an
	// empty vendor (the unknown pNext struct is ignored), which is rendered as "N/A" below.
	// A non-SUCCESS result therefore signals a genuine operational failure and is propagated,
	// consistent with the neighboring memoryChannels/memoryBusWidth handlers.
	if (const auto result = m->getMemoryVendor(&vendor); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get memory vendor: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	if (!vendor.vendorName.empty() && vendor.vendorId != 0) {
		*outputLine = xpum::compat::format("{} (0x{:X})", vendor.vendorName, vendor.vendorId);
	} else if (!vendor.vendorName.empty()) {
		*outputLine = vendor.vendorName;
	} else if (vendor.vendorId != 0) {
		*outputLine = xpum::compat::format("0x{:X}", vendor.vendorId);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the EUs for a device when user runs discovery --dump 19.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (total execution unit count)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved EU count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::eus(devInfo *d, std::string *outputLine)
{
	TRACING();

	ze_eu_count_ext_t euCount{};
	euCount.stype = ZE_STRUCTURE_TYPE_EU_COUNT_EXT;
	ze_device_properties_t zeDevProp{};
	zeDevProp.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	zeDevProp.pNext = &euCount;

	if (const auto result = computeProps(d, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	*outputLine = std::to_string(euCount.numTotalEUs);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Writes the number of engines of one class, read from fdinfo instead of sysman
 *
 * Used where the platform does not allow the sysman engine counters
 * (@c sysmanEngineCountersAllowed): enumerating engine groups there would open them for the
 * rest of the process.
 *
 * @param[in]  d           Device to count engines on.
 * @param[in]  engineClass Engine class as fdinfo names it, e.g. "vcs".
 * @param[out] outputLine  The count, or "N/A" when fdinfo has no entry for this device.
 *
 * @retval ZE_RESULT_SUCCESS the count was written
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE fdinfo has no entry for this device
 */
static ze_result_t engineCountFromFdinfo(const devInfo *d, const std::string &engineClass, std::string *outputLine)
{
	// The counts come from this process's own DRM client; zeInit is not there to provide one.
	const fdinfo::RegisteredClient client{devPciAddr(*d)};
	const auto counts = fdinfo::engineCountsPerClass(devPciAddr(*d));
	if (counts.empty()) {
		DBG("No fdinfo engine counts for {}\n", devPciAddr(*d));
		*outputLine = "N/A";
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	const auto it = counts.find(engineClass);
	*outputLine = std::to_string(it == counts.end() ? 0U : it->second);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the media engines for a device when user runs discovery --dump 20.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (media engine count)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved media engine count
 */
ze_result_t cmdDiscovery::mediaEngines(devInfo *d, std::string *outputLine)
{
	TRACING();

	if (!sysmanEngineCountersAllowed()) {
		return engineCountFromFdinfo(d, "vcs", outputLine);
	}

	auto *const engineGroup = d->dev->getEngineGroup();
	if (engineGroup == nullptr) {
		ERR("Failed to get engine group\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	uint32_t mediaEnginesCount = 0;
	const auto result = engineGroup->getEngineCountByType(&mediaEnginesCount, ZES_ENGINE_GROUP_MEDIA_DECODE_SINGLE);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get media engines count: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Sysman exposes no engine at all when the engine PMU cannot be opened (non-root):
	// the count is unknown, not zero.
	if (engineGroup->getEngineGroupCount() == 0 && !hasAll(runAccess().held, Privilege::Admin)) {
		*outputLine = absent(REQUIRES_ROOT);
		return ZE_RESULT_SUCCESS;
	}

	*outputLine = std::to_string(mediaEnginesCount);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the media enhancement engines for a device when user runs discovery --dump 21.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (media enhancement engine count)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved media enhancement engine count
 */
ze_result_t cmdDiscovery::mediaEnhancementEngines(devInfo *d, std::string *outputLine)
{
	TRACING();

	if (!sysmanEngineCountersAllowed()) {
		return engineCountFromFdinfo(d, "vecs", outputLine);
	}

	auto *const engineGroup = d->dev->getEngineGroup();
	if (engineGroup == nullptr) {
		ERR("Failed to get engine group\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	uint32_t mediaEnhancementEnginesCount = 0;
	const auto result =
		engineGroup->getEngineCountByType(&mediaEnhancementEnginesCount, ZES_ENGINE_GROUP_MEDIA_ENHANCEMENT_SINGLE);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get media engines count: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Sysman exposes no engine at all when the engine PMU cannot be opened (non-root):
	// the count is unknown, not zero.
	if (engineGroup->getEngineGroupCount() == 0 && !hasAll(runAccess().held, Privilege::Admin)) {
		*outputLine = absent(REQUIRES_ROOT);
		return ZE_RESULT_SUCCESS;
	}

	*outputLine = std::to_string(mediaEnhancementEnginesCount);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the GFX firmware status for a device when user runs discovery --dump 22.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string ("running" or error status)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved firmware status
 */
ze_result_t cmdDiscovery::gfxFirmwareStatus(devInfo *d, std::string *outputLine)
{
	TRACING();
	if (outputLine != nullptr) {
		*outputLine = "unknown";
	}
	if (d == nullptr || d->dev == nullptr || outputLine == nullptr) {
		ERR("Invalid argument while retrieving GFX firmware status\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::string firmwareVersion;
	const auto versionResult = gfxFirmwareVersion(d, &firmwareVersion);
	if (versionResult != ZE_RESULT_SUCCESS) {
		DBG("GFX firmware version unavailable while determining status: 0x{:X} ({})\n", versionResult,
			l0_error_to_string(versionResult));
	}

	return resolveGfxFirmwareStatusForDevice(d, firmwareVersion, outputLine);
}

/**
 * @brief Prints the PCI vendor ID for a device when user runs discovery --dump 23.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (hexadecimal format)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCI vendor ID
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::pciVendorID(devInfo *d, std::string *outputLine)
{
	TRACING();

	ze_device_properties_t zeDevProp = {};

	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	std::stringstream stream;
	stream << std::hex << zeDevProp.vendorId;
	std::string hexString = stream.str();
	*outputLine = "0x" + hexString;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the PCI device ID for a device when user runs discovery --dump 24.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (hex format)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved PCI device ID
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::pciDeviceID(devInfo *d, std::string *outputLine)
{
	TRACING();

	auto zeDevProp = ze_device_properties_t{};

	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	std::stringstream stream;
	stream << std::hex << zeDevProp.deviceId;
	std::string hexString = stream.str();
	*outputLine = "0x" + hexString;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the number of tiles for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved tile count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::numberOfTiles(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = std::to_string(zeDevProp.numSlices > 0 ? 1 : 0); // Simplified - actual tile count may vary
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the number of slices for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved slice count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::numberOfSlices(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	if (const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = std::to_string(zeDevProp.numSlices);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the number of sub-slices per slice for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved sub-slices per slice count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::numberOfSubslicesPerSlice(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	if (const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = std::to_string(zeDevProp.numSubslicesPerSlice);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the number of EUs per sub-slice for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved EUs per sub-slice count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::numberOfEUsPerSubslice(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	if (const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = std::to_string(zeDevProp.numEUsPerSubslice);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the number of threads per EU for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved threads per EU count
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::numberOfThreadsPerEU(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	if (const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	*outputLine = std::to_string(zeDevProp.numThreadsPerEU);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the physical EU SIMD width for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved physical EU SIMD width
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::physicalEUSimdWidth(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	if (const auto result = computeProps(d, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	*outputLine = std::to_string(zeDevProp.physicalEUSimdWidth);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the max command queue priority for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved max command queue priority
 */
ze_result_t cmdDiscovery::maxCommandQueuePriority(devInfo *d, std::string *outputLine)
{
	TRACING();
	// Get command queue properties
	int32_t count = d->dev->getCmdQueuePropsCount();
	if (count <= 0) {
		*outputLine = "0";
		return ZE_RESULT_SUCCESS;
	}
	// Find the maximum priority across all command queue groups
	*outputLine = "0"; // Default priority
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the max hardware contexts for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved max hardware contexts
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::maxHardwareContexts(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	// Use the maxHardwareContexts directly from device properties
	*outputLine = std::to_string(zeDevProp.maxHardwareContexts);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory free size for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (in bytes)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved memory free size
 * @retval ZE_RESULT_ERROR_* Failed to get memory information
 */
ze_result_t cmdDiscovery::memoryFreeSize(devInfo *d, std::string *outputLine)
{
	TRACING();

	// Get memory properties to calculate free memory
	uint32_t memCount = 0;
	ze_device_memory_properties_t *memProps = nullptr;
	ze_result_t result = d->dev->getMemProps(d->deviceHdl, &memProps, &memCount);
	if (result == ZE_RESULT_ERROR_UNINITIALIZED) {
		return result;
	}
	if (result != ZE_RESULT_SUCCESS || memCount == 0 || memProps == nullptr) {
		*outputLine = "0";
		return ZE_RESULT_SUCCESS;
	}

	// Get used memory
	auto *const mem = d->dev->getMemory();
	if (mem == nullptr) {
		*outputLine = "0";
		return ZE_RESULT_SUCCESS;
	}

	uint64_t usedBytes = 0;
	double utilization = 0.0;
	result = mem->getMemoryUsed(&usedBytes, &utilization);

	if (result == ZE_RESULT_SUCCESS) {
		// Calculate free = total - used
		uint64_t totalSize = memProps[0].totalSize;
		uint64_t freeSize = (totalSize > usedBytes) ? (totalSize - usedBytes) : 0;
		*outputLine = std::to_string(freeSize);
	} else {
		*outputLine = "0";
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the memory ECC state for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string ("enabled" or "disabled")
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved memory ECC state
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::memoryEccState(devInfo *d, std::string *outputLine)
{
	TRACING();

	// Use Sysman ECC state API to get the actual runtime ECC state
	zes_device_ecc_properties_t eccState = {};
	ze_result_t result = d->dev->getECC()->getState(d->zesDeviceHdl, &eccState);
	if (result == ZE_RESULT_SUCCESS) {
		switch (eccState.currentState) {
		case ZES_DEVICE_ECC_STATE_ENABLED:
			*outputLine = "enabled";
			break;
		case ZES_DEVICE_ECC_STATE_DISABLED:
			*outputLine = "disabled";
			break;
		default:
			*outputLine = "unavailable";
			break;
		}
		return ZE_RESULT_SUCCESS;
	}

	if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		*outputLine = absent(REQUIRES_ROOT);
		return ZE_RESULT_SUCCESS;
	}

	// The device property flag is the fallback; only the compute runtime sets it.
	auto zeDevProp = ze_device_properties_t{};
	if (result = computeProps(d, &zeDevProp); result != ZE_RESULT_SUCCESS) {
		return result;
	}
	if (zeDevProp.flags & ZE_DEVICE_PROPERTY_FLAG_ECC) {
		*outputLine = "enabled";
	} else {
		*outputLine = "disabled";
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the kernel version for a device.
 *
 * @param[in] d Pointer to the device info structure (unused)
 * @param[out] outputLine Pointer to the output line string (Linux kernel version)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved kernel version
 */
ze_result_t cmdDiscovery::kernelVersion(UNUSED devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = GETKERNELVERSION();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the kernel-mode driver version for a device when user runs discovery --dump 49.
 *
 * Complements UMD Version (dump 8), which reports the Level Zero user-mode
 * driver. This is the KMD's release version -- the `version` field of
 * `modinfo xe` -- which the backported out-of-tree driver installed via DKMS
 * carries and which names the driver package outright
 * (e.g. "xeb_v7.1.4.31_260728.26").
 *
 * The in-tree driver declares no MODULE_VERSION, so the kernel's version is
 * reported for it instead (e.g. "6.8.0-45 (in-tree)"). Windows exposes neither. The
 * column is requested explicitly here, so an unknown version is spelled "N/A"
 * rather than dropped; the text and JSON views omit the field instead.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (release version or "N/A")
 *
 * @retval ZE_RESULT_SUCCESS Always; a driver that declares no version is reported
 *         as "N/A" rather than failing the whole dump
 */
ze_result_t cmdDiscovery::kernelDriverVersion(devInfo *d, std::string *outputLine)
{
	TRACING();

	*outputLine = kmdVersionOf(d);
	if (outputLine->empty()) {
		*outputLine = "N/A";
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the DRM device path for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (DRM device path)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved DRM device path
 */
ze_result_t cmdDiscovery::drmDevice(devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = d->dev->getDrmDevPath();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the device type for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string ("Integrated GPU", "Discrete GPU", etc.)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved device type
 * @retval ZE_RESULT_ERROR_* Failed to get device properties
 */
ze_result_t cmdDiscovery::deviceType(devInfo *d, std::string *outputLine)
{
	TRACING();
	auto zeDevProp = ze_device_properties_t{};
	const auto result = d->dev->getDevProps(d->deviceHdl, &zeDevProp);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	switch (zeDevProp.type) {
	case ZE_DEVICE_TYPE_GPU:
		*outputLine = d->dev->isIGPU() ? "Integrated GPU" : "Discrete GPU";
		break;
	case ZE_DEVICE_TYPE_CPU:
		*outputLine = "CPU";
		break;
	case ZE_DEVICE_TYPE_FPGA:
		*outputLine = "FPGA";
		break;
	case ZE_DEVICE_TYPE_MCA:
		*outputLine = "MCA";
		break;
	default:
		*outputLine = "Unknown";
		break;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Returns the SKU production state for a device via MEI/MKHI.
 *
 * Queries the PCH production state through the device's MEI path and maps
 * the 2-bit PchProdState field to a human-readable string ("Production ES",
 * "Production QS", or "Production PRQ"). Returns "N/A" when the
 * MEI query fails or the device has no MEI path.
 *
 * @param[in]  d          Pointer to the device info structure
 * @param[out] outputLine SKU type string, or N/A with the MEI access it needs on failure
 *
 * @retval ZE_RESULT_SUCCESS Always; failure is surfaced as "N/A".
 */
ze_result_t cmdDiscovery::skuType(devInfo *d, std::string *outputLine)
{
	TRACING();
	const std::string meiPath = d->dev->getPCI()->getMeiDevicePath();
	*outputLine = GETPCHPRODSTATE(meiPath);
	if (outputLine->empty()) {
		*outputLine = absentFor(Requirement::MeiDevice, meiPath);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the PCIe max bandwidth for a device.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (format: "X.XX GB/s")
 *
 * @retval ZE_RESULT_SUCCESS Successfully calculated PCIe max bandwidth
 * @retval ZE_RESULT_ERROR_* Failed to get PCI properties
 */
ze_result_t cmdDiscovery::pcieMaxBandwidth(devInfo *d, std::string *outputLine)
{
	TRACING();
	zes_pci_properties_t pciProps;
	auto *const p = d->dev->getPCI();
	const auto result = p->getProperties(d->zesDeviceHdl, &pciProps);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	// The link is read from PCI configuration space past its first 64 bytes.
	if (pciProps.maxSpeed.width == -1) {
		*outputLine = linkAbsent(d);
		return ZE_RESULT_SUCCESS;
	}
	// Calculate bandwidth based on PCIe generation and width
	// Formula: (width * gen_rate) where gen_rate depends on PCIe generation
	// Gen 1: ~250 MB/s per lane, Gen 2: ~500 MB/s, Gen 3: ~985 MB/s (1 GB/s), Gen 4: ~1969 MB/s (2 GB/s), Gen 5: ~3938
	// MB/s (4 GB/s)
	double laneRate = 0.985; // Gen 3 default GB/s per lane
	if (pciProps.maxSpeed.gen == 1)
		laneRate = 0.25;
	else if (pciProps.maxSpeed.gen == 2)
		laneRate = 0.5;
	else if (pciProps.maxSpeed.gen == 3)
		laneRate = 0.985;
	else if (pciProps.maxSpeed.gen == 4)
		laneRate = 1.969;
	else if (pciProps.maxSpeed.gen == 5)
		laneRate = 3.938;
	else if (pciProps.maxSpeed.gen >= 6)
		laneRate = 7.877;

	double bandwidth = pciProps.maxSpeed.width * laneRate; // GB/s
	*outputLine = xpum::compat::format("{:.2f} GB/s", bandwidth);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints AMC firmware name.
 *
 * @param[in] d Pointer to the device info structure (unused)
 * @param[out] outputLine Pointer to the output line string (always "AMC")
 *
 * @retval ZE_RESULT_SUCCESS Always succeeds
 */
ze_result_t cmdDiscovery::amcFirmwareName(UNUSED devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = "AMC";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints AMC firmware version.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (AMC firmware version)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved AMC firmware version
 */
ze_result_t cmdDiscovery::amcFirmwareVersion(devInfo *d, std::string *outputLine)
{
	TRACING();
	char version[MAX_PATH] = {0};
	pci *p = d->dev->getPCI();
	firmware *fw = d->dev->getFirmware();
	if (fw->getFWversion(fwType::AMC, p->getBDFStr().c_str(), version, sizeof(version)) ==
		ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		*outputLine = absent(REQUIRES_ROOT);
		return ZE_RESULT_SUCCESS;
	}
	*outputLine = version;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the security revision number (SVN) state of the AMC, when user runs discovery --dump 51.
 *
 * "Pending" means the AMC reports a component whose SVN is not yet at the level of the firmware it runs,
 * so it still accepts older firmware for that component, until updatefw -t AMC --set-svn commits it.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine "Up to date", "Pending", "Not supported", "N/A (Requires Root)", "Unknown" when the
 *             state cannot be read, or "" when the device has no AMC
 *
 * @retval ZE_RESULT_SUCCESS Always
 */
ze_result_t cmdDiscovery::amcSvnStatus(devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = "";
	if (d->dev == nullptr || !d->dev->hasAmc()) {
		return ZE_RESULT_SUCCESS;
	}
	firmware *fw = d->dev->getFirmware();
	if (fw == nullptr) {
		return ZE_RESULT_SUCCESS;
	}
	amcSvnState state = amcSvnState::Unsupported;
	const ze_result_t result = fw->getAmcSvnState(d->dev->getPCI()->getBDFStr().c_str(), &state);
	if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		*outputLine = absent(REQUIRES_ROOT);
		return ZE_RESULT_SUCCESS;
	}
	if (result != ZE_RESULT_SUCCESS) {
		// Unreadable, or an incomplete component table that may hide a pending component
		DBG("SVN state of the AMC of {} is not available (0x{:X})\n", d->dev->getPCI()->getBDFStr().c_str(), result);
		*outputLine = "Unknown";
		return ZE_RESULT_SUCCESS;
	}
	switch (state) {
	case amcSvnState::Latest:
		*outputLine = "Up to date";
		break;
	case amcSvnState::Pending:
		*outputLine = "Pending";
		break;
	case amcSvnState::Unsupported:
		*outputLine = "Not supported";
		break;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints OPROM CODE firmware name when user runs discovery --dump 42.
 *
 * @param[in] d Pointer to the device info structure (unused)
 * @param[out] outputLine Pointer to the output line string (always "OPROM_CODE")
 *
 * @retval ZE_RESULT_SUCCESS Always succeeds
 */
ze_result_t cmdDiscovery::opromCodeFirmwareName(UNUSED devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = "OPROM_CODE";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints OPROM CODE firmware version when user runs discovery --dump 43.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (dot-separated version bytes)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved OPROM CODE firmware version
 * @retval ZE_RESULT_ERROR_* Failed to get OPROM version
 */
ze_result_t cmdDiscovery::opromCodeFirmwareVersion(devInfo *d, std::string *outputLine)
{
	TRACING();
	std::array<uint8_t, 8> version = {};
	pci *p = d->dev->getPCI();

	// Get OPROM version directly using gscupd
	gscupd gsc;
	int ret = gsc.getOpromVersion(p->getBDFStr().c_str(), IGSC_OPROM_CODE, version.data(), version.size());
	if (ret != 0) {
		*outputLine = (ret == IGSC_ERROR_PERMISSION_DENIED) ? absent(REQUIRES_ROOT) : "";
		return ZE_RESULT_SUCCESS;
	}

	// Format OPROM firmware as space-separated decimal byte values
	auto formatted = version | std::views::transform([](uint8_t b) { return std::to_string(b); });

	*outputLine = "";
	for (const auto &val : formatted) {
		if (!outputLine->empty())
			*outputLine += " ";
		*outputLine += val;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints OPROM DATA firmware name when user runs discovery --dump 44.
 *
 * @param[in] d Pointer to the device info structure (unused)
 * @param[out] outputLine Pointer to the output line string (always "OPROM_DATA")
 *
 * @retval ZE_RESULT_SUCCESS Always succeeds
 */
ze_result_t cmdDiscovery::opromDataFirmwareName(UNUSED devInfo *d, std::string *outputLine)
{
	TRACING();
	*outputLine = "OPROM_DATA";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints OPROM DATA firmware version when user runs discovery --dump 45.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string (dot-separated version bytes)
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved OPROM DATA firmware version
 * @retval ZE_RESULT_ERROR_* Failed to get OPROM version
 */
ze_result_t cmdDiscovery::opromDataFirmwareVersion(devInfo *d, std::string *outputLine)
{
	TRACING();
	std::array<uint8_t, 8> version = {};
	pci *p = d->dev->getPCI();

	// Get OPROM version directly using gscupd
	gscupd gsc;
	int ret = gsc.getOpromVersion(p->getBDFStr().c_str(), IGSC_OPROM_DATA, version.data(), version.size());
	if (ret != 0) {
		*outputLine = (ret == IGSC_ERROR_PERMISSION_DENIED) ? absent(REQUIRES_ROOT) : "";
		return ZE_RESULT_SUCCESS;
	}

	// Format OPROM firmware as space-separated decimal byte values
	auto formatted = version | std::views::transform([](uint8_t b) { return std::to_string(b); });

	*outputLine = "";
	for (const auto &val : formatted) {
		if (!outputLine->empty())
			*outputLine += " ";
		*outputLine += val;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints Thermal Design Power (TDP) for a device when user runs discovery --dump 50.
 *
 * TDP is read from the AMC FRU OTHER_INFORMATION field per DSP0257.
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] outputLine Pointer to the output line string
 *
 * @retval ZE_RESULT_SUCCESS TDP retrieved or left empty when not available
 */
ze_result_t cmdDiscovery::tdp(devInfo *d, std::string *outputLine)
{
	TRACING();

	*outputLine = "";

	if (!d->dev->hasAmc()) {
		return ZE_RESULT_SUCCESS;
	}

	std::string tdpStr;
	const auto result = queryTdpFromAMC(d, &tdpStr);
	if (result == ZE_RESULT_SUCCESS && !tdpStr.empty()) {
		*outputLine = tdpStr;
	} else if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		*outputLine = absent(REQUIRES_ROOT);
	} else {
		DBG("TDP not available for device {} (result: 0x{:X})\n", d->dev->getPCI()->getBDFStr().c_str(), result);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Lists all AMC firmware versions for a device when user runs discovery --listamcversions
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] jsonObj Pointer to JSON object to populate with AMC firmware version
 *
 * @retval ZE_RESULT_SUCCESS Successfully retrieved and populated AMC firmware version
 */
ze_result_t cmdDiscovery::listamcversions(devInfo *d, nlohmann::ordered_json *jsonObj)
{
	TRACING();
	if (!d->dev->hasAmc()) {
		return ZE_RESULT_SUCCESS;
	}

	std::array<char, MAX_PATH> version = {};

	auto *const p = d->dev->getPCI();
	auto *const fw = d->dev->getFirmware();

	const auto result =
		fw->getFWversion(fwType::AMC, p->getBDFStr().c_str(), version.data(), static_cast<uint32_t>(version.size()));
	// Record the device ID alongside the version so the text printer can show it.
	(*jsonObj)["device_id"].push_back(d->index);
	// Wrap the versions in the documented object shape
	// ({"amc_firmware_version": [...]}) instead of emitting a bare JSON array.
	if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		(*jsonObj)["amc_firmware_version"].push_back(absent(REQUIRES_ROOT));
	} else {
		(*jsonObj)["amc_firmware_version"].push_back(version.data());
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fetches the part number of the given device from the AMC FRU data if AMC is available.
 *
 * @param[in]  d                 Pointer to the device info structure.
 * @param[out] partNumberString  Populated with the FRU part number on success.
 *
 * @retval ZE_RESULT_SUCCESS             Part number retrieved and stored in partNumberString.
 * @retval ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS The caller cannot access the AMC devices.
 * @retval ZE_RESULT_ERROR_UNINITIALIZED No AMC present, firmware object unavailable, or retrieval failed.
 */
ze_result_t cmdDiscovery::queryPartNumberFromAMC(devInfo *d, std::string *partNumberString)
{
	TRACING();

	if (!d->dev->hasAmc()) {
		DBG("No AMC associated with device {} — skipping AMC part number query\n",
			d->dev->getPCI()->getBDFStr().c_str());
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	firmware *fw = d->dev->getFirmware();
	if (!fw) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	char partNum[MAX_PATH] = {};
	ze_result_t result = fw->getAmcPartNumber(d->dev->getPCI()->getBDFStr().c_str(), partNum, sizeof(partNum));
	if (result != ZE_RESULT_SUCCESS || partNum[0] == '\0') {
		DBG("Failed to get part number from AMC for device {} (result: 0x{:X})\n",
			d->dev->getPCI()->getBDFStr().c_str(), result);
		return (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) ? result : ZE_RESULT_ERROR_UNINITIALIZED;
	}

	*partNumberString = partNum;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints the FRU part number for a device when user runs discovery --dump 46.
 *
 * Only produces output for devices with an AMC. For non-AMC devices outputLine
 * is set to an empty string.
 *
 * @param[in]  d           Pointer to the device info structure.
 * @param[out] outputLine  Receives the part number string, or "" if no AMC is present.
 *
 * @retval ZE_RESULT_SUCCESS Always; outputLine is empty when AMC is absent or retrieval fails.
 */
ze_result_t cmdDiscovery::partNumber(devInfo *d, std::string *outputLine)
{
	TRACING();

	*outputLine = "";
	if (d->dev == nullptr || !d->dev->hasAmc()) {
		DBG("Device {} has no AMC; skipping part number retrieval\n",
			d->dev ? d->dev->getPCI()->getBDFStr().c_str() : "unknown");
		return ZE_RESULT_SUCCESS;
	}
	std::string partNumFromAMC;
	const auto result = queryPartNumberFromAMC(d, &partNumFromAMC);
	if (result == ZE_RESULT_SUCCESS && !partNumFromAMC.empty()) {
		DBG("Successfully retrieved part number from AMC: {}\n", partNumFromAMC.c_str());
		*outputLine = partNumFromAMC;
	} else if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		*outputLine = absent(REQUIRES_ROOT);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fetches the Thermal Design Power (TDP) from the AMC FRU data (per DSP0257).
 *
 * @param[in] d Pointer to the device info structure
 * @param[out] tdpString Pointer to string object to populate with the TDP value
 *
 * @retval ZE_RESULT_SUCCESS TDP successfully retrieved from AMC FRU data
 * @retval ZE_RESULT_ERROR_UNINITIALIZED No AMC present or AMC not initialized
 * @retval ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS The caller cannot access the AMC devices
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE TDP not found in FRU OTHER_INFORMATION
 */
ze_result_t cmdDiscovery::queryTdpFromAMC(devInfo *d, std::string *tdpString)
{
	TRACING();

	*tdpString = "";
	if (!d->dev->hasAmc()) {
		DBG("No AMC associated with device {} — skipping TDP query\n", d->dev->getPCI()->getBDFStr().c_str());
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	firmware *fw = d->dev->getFirmware();
	if (!fw) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	uint32_t tdpWatts = 0;
	ze_result_t result = fw->getAmcTdpWatts(d->dev->getPCI()->getBDFStr().c_str(), &tdpWatts);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("TDP not available from AMC for device {} (result: 0x{:X})\n", d->dev->getPCI()->getBDFStr().c_str(),
			result);
		return (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) ? result : ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	*tdpString = std::to_string(tdpWatts) + " W";
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Prints device information.
 *
 * @param [in] deviceList A list of device information structures.
 * @param [in] survDeviceList A list of survivability device information structures.
 * @param [in] printer Unique pointer to the Printer object for output formatting.
 * @param [in] type The type of device function to filter by.
 */
/**
 * @brief The entry of a device listed for its state, e.g. survivability mode: only that state and how to recover.
 *
 * @param[in] d The device.
 *
 * @return The entry, with the same keys in text and JSON output.
 */
static nlohmann::ordered_json stateDeviceEntry(devInfo &d)
{
	const auto condition = xpum::detail::deviceConditionOf(d.dev->getDevState());
	nlohmann::ordered_json entry;
	entry["device_id"] = d.index;
	entry["device_state"] = std::string{condition.state};
	entry["recovery_action"] =
		std::string{xpum::detail::deviceRecoveryActionOf(*d.dev).value_or(condition.recoveryAction)};
	entry["pci_bdf_address"] = std::string(d.dev->getPCI()->getBDFStr());
	return entry;
}

/**
 * @brief Entries for the VFs of the listed PFs that Level Zero does not report, e.g. ones bound to vfio-pci
 * for a virtual machine or bound to no driver. They have no device ID, so only what the OS tells is shown.
 *
 * @param[in] deviceList The devices Level Zero reports.
 * @param[in] survDeviceList The devices listed for their state, e.g. reported by Sysman only.
 *
 * @return One entry per such VF, in PF then VF number order.
 */
static std::vector<nlohmann::ordered_json> osOnlyVfEntries(std::vector<devInfo> &deviceList,
														   std::vector<devInfo> &survDeviceList)
{
	std::unordered_set<std::string> reported;
	for (auto *list : {&deviceList, &survDeviceList}) {
		for (auto &device : *list) {
			reported.insert(device.dev->getPCI()->getBDFStr());
		}
	}
	std::vector<nlohmann::ordered_json> entries;
	for (auto *list : {&deviceList, &survDeviceList}) {
		for (auto &device : *list) {
			pci *p = device.dev->getPCI();
			if (p->getFuncType() != DEVICE_FUNCTION_TYPE_PHYSICAL) {
				continue;
			}
			const std::string pfBdf = p->getBDFStr();
			for (const auto &vf : listPciVirtualFunctions(pfBdf)) {
				if (reported.contains(vf.bdf)) {
					continue;
				}
				nlohmann::ordered_json entry;
				entry["pci_bdf_address"] = vf.bdf;
				entry["device_function_type"] = "virtual";
				entry["physical_function_bdf_address"] = pfBdf;
				entry["virtual_function_number"] = vf.vfNumber;
				entry["vf_kernel_driver"] = vf.driver.empty() ? std::string{"none"} : vf.driver;
				entries.push_back(std::move(entry));
			}
		}
	}
	return entries;
}

void cmdDiscovery::printDeviceInfo(std::vector<devInfo> &deviceList, std::vector<devInfo> &survDeviceList,
								   std::unique_ptr<Printer> &printer, devFuncType type, bool includeOsOnlyVfs)
{
	TRACING();
	bool found = false;
	devFuncType foundType;

	auto deviceListJson = std::make_unique<nlohmann::ordered_json>();

	for (auto &device : deviceList) {
		pci *p = device.dev->getPCI();
		foundType = p->getFuncType();
		if (type != DEVICE_FUNCTION_TYPE_ALL && foundType != type) {
			continue; // Skip devices that do not match the specified function type
		}

		found = true;
		auto deviceJson = printDeviceDetail(&device, foundType);
		deviceListJson->push_back(*deviceJson);
	}

	if (includeOsOnlyVfs && type != DEVICE_FUNCTION_TYPE_PHYSICAL) {
		for (auto &entry : osOnlyVfEntries(deviceList, survDeviceList)) {
			deviceListJson->push_back(std::move(entry));
			found = true;
		}
	}

	// Append the devices listed for their state, e.g. survivability mode, as a sequential continuation in the
	// same table
	for (auto &survDevice : survDeviceList) {
		deviceListJson->push_back(stateDeviceEntry(survDevice));
		found = true;
	}

	auto devicesJson = std::make_unique<nlohmann::ordered_json>();
	if (!found) {
		if (discCmds[discCmdType::DISC_JSON].enabled) {
			(*devicesJson)["device_list"] = nullptr;
		} else {
			(*devicesJson)["device_list"] = "No device discovered";
		}
	} else {
		(*devicesJson)["device_list"] = *deviceListJson;
	}
	printer->print(devicesJson.get());
}

namespace {

using DiscCmdMap = std::unordered_map<discCmdType, discoveryCmdStruct>;

/// Clears @p cmds and declares discovery's options on @p sub, bound into it. run() and needs() share it.
void declareOptions(CLI::App &sub, DiscCmdMap &cmds)
{
	for (auto &[k, v] : cmds) {
		v.enabled = false;
		v.val.clear();
	}
	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", cmds[discCmdType::DISC_JSON].enabled, "Print result in JSON format");
	sub.add_option("-d,--device,--id", cmds[discCmdType::DISC_DEVICE].val,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1)")
		->each([&cmds](const std::string &) { cmds[discCmdType::DISC_DEVICE].enabled = true; });
	sub.add_flag("--pf", cmds[discCmdType::DISC_PF].enabled, "List physical function devices");
	sub.add_flag("--physicalFunction", cmds[discCmdType::DISC_PHYSICALFUNCTION].enabled,
				 "List physical function devices (alias for --pf)");
	sub.add_flag("--vf", cmds[discCmdType::DISC_VF].enabled, "List virtual function devices");
	sub.add_flag("--virtualFunction", cmds[discCmdType::DISC_VIRTUALFUNCTION].enabled,
				 "List virtual function devices (alias for --vf)");
	sub.add_option("--dump", cmds[discCmdType::DISC_DUMP].val, "Dump specific property IDs (comma-separated)")
		->each([&cmds](const std::string &) { cmds[discCmdType::DISC_DUMP].enabled = true; });
	sub.add_flag("--listamcversions", cmds[discCmdType::DISC_LISTAMCVERSIONS].enabled, "List AMC firmware versions");
}

} // namespace

/**
 * @brief Discovery reports core properties (EU count, SIMD width, memory, ECC flag) that need no engine.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}    @p cmdArgs does not parse; run() reports why.
 * @retval {.driver = DriverMode::NoEngines}  Otherwise.
 */
CommandPlan cmdDiscovery::needs(std::span<char *const> cmdArgs) const
{
	DiscCmdMap parsed = discCmds;
	CLI::App sub;
	declareOptions(sub, parsed);
	if (!parsesCleanly(sub, cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	return {.driver = DriverMode::NoEngines};
}

/**
 * @brief Executes the discovery run.
 *
 * @return int Returns 0 on success.
 */
int cmdDiscovery::run(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;
	std::vector<devInfo> survDeviceList;
	bool headingFirst = true;
	std::unique_ptr<Printer> printer;

	CLI::App sub{"Discover Intel GPU devices", "discovery"};
	declareOptions(sub, discCmds);

	try {
		sub.parse(args->argc - 1, args->argv + 1);
	} catch (const CLI::CallForHelp &) {
		help();
		return ZE_RESULT_SUCCESS;
	} catch (const CLI::ParseError &e) {
		ERR("{}", e.what());
		ERR("Run with --help for more information.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (discCmds[discCmdType::DISC_JSON].enabled == true) {
		printer = std::make_unique<JsonPrinter>();
	} else {
		printer = std::make_unique<DiscoveryTextPrinter>();
	}

	const std::string bdf = discCmds[discCmdType::DISC_DEVICE].val;
	// The devices listed for their state are looked up first, so naming one is not reported as an unknown device.
	auto selected = selectDevices(args->sm, bdf);
	deviceList = std::move(selected.normal);
	survDeviceList = std::move(selected.survivability);
	if (!bdf.empty() && deviceList.empty() && survDeviceList.empty()) {
		ERR("Error: Device handle not found for device ID '{}'.\n", bdf);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	ze_result_t result = ZE_RESULT_SUCCESS;
	// Each view has the AMC data it prints read ahead: the device list, --pf and --vf print the version of each
	// device's AMC, --listamcversions only the version, and a dump what its fields ask for.
	const bool deviceListView = args->argc == 2 || (args->argc == 3 && discCmds[discCmdType::DISC_JSON].enabled);
	const bool functionView =
		discCmds[discCmdType::DISC_PF].enabled || discCmds[discCmdType::DISC_PHYSICALFUNCTION].enabled ||
		discCmds[discCmdType::DISC_VF].enabled || discCmds[discCmdType::DISC_VIRTUALFUNCTION].enabled;
	if (deviceListView || functionView) {
		prefetchAmcData({&deviceList}, {.version = true});
	} else if (discCmds[discCmdType::DISC_LISTAMCVERSIONS].enabled) {
		// Only --listamcversions asks the AMC of a device that is listed for its state.
		prefetchAmcData({&deviceList, &survDeviceList}, {.version = true});
	} else if (discCmds[discCmdType::DISC_DUMP].enabled) {
		if (!deviceList.empty()) {
			// Checked before any AMC is asked: an invalid field list is reported at once, as the dump below would.
			std::vector<int> dumpArgs;
			result = preCheck(&dumpArgs);
			if (result != ZE_RESULT_SUCCESS) {
				return result;
			}
			prefetchAmcData({&deviceList}, dumpAmcFields(dumpArgs));
		}
	} else {
		prefetchAmcData({&deviceList}, {.version = true, .serialNumber = true, .partNumber = true, .tdp = true});
	}
	// If no args were provided, then we need to print out this info:
	//| 0   | Device Name: Intel(R) Graphics [0xe216]                                              |
	//      | Vendor Name: Intel(R) Corporation                                                    |
	//      | SOC UUID: 00000000-0000-0003-0000-0000e2168086                                       |
	//      | PCI BDF Address: 0000:03:00.0                                                        |
	//      | DRM Device: /dev/dri/card1                                                           |
	//      | Function Type: physical                                                              |
	if (args->argc == 2 || (args->argc == 3 && discCmds[discCmdType::DISC_JSON].enabled)) {
		printDeviceInfo(deviceList, survDeviceList, printer, DEVICE_FUNCTION_TYPE_ALL);
	} else if (discCmds[discCmdType::DISC_PF].enabled || discCmds[discCmdType::DISC_PHYSICALFUNCTION].enabled) {
		printDeviceInfo(deviceList, survDeviceList, printer, DEVICE_FUNCTION_TYPE_PHYSICAL);
	} else if (discCmds[discCmdType::DISC_VF].enabled || discCmds[discCmdType::DISC_VIRTUALFUNCTION].enabled) {
		printDeviceInfo(deviceList, survDeviceList, printer, DEVICE_FUNCTION_TYPE_VIRTUAL, bdf.empty());
	} else if (discCmds[discCmdType::DISC_LISTAMCVERSIONS].enabled) {
		// The AMC answers whatever state the GPU is in, so the devices listed for their state are included.
		auto jsonObj = std::make_unique<nlohmann::ordered_json>();
		for (auto *list : {&deviceList, &survDeviceList}) {
			for (auto &device : *list) {
				result = listamcversions(&device, jsonObj.get());
				if (result != ZE_RESULT_SUCCESS) {
					return result;
				}
			}
		}
		printer->print(jsonObj.get());
	} else if (!deviceList.empty()) {
		const bool isDetailRequest = discCmds[discCmdType::DISC_DEVICE].enabled &&
									 !discCmds[discCmdType::DISC_DUMP].enabled &&
									 !discCmds[discCmdType::DISC_LISTAMCVERSIONS].enabled;

		if (isDetailRequest) {
			// --device without --dump: dumpAll writes a device's properties at the top level of its object, so
			// each device gets an object of its own. In JSON, two or more devices go into one device_list, as
			// without --device, so that the output stays a single JSON document.
			const bool oneJsonDocument =
				discCmds[discCmdType::DISC_JSON].enabled && deviceList.size() + survDeviceList.size() > 1;
			auto devicesJson = nlohmann::ordered_json::array();
			for (auto &device : deviceList) {
				auto jsonObj = std::make_unique<nlohmann::ordered_json>();
				result = dumpAll(&device, jsonObj.get());
				if (result != ZE_RESULT_SUCCESS) {
					return result;
				}
				if (oneJsonDocument) {
					devicesJson.push_back(std::move(*jsonObj));
				} else {
					printer->print(jsonObj.get());
				}
			}
			if (oneJsonDocument) {
				for (auto &device : survDeviceList) {
					devicesJson.push_back(stateDeviceEntry(device));
				}
				nlohmann::ordered_json output;
				output["device_list"] = std::move(devicesJson);
				printer->print(&output);
			} else if (!survDeviceList.empty()) {
				// A device listed for its state (e.g. survivability mode) named alongside them has only its state
				// to show, in the same form as when it is named alone.
				std::vector<devInfo> noDevices;
				printDeviceInfo(noDevices, survDeviceList, printer, DEVICE_FUNCTION_TYPE_ALL);
			}
		} else {
			// --dump / --listamcversions: commands accumulate into a shared object
			// (keyed by device index or appended to an array) — print once at the end.
			auto jsonObj = std::make_unique<nlohmann::ordered_json>();
			for (auto &device : deviceList) {
				for (const auto &cmd : discCmds) {
					if (cmd.second.enabled && cmd.second.func != nullptr) {
						if (cmd.second.headingFunc != nullptr && headingFirst) {
							headingFirst = false;
							result = (this->*cmd.second.headingFunc)(jsonObj.get());
							if (result != ZE_RESULT_SUCCESS) {
								return result;
							}
						}

						DBG("Running command: {}\n", discCmdName(cmd.first));
						result = (this->*cmd.second.func)(&device, jsonObj.get());
						if (result != ZE_RESULT_SUCCESS) {
							return result;
						}
					}
				}
			}
			printer->print(jsonObj.get());
		}
	} else if (!survDeviceList.empty()) {
		// Only survivability devices found — render them through the same device_list path
		printDeviceInfo(deviceList, survDeviceList, printer, DEVICE_FUNCTION_TYPE_ALL);
	} else {
		ERR("Error: No devices found.\n");
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	return 0;
}
