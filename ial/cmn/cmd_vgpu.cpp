/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_vgpu.h"
#include "debug.h"
#include "printer.h"
#include <CLI/CLI.hpp>
#include "table_builder.h"
#include <osvf.h>
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <functional>
#include "utility/compat/format.h"
#include <array>
#include <stdexcept>
#include <unordered_map>

static std::unordered_map<vgpuCmdType, vgpuCmdStruct> vgpuCmds = {
	// NOLINT(cert-err58-cpp,cppcoreguidelines-avoid-non-const-global-variables,misc-use-anonymous-namespace)
	{VGPU_HELP, {.canRunOnIGPU = true}},
	{VGPU_JSON, {.canRunOnIGPU = true}},
	{VGPU_DEVICE, {.canRunOnIGPU = true}},
	{VGPU_PRECHECK, {.func = &cmdVgpu::precheck, .canRunOnIGPU = true}},
	{VGPU_NUMBER, {.canRunOnIGPU = true}},
	{VGPU_CREATE, {.func = &cmdVgpu::create, .canRunOnIGPU = true, .required = Privilege::Admin}},
	{VGPU_REMOVE, {.func = &cmdVgpu::remove, .canRunOnIGPU = true, .required = Privilege::Admin}},
	{VGPU_LIST, {.func = &cmdVgpu::listGpus, .canRunOnIGPU = true}},
	{VGPU_STATS, {.func = &cmdVgpu::stats, .canRunOnIGPU = true}},
	{VGPU_LMEM, {.canRunOnIGPU = false}},
};

/**
 * @brief Adds help commands to the provided help list.
 *
 * @param helpList A pointer to a list of help commands.
 */
void cmdVgpu::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.emplace_back(TITLE, "Create and remove virtual GPUs in SRIOV configuration");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Usage: %s vgpu [Options]", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --precheck", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [deviceId] -c -n [vGpuNumber] [--lmem vGpuMemorySize]",
						  progName.c_str());
	helpList.emplace_back(HEADING,
						  "%s vgpu --device [pciBdfAddress] -c -n [vGpuNumber] "
						  "[--lmem vGpuMemorySize]",
						  progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [deviceId] -r", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [pciBdfAddress] -r", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [deviceId] -l", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [pciBdfAddress] -l", progName.c_str());
	helpList.emplace_back(HEADING, "%s vgpu --device [deviceId] -s", progName.c_str());
	helpList.emplace_back(BLANK);
	helpList.emplace_back(TITLE, "Options:");
	helpList.emplace_back(HEADING, "-h,--help                   Print this help message and exit");
	helpList.emplace_back(HEADING, "-j,--json                   Print result in JSON format");
	helpList.emplace_back(BLANK);
	helpList.emplace_back(HEADING, "--device,--id               Device ID or PCI BDF address");
	helpList.emplace_back(HEADING, "--precheck,--query          Check if BIOS "
								   "settings are ready to create virtual GPUs");
	helpList.emplace_back(HEADING, "-c,--create                 Create the virtual GPUs");
	helpList.emplace_back(HEADING, "-n                          The number of virtual GPUs to create");
	helpList.emplace_back(HEADING, "--lmem                      Memory size per virtual GPU in MiB, a multiple of 2 "
								   "(discrete GPUs only).");
	helpList.emplace_back(HEADING, "                            One value applies to every virtual GPU, or give one "
								   "value per virtual GPU.");
	helpList.emplace_back(HEADING, "                            If omitted, the driver gives each virtual GPU its "
								   "default size.");
	helpList.emplace_back(HEADING,
						  "                            Examples: -n 3 --lmem 4096    -n 3 --lmem 8192,4096,4096");
	helpList.emplace_back(HEADING, "-r,--remove                 Remove all "
								   "virtual GPUs on the specified physical GPU");
	helpList.emplace_back(HEADING, "-l,--list,--supported       List all virtual "
								   "GPUs on the specified physical GPU");
	helpList.emplace_back(HEADING, "-s,--stats,--utilization    Show statistics data of all virtual GPUs");

	printHelp(helpList, helpType);
	helpList.clear();
}

/**
 * @brief Removes leading and trailing spaces and tabs.
 *
 * @param[in] value The string to trim.
 * @return A copy of @p value without leading or trailing spaces and tabs, or an
 *         empty string if @p value contains only whitespace.
 */
std::string cmdVgpu::trimWhitespace(const std::string &value)
{
	const size_t first = value.find_first_not_of(" \t");
	if (first == std::string::npos) {
		return "";
	}
	return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

/**
 * @brief Parses a string made only of decimal digits.
 *
 * Signs, whitespace and any other characters are rejected.
 *
 * @param[in] digits The string to parse.
 * @param[in] max The largest value accepted.
 * @param[out] value The parsed number, valid only on success.
 * @return true on success; false if @p digits is empty, contains a non-digit or
 *         exceeds @p max.
 */
bool cmdVgpu::parseDecimal(const std::string &digits, uint64_t max, uint64_t &value)
{
	if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) {
		return false;
	}
	value = 0;
	for (const char digit : digits) {
		const auto d = static_cast<uint64_t>(digit - '0');
		if (value > (max - d) / 10) {
			return false;
		}
		value = value * 10 + d;
	}
	return true;
}

/**
 * @brief Parses the -n value of `vgpu --create`.
 *
 * Accepts a positive whole number only; anything else (signs, decimals,
 * trailing text, zero, overflow) is rejected with a message saying why.
 *
 * @param[in] arg The -n value as typed by the user.
 * @param[out] count The number of virtual GPUs, set only on success.
 * @param[out] error User-facing reason, set only on failure.
 * @return true if @p arg is a valid virtual GPU count, false otherwise.
 */
bool cmdVgpu::parseVgpuCount(const std::string &arg, uint32_t &count, std::string &error)
{
	const std::string value = trimWhitespace(arg);
	uint64_t parsed = 0;

	if (value.empty()) {
		error = "-n requires the number of virtual GPUs to create, e.g. -n 2.";
		return false;
	}
	if (value[0] == '-') {
		error = "The number of virtual GPUs must be greater than zero, got '" + value + "'.";
		return false;
	}
	if (value.find_first_not_of("0123456789") != std::string::npos) {
		error = "Invalid number of virtual GPUs '" + value + "'. Use a whole number, e.g. -n 2.";
		return false;
	}
	// SR-IOV TotalVFs is a 16-bit field, so no device supports more; the device's own limit is checked later
	if (!parseDecimal(value, UINT16_MAX, parsed)) {
		error = "The number of virtual GPUs '" + value + "' is too large. The most any device supports is 65535.";
		return false;
	}
	if (parsed == 0) {
		error = "The number of virtual GPUs must be greater than zero.";
		return false;
	}
	count = static_cast<uint32_t>(parsed);
	return true;
}

/**
 * @brief Parses one --lmem entry into bytes.
 *
 * The entry is a size in MiB, optionally suffixed with "M" or "MiB" (case
 * insensitive). It must be positive and a multiple of the VF LMEM alignment.
 *
 * @param[in] token The entry as typed, e.g. "4096", "4096M" or "4096MiB".
 * @param[in] label How to refer to the entry in messages, e.g. "virtual GPU 2".
 * @param[out] bytes The size in bytes, set only on success.
 * @param[out] error User-facing reason, set only on failure.
 * @return true if @p token is a valid memory size, false otherwise.
 */
bool cmdVgpu::parseVgpuMemorySize(const std::string &token, const std::string &label, uint64_t &bytes,
								  std::string &error)
{
	const std::string value = trimWhitespace(token);
	const size_t digitsEnd = value.find_first_not_of("0123456789");
	const std::string digits = value.substr(0, digitsEnd);
	std::string unit = digitsEnd == std::string::npos ? "" : value.substr(digitsEnd);
	std::transform(unit.begin(), unit.end(), unit.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	if (!value.empty() && value[0] == '-') {
		error = "Memory size for " + label + " must be greater than 0 MiB, got '" + value + "'.";
		return false;
	}
	if (digits.empty() || (!unit.empty() && unit != "m" && unit != "mib")) {
		const bool otherUnit = !unit.empty() && (unit[0] == 'g' || unit[0] == 't' || unit[0] == 'k');
		error = "Invalid memory size '" + value + "' for " + label + ". Use a whole number of MiB, e.g. 4096";
		error += otherUnit ? " (only MiB is supported, so 4G is written 4096)." : ".";
		return false;
	}

	uint64_t mib = 0;
	if (!parseDecimal(digits, UINT64_MAX / ONE_MB_IN_BYTES, mib)) {
		error = "Memory size '" + value + "' for " + label + " is too large.";
		return false;
	}
	if (mib == 0) {
		error = "Memory size for " + label + " must be greater than 0 MiB.";
		return false;
	}

	const uint64_t alignmentMib = VF_LMEM_ALIGNMENT_BYTES / ONE_MB_IN_BYTES;
	if (mib % alignmentMib != 0) {
		const uint64_t below = mib - mib % alignmentMib;
		const uint64_t above = below + alignmentMib;
		error = xpum::compat::format("Memory size {} MiB for {} is not a multiple of {} MiB. Use ", mib, label,
									 alignmentMib);
		error +=
			below == 0 ? xpum::compat::format("{} MiB.", above) : xpum::compat::format("{} or {} MiB.", below, above);
		return false;
	}

	bytes = mib * ONE_MB_IN_BYTES;
	return true;
}

/**
 * @brief Parses the --lmem value of `vgpu --create` into per-VF sizes.
 *
 * @p arg is a comma-separated list of sizes in MiB, optionally suffixed with
 * "M" or "MiB". A single value applies to every virtual GPU; otherwise there
 * must be exactly @p vfCount values, the first for VF1. Every size must be a
 * positive multiple of 2 MiB - sizes are never rounded.
 *
 * @param[in] arg The --lmem value as typed by the user.
 * @param[in] vfCount The number of virtual GPUs being created.
 * @param[out] sizes @p vfCount sizes in bytes, set only on success.
 * @param[out] error User-facing reason, set only on failure.
 * @return true if @p arg is valid for @p vfCount virtual GPUs, false otherwise.
 */
bool cmdVgpu::parseVgpuMemoryList(const std::string &arg, uint32_t vfCount, std::vector<uint64_t> &sizes,
								  std::string &error)
{
	std::vector<std::string> tokens;
	size_t start = 0;
	while (true) {
		const size_t comma = arg.find(',', start);
		tokens.push_back(arg.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
		if (comma == std::string::npos) {
			break;
		}
		start = comma + 1;
	}

	// An empty entry is a typing slip, report it before the value count it throws off
	for (size_t index = 0; index < tokens.size(); index++) {
		if (trimWhitespace(tokens[index]).empty()) {
			error = tokens.size() == 1 ? "--lmem requires a memory size in MiB, e.g. --lmem 4096."
									   : xpum::compat::format("Empty memory size at position {} in --lmem.", index + 1);
			return false;
		}
	}

	if (tokens.size() != 1 && tokens.size() != vfCount) {
		error = xpum::compat::format("--lmem has {} values but -n is {}. Give one value (the same size for every "
									 "virtual GPU) or exactly {} values, one per virtual GPU.",
									 tokens.size(), vfCount, vfCount);
		return false;
	}

	std::vector<uint64_t> parsed;
	for (size_t index = 0; index < tokens.size(); index++) {
		const std::string label = tokens.size() == 1 ? "each virtual GPU" : "virtual GPU " + std::to_string(index + 1);
		uint64_t bytes = 0;
		if (!parseVgpuMemorySize(tokens[index], label, bytes, error)) {
			return false;
		}
		parsed.push_back(bytes);
	}

	if (parsed.size() == 1) {
		parsed.assign(vfCount, parsed[0]);
	}
	sizes = std::move(parsed);
	return true;
}

/**
 * @brief Performs pre-check validation for vGPU operations
 *
 * This function validates system requirements and prerequisites for vGPU functionality.
 * Currently implemented as a placeholder for future vGPU validation logic.
 *
 * @param d[in] Pointer to device information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful pre-check validation
 */
ze_result_t cmdVgpu::precheck(devInfo *d)
{
	TRACING();
	vf *v = d->dev->getVF();
	DeviceSriovInfo deviceInfo = {};
	pci *p = d->dev->getPCI();

	deviceInfo.bdfAddress = p->getBDFStr();
	deviceInfo.drmPath = d->dev->getDrmDevPath();

	bool vmxOk = v->vmxSupport();
	bool sriovOk = v->sriovSupport(&deviceInfo);
	bool iommuOk = v->iommuSupport();

	nlohmann::ordered_json result;
	result["vmx_flag"] = vmxOk ? "Pass" : "Fail";
	result["vmx_message"] = vmxOk ? "" : "No VMX/SVM flag. Please ensure Intel VT or AMD-V is enabled in BIOS";
	result["sriov_status"] = sriovOk ? "Pass" : "Fail";
	result["sriov_message"] = sriovOk ? ""
									  : "SR-IOV is disabled or sriov_totalvfs is 0. Please set the related BIOS "
										"settings and kernel command line parameters.";
	result["iommu_status"] = iommuOk ? "Pass" : "Fail";
	result["iommu_message"] =
		iommuOk ? "" : "IOMMU is disabled. Please set the related BIOS settings and kernel command line parameters.";

	if (vgpuCmds[vgpuCmdType::VGPU_JSON].enabled) {
		JsonPrinter().print(&result);
	} else {
		TableBuilder table;
		table.addColumn("Property", 12, Align::Left)
			.addColumn("Result", 8, Align::Left)
			.addColumn("Message", 80, Align::Left);
		table.addRow("VMX Flag", result["vmx_flag"].get<std::string>(), result["vmx_message"].get<std::string>());
		table.addRow("SR-IOV", result["sriov_status"].get<std::string>(), result["sriov_message"].get<std::string>());
		table.addRow("IOMMU", result["iommu_status"].get<std::string>(), result["iommu_message"].get<std::string>());
		PRINT("{}", table.toString().c_str());
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Creates a new virtual GPU instance
 *
 * This function implements the logic to create a new vGPU instance on the specified device.
 * Currently implemented as a placeholder for future vGPU creation functionality.
 *
 * @param d Pointer to device information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful vGPU creation
 */
ze_result_t cmdVgpu::create(devInfo *d)
{
	TRACING();

	ze_result_t result = ZE_RESULT_SUCCESS;
	DeviceSriovInfo deviceInfo = {};
	zes_device_ecc_properties_t eccState = {};
	pci *p = d->dev->getPCI();
	vf *v = d->dev->getVF();
	ecc *e = d->dev->getECC();

	// -n and --lmem were validated by run(); only the device-dependent rules remain
	deviceInfo.vGpuNumber = requestedVfCount;

	const bool isIntegratedGpu = d->dev->isIGPU();
	if (!isIntegratedGpu) {
		// Without --lmem the list stays empty and the driver gives each virtual GPU its default size
		deviceInfo.vGpuMemorySizes = requestedVfLmem;
	}

	// Ensure that we aren't executing from a VF
	if (p->getFuncType() == devFuncType::DEVICE_FUNCTION_TYPE_VIRTUAL) {
		ERR("Error: Cannot create virtual GPUs from a virtual function (VF).\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	// Fill in some info in deviceInfo that is needed by lower level functions
	deviceInfo.isIGPU = isIntegratedGpu;
	deviceInfo.bdfAddress = p->getBDFStr();
	deviceInfo.drmPath = d->dev->getDrmDevPath();
	if (e->getState(d->zesDeviceHdl, &eccState) == ZE_RESULT_SUCCESS) {
		deviceInfo.eccState = eccState.currentState;
	}

	// Create the VFs
	result = v->createVFs(&deviceInfo);

	if (result == 0) {
		if (isIntegratedGpu || deviceInfo.vGpuMemorySizes.empty()) {
			PRINT("Successfully created {} virtual GPUs on device {}.\n", deviceInfo.vGpuNumber,
				  p->getBDFStr().c_str());
		} else if (std::adjacent_find(deviceInfo.vGpuMemorySizes.begin(), deviceInfo.vGpuMemorySizes.end(),
									  std::not_equal_to<>()) == deviceInfo.vGpuMemorySizes.end()) {
			PRINT("Successfully created {} virtual GPUs with {} MiB memory each on device {}.\n", deviceInfo.vGpuNumber,
				  deviceInfo.vGpuMemorySizes.front() / ONE_MB_IN_BYTES, p->getBDFStr().c_str());
		} else {
			std::string sizes;
			for (size_t index = 0; index < deviceInfo.vGpuMemorySizes.size(); index++) {
				sizes += xpum::compat::format("{}VF{} {} MiB", index == 0 ? "" : ", ", index + 1,
											  deviceInfo.vGpuMemorySizes[index] / ONE_MB_IN_BYTES);
			}
			PRINT("Successfully created {} virtual GPUs on device {}: {}.\n", deviceInfo.vGpuNumber,
				  p->getBDFStr().c_str(), sizes.c_str());
		}
	} else {
		ERR("Failed to create virtual GPUs on device {}.\n", p->getBDFStr().c_str());
	}

	return result == 0 ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Removes an existing virtual GPU instance
 *
 * This function implements the logic to remove an existing vGPU instance.
 * Currently implemented as a placeholder for future vGPU removal functionality.
 *
 * @param[in] d Pointer to device information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful vGPU removal
 */
ze_result_t cmdVgpu::remove(devInfo *d) // NOLINT(readability-convert-member-functions-to-static)
{
	TRACING();

	int result = 0;
	DeviceSriovInfo deviceInfo = {};
	vf *vfHandle = d->dev->getVF();
	pci *pciHandle = d->dev->getPCI();

	deviceInfo.isIGPU = d->dev->isIGPU();
	deviceInfo.bdfAddress = pciHandle->getBDFStr();

	// Remove the VFs
	result = vfHandle->removeVFs(&deviceInfo);
	if (result == 0) {
		PRINT("Successfully removed virtual GPUs on device {}.\n", pciHandle->getBDFStr().c_str());
	} else {
		ERR("Failed to remove virtual GPUs on device {}.\n", pciHandle->getBDFStr().c_str());
	}
	return result == 0 ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Builds the JSON representation of a vGPU (VF) list.
 *
 * @param vfList List of virtual/physical function descriptors to serialize.
 * @return Ordered JSON object of shape {"vgpu_list": [ ... ]}.
 */
nlohmann::ordered_json buildVgpuListJson(const std::vector<DeviceSriovInfo> &vfList)
{
	nlohmann::ordered_json jsonResult;
	jsonResult["vgpu_list"] = nlohmann::ordered_json::array();
	for (const auto &vfInfo : vfList) {
		nlohmann::ordered_json entry;
		entry["bdf_address"] = vfInfo.bdfAddress;
		entry["function_type"] = vfInfo.functionType == DEVICE_FUNCTION_TYPE_VIRTUAL ? "Virtual" : "Physical";
		entry["memory_physical_size_byte"] = vfInfo.vGpuMemorySize;
		jsonResult["vgpu_list"].push_back(entry);
	}
	return jsonResult;
}

/**
 * @brief Lists all available GPU devices for vGPU creation
 *
 * This function retrieves and displays all GPU devices available for vGPU operations.
 * Currently implemented as a placeholder for future GPU device listing functionality.
 *
 * @param d[in] Pointer to device information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful device listing
 */
ze_result_t cmdVgpu::listGpus(devInfo *d)
{
	TRACING();
	int result;
	DeviceSriovInfo deviceInfo = {};
	std::vector<DeviceSriovInfo> vfDeviceInfoList;
	vf *v = d->dev->getVF();
	pci *p = d->dev->getPCI();

	deviceInfo.isIGPU = d->dev->isIGPU();
	deviceInfo.bdfAddress = p->getBDFStr();
	deviceInfo.drmPath = d->dev->getDrmDevPath();

	// List the VFs
	result = v->listVFs(&deviceInfo, vfDeviceInfoList);
	if (result != 0) {
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	if (vgpuCmds[vgpuCmdType::VGPU_JSON].enabled) {
		nlohmann::ordered_json jsonResult = buildVgpuListJson(vfDeviceInfoList);
		JsonPrinter().print(&jsonResult);
	} else {
		for (const auto &vfInfo : vfDeviceInfoList) {
			TableBuilder table;
			table.addColumn("Property", 25, Align::Left).addColumn("Value", 40, Align::Left);

			const bool isVirtualFunction = vfInfo.functionType == DEVICE_FUNCTION_TYPE_VIRTUAL;

			table.addRow("PCI BDF Address", vfInfo.bdfAddress);
			table.addRow("Function Type", isVirtualFunction ? "Virtual" : "Physical");

			/*
			 * The LMEM figure represents different memory types depending on the function type,
			 * requiring different labels. For the PF, it represents vram_spare:
			 * memory reserved by the driver for the PF's use, which is deducted from the pool
			 * available to VFs (total - spare = available). For VFs, it represents
			 * vram_quota: the memory allocation granted to that specific VF from the shared pool.
			 */
			const char *memoryLabel = isVirtualFunction ? "LMEM Quota" : "LMEM Spare (PF reserved)";
			if (vfInfo.vGpuMemorySize > 0) {
				table.addRow(memoryLabel, xpum::compat::format("{} MiB", vfInfo.vGpuMemorySize / ONE_MB_IN_BYTES));
			} else {
				table.addRow(memoryLabel, "N/A (shared memory / iGPU)");
			}

			PRINT("{}", table.toString().c_str());
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieves statistics for virtual GPU instances
 *
 * This function collects and displays performance statistics for vGPU instances,
 * matching the legacy xpum-cli output format with utilization percentages.
 *
 * @param d Pointer to device information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful statistics retrieval
 */
ze_result_t cmdVgpu::stats(devInfo *d)
{
	TRACING();
	std::vector<VFStatsInfo> vfStatsList;
	vf *vfHandle = d->dev->getVF();
	pci *pciHandle = d->dev->getPCI();

	DeviceSriovInfo deviceInfo = {};
	deviceInfo.isIGPU = d->dev->isIGPU();
	deviceInfo.bdfAddress = pciHandle->getBDFStr();
	deviceInfo.drmPath = d->dev->getDrmDevPath();

	ze_result_t result = vfHandle->getVFStatsList(&deviceInfo, vfStatsList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get VF statistics.\n");
		return result;
	}

	if (vfStatsList.empty()) {
		PRINT("No virtual GPUs found on device {}.\n", pciHandle->getBDFStr().c_str());
		return ZE_RESULT_SUCCESS;
	}

	// Engine utilization N/A on every VF: the GPU PMU most likely refused the events.
	if (std::ranges::all_of(vfStatsList, [](const VFStatsInfo &s) { return s.gpuUtilization < 0.0; })) {
		noteUnavailable(Unavailable::VfEngineUtilization);
	}

	for (const auto &vfStats : vfStatsList) {
		static constexpr std::size_t bdfStringSize = 16; // "DDDD:BB:DD.F" max length
		char vfBdf
			[bdfStringSize]; // NOLINT(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)
		snprintf(vfBdf, sizeof(vfBdf), "%04x:%02x:%02x.%x", vfStats.domain, vfStats.bus, vfStats.device,
				 vfStats.function);

		double memPercent = -1.0;
		if (vfStats.vfDeviceMemSize > 0) {
			memPercent =
				(static_cast<double>(vfStats.memoryUtilized) / static_cast<double>(vfStats.vfDeviceMemSize)) * 100.0;
			memPercent = std::min(memPercent, 100.0);
		}

		TableBuilder table;
		table.addColumn("Metric", 26, Align::Left).addColumn("Value", 67, Align::Left);

		table.addSeparator();
		table.addSpanRow("Device Information");
		table.addSeparator();

		table.addRow("PCI BDF Address", vfBdf);
		table.addRow("GPU Utilization (%)",
					 vfStats.gpuUtilization >= 0.0 ? xpum::compat::format("{:.0f}", vfStats.gpuUtilization) : "N/A");
		table.addRow("Compute Engine Util(%)", vfStats.computeUtilization >= 0.0
												   ? xpum::compat::format("{:.0f}", vfStats.computeUtilization)
												   : "N/A");
		table.addRow("Render Engine Util (%)", vfStats.renderUtilization >= 0.0
												   ? xpum::compat::format("{:.0f}", vfStats.renderUtilization)
												   : "N/A");
		table.addRow("Media Engine Util (%)", vfStats.mediaUtilization >= 0.0
												  ? xpum::compat::format("{:.0f}", vfStats.mediaUtilization)
												  : "N/A");
		table.addRow("Copy Engine Util (%)",
					 vfStats.copyUtilization >= 0.0 ? xpum::compat::format("{:.0f}", vfStats.copyUtilization) : "N/A");
		table.addRow("GPU Memory Util (%)", memPercent >= 0.0 ? xpum::compat::format("{:.0f}", memPercent) : "N/A");

		table.addSeparator();

		PRINT("{}", table.toString().c_str());
	}

	return ZE_RESULT_SUCCESS;
}

namespace {

using VgpuCmdMap = std::unordered_map<vgpuCmdType, vgpuCmdStruct>;

// VF engine utilization is read through a system-wide GPU PMU (perf_event_open).

/// Clears @p cmds and declares vgpu's options on @p sub, bound into it. run() and needs() share it.
void declareOptions(CLI::App &sub, VgpuCmdMap &cmds)
{
	for (auto &[k, v] : cmds) {
		v.enabled = false;
		v.val.clear();
	}
	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", cmds[VGPU_JSON].enabled, "Print result in JSON format");
	sub.add_option("-d,--device,--id", cmds[VGPU_DEVICE].val,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1)")
		->each([&cmds](const std::string &) { cmds[VGPU_DEVICE].enabled = true; });
	sub.add_flag("--precheck,--query", cmds[VGPU_PRECHECK].enabled, "Check vGPU readiness");
	sub.add_option("-n,--number", cmds[VGPU_NUMBER].val, "Number of vGPUs to create")
		->each([&cmds](const std::string &) { cmds[VGPU_NUMBER].enabled = true; });
	sub.add_flag("-c,--create", cmds[VGPU_CREATE].enabled, "Create vGPUs");
	sub.add_flag("-r,--remove", cmds[VGPU_REMOVE].enabled, "Remove vGPUs");
	sub.add_flag("-l,--list,--supported", cmds[VGPU_LIST].enabled, "List vGPUs");
	sub.add_flag("-s,--stats,--utilization", cmds[VGPU_STATS].enabled, "Show vGPU stats");
	sub.add_option("--lmem", cmds[VGPU_LMEM].val,
				   "Local memory size per vGPU in MiB, one value or comma-separated per vGPU")
		->each([&cmds](const std::string &) { cmds[VGPU_LMEM].enabled = true; });
}

} // namespace

/**
 * @brief Creating or removing VFs needs Admin.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  @p cmdArgs does not parse; run() reports why.
 * @retval planFromOptions()             Otherwise: --create and --remove require Admin (see vgpuCmds).
 */
CommandPlan cmdVgpu::needs(std::span<char *const> cmdArgs) const
{
	VgpuCmdMap parsed = vgpuCmds;
	CLI::App sub;
	declareOptions(sub, parsed);
	if (!parsesCleanly(sub, cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	return planFromOptions(parsed);
}

/**
 * @brief Executes the vgpu run.
 *
 * @return int Returns 0 on success.
 */
int cmdVgpu::run(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;
	ze_result_t result;

	CLI::App sub{"Manage virtual GPUs (vGPU)", "vgpu"};
	declareOptions(sub, vgpuCmds);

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

	// Only one action can run per invocation; the dispatch loop below would otherwise pick one arbitrarily
	const int actionCount =
		static_cast<int>(vgpuCmds[VGPU_PRECHECK].enabled) + static_cast<int>(vgpuCmds[VGPU_CREATE].enabled) +
		static_cast<int>(vgpuCmds[VGPU_REMOVE].enabled) + static_cast<int>(vgpuCmds[VGPU_LIST].enabled) +
		static_cast<int>(vgpuCmds[VGPU_STATS].enabled);
	if (actionCount > 1) {
		ERR("Error: Specify only one of --precheck, -c/--create, -r/--remove, -l/--list or -s/--stats.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if ((vgpuCmds[VGPU_NUMBER].enabled || vgpuCmds[VGPU_LMEM].enabled) && !vgpuCmds[VGPU_CREATE].enabled) {
		ERR("Error: -n and --lmem can only be used with -c/--create.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// If create, delete or list commands are provided, then the user must also provide a device as well
	if ((vgpuCmds[vgpuCmdType::VGPU_CREATE].enabled || vgpuCmds[vgpuCmdType::VGPU_REMOVE].enabled ||
		 vgpuCmds[vgpuCmdType::VGPU_LIST].enabled) &&
		!vgpuCmds[vgpuCmdType::VGPU_DEVICE].enabled) {
		ERR("Error: Create/Remove/List require a device to be provided as a command line option.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Validate the create request before touching any device, so typing mistakes are reported first
	requestedVfCount = 0;
	requestedVfLmem.clear();
	if (vgpuCmds[VGPU_CREATE].enabled) {
		std::string error;
		if (!vgpuCmds[VGPU_NUMBER].enabled) {
			ERR("Error: -c/--create requires -n <number of virtual GPUs>.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (!parseVgpuCount(vgpuCmds[VGPU_NUMBER].val, requestedVfCount, error)) {
			ERR("Error: {}\n", error.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (vgpuCmds[VGPU_LMEM].enabled &&
			!parseVgpuMemoryList(vgpuCmds[VGPU_LMEM].val, requestedVfCount, requestedVfLmem, error)) {
			ERR("Error: {}\n", error.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	result = args->sm.findDevice(vgpuCmds[vgpuCmdType::VGPU_DEVICE].val.c_str(), &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'.\n", vgpuCmds[vgpuCmdType::VGPU_DEVICE].val.c_str());
		return result;
	}

	// Iterate through the device list and execute the command
	for (auto &device : deviceList) {
		// Gate unsupported command options on iGPU using per-command capability metadata.
		if (vgpuCmds[VGPU_LMEM].enabled && device.dev->isIGPU()) {
			ERR("Error: --lmem is not supported on integrated GPU device id {}: its virtual GPUs share system "
				"memory. Omit --lmem.\n",
				device.index);
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}
		for (const auto &cmd : vgpuCmds) {
			if (cmd.second.enabled && !cmd.second.canRunOnIGPU && device.dev->isIGPU()) {
				ERR("Command option is not supported for integrated GPU device id: {}\n", device.index);
				return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
			}
		}

		// Call the appropriate command function based on the command type
		for (const auto &cmd : vgpuCmds) {
			if (cmd.second.enabled && cmd.second.func != nullptr) {
				DBG("Running command: {}\n", vgpuCmdName(cmd.first));
				result = (this->*cmd.second.func)(&device);
				break;
			}
		}
	}
	return result;
}
