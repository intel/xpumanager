/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "pci.h"
#include "pci_sriov.h"
#include <assert.h>
#include <gscupd.h>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Suppress false positive warnings from GCC's static analysis of std::regex implementation
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include <regex>
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

// IGSC lists every MEI device of the system, about 300 ms with eight cards, and pci::init runs
// once per device. While a MeiDeviceListScope lives, the lookups share one list.
std::mutex meiListMutex;
int meiListScopes = 0;
std::optional<std::vector<pci_addr_mei_device>> sharedMeiList;

[[nodiscard]] bool sameAddress(const zes_pci_address_t &a, const zes_pci_address_t &b)
{
	return a.domain == b.domain && a.bus == b.bus && a.device == b.device && a.function == b.function;
}

/**
 * @brief Finds the MEI device of the GPU at @p address
 *
 * Lists the MEI devices through IGSC, or reuses the list taken earlier in the current
 * MeiDeviceListScope.
 *
 * @param[in] address PCI address of the GPU
 *
 * @retval path    The MEI device path, e.g. /dev/mei0
 * @retval nullopt No MEI device belongs to the GPU
 */
[[nodiscard]] std::optional<std::string> findMeiDevicePath(const zes_pci_address_t &address)
{
	const std::lock_guard lock{meiListMutex};
	std::vector<pci_addr_mei_device> fresh;
	if (meiListScopes == 0 || !sharedMeiList) {
		fresh = gscupd{}.getPCIAddrAndMeiDevices();
		if (meiListScopes > 0) {
			sharedMeiList = std::move(fresh);
		}
	}
	const auto &devices = meiListScopes > 0 ? *sharedMeiList : fresh;
	for (const auto &dv : devices) {
		if (sameAddress(dv.pciProps.address, address)) {
			return dv.meiDevicePath;
		}
	}
	return std::nullopt;
}

} // namespace

/**
 * @brief Starts sharing one list of the system's MEI devices among pci::init() calls.
 */
MeiDeviceListScope::MeiDeviceListScope()
{
	const std::lock_guard lock{meiListMutex};
	++meiListScopes;
}

/**
 * @brief Ends the sharing; once the last scope ends, the list is dropped.
 */
MeiDeviceListScope::~MeiDeviceListScope()
{
	const std::lock_guard lock{meiListMutex};
	if (--meiListScopes == 0) {
		sharedMeiList.reset();
	}
}

/**
 * @brief Gets PCI properties for a device
 *
 * This function retrieves comprehensive PCI configuration information for the
 * specified device, including PCI address, speed capabilities, bandwidth limits,
 * and generation information for system topology analysis.
 *
 * @param device Handle to the device
 * @param pciProps Pointer to structure to store PCI properties
 * @return ze_result_t ZE_RESULT_SUCCESS on successful property retrieval, error code otherwise
 */
ze_result_t pci::getProperties(zes_device_handle_t device, zes_pci_properties_t *pciProps)
{
	assert(pciProps);
	if (!pciProps) {
		ERR("Invalid argument: pciProps is null\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	memset(pciProps, 0, sizeof(zes_pci_properties_t));

	ze_result_t result = zesDevicePciGetProperties(device, pciProps);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("  - PCI Properties:\n");
	DBG("    - Address: {}:{}:{}.{}\n", pciProps->address.domain, pciProps->address.bus, pciProps->address.device,
		pciProps->address.function);
	DBG("    - Max Speed: {} Gen, {} lanes, Max bandwidth: {}\n", pciProps->maxSpeed.gen, pciProps->maxSpeed.width,
		(unsigned long long)pciProps->maxSpeed.maxBandwidth);

	DBG("    - haveBandwidthCounters: {}\n", pciProps->haveBandwidthCounters);
	DBG("    - havePacketCounters: {}\n", pciProps->havePacketCounters);
	DBG("    - haveReplayCounters: {}\n", pciProps->haveReplayCounters);
	return result;
}

/**
 * @brief Gets the current PCI state for a device
 *
 * This function retrieves the current PCI state information for the specified
 * device, including current speed, width, and bandwidth utilization for
 * real-time PCI performance monitoring.
 *
 * @param device Handle to the device
 * @return ze_result_t ZE_RESULT_SUCCESS on successful state retrieval, error code otherwise
 */
ze_result_t pci::getState(zes_device_handle_t device, zes_pci_link_status_t &pciLinkStatus)
{
	zes_pci_state_t pciState = {};
	ze_result_t result = zesDevicePciGetState(device, &pciState);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI state: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	pciLinkStatus = pciState.status;

	DBG("  - PCI State:");
	DBG("    - Status: {}\n", pciState.status);
	DBG("    - Stability Issues: {}\n", pciState.stabilityIssues);
	DBG("    - Quality Issues: {}\n", pciState.qualityIssues);
	DBG("    - Current Speed: {} Gen, {} lanes, {}Max bandwidth\n", pciState.speed.gen, pciState.speed.width,
		(unsigned long long)pciState.speed.maxBandwidth);
	return result;
}

/**
 * @brief Gets the current negotiated PCIe link speed for a device
 *
 * Retrieves the current PCIe state and returns the speed (generation and
 * width) of the negotiated link.
 *
 * @param device Handle to the device
 * @param speed Output structure filled with the current link speed
 * @return ze_result_t ZE_RESULT_SUCCESS on success, error code otherwise
 */
ze_result_t pci::getCurrentLinkSpeed(zes_device_handle_t device, zes_pci_speed_t &speed)
{
	zes_pci_state_t state{};
	ze_result_t result = zesDevicePciGetState(device, &state);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI state for link speed: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	speed = state.speed;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Gets PCI Base Address Registers (BARs) information for a device
 *
 * This function retrieves PCI BAR information for the specified device,
 * including memory-mapped I/O regions and their sizes for low-level
 * hardware access and memory mapping analysis.
 *
 * @param device Handle to the device
 * @return ze_result_t ZE_RESULT_SUCCESS on successful BAR retrieval, error code otherwise
 */
ze_result_t pci::getBars(zes_device_handle_t device)
{
	// This function is currently a placeholder.
	// Get PCI BARs of each device
	uint32_t barCount = 0;
	ze_result_t result = zesDevicePciGetBars(device, &barCount, nullptr);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI BAR count: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	std::vector<zes_pci_bar_properties_t> bars(barCount);
	result = zesDevicePciGetBars(device, &barCount, bars.data());
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI BAR properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("  - PCI BARs:\n");
	for (const auto &bar : bars) {
		DBG("    - Index: {}\n", bar.index);
		DBG("    - Base Address: 0x{:x}\n", bar.base);
		DBG("    - Size: 0x{:x}bytes\n", bar.size);
		DBG("    - Type: ");
		if (bar.type == ZES_PCI_BAR_TYPE_MMIO) {
			DBG("MMIO");
		} else if (bar.type == ZES_PCI_BAR_TYPE_ROM) {
			DBG("ROM");
		} else if (bar.type == ZES_PCI_BAR_TYPE_MEM) {
			DBG("MEM");
		} else {
			DBG("Other");
		}
		DBG("\n");
	}
	return result;
}

/**
 * @brief Gets PCI statistics for a device
 *
 * This function retrieves comprehensive PCI performance statistics for the
 * specified device, including bandwidth utilization, packet counts, and
 * replay counters for detailed PCI performance analysis.
 *
 * @param device Handle to the device
 * @param pciStats Pointer to structure to store PCI statistics
 * @return ze_result_t ZE_RESULT_SUCCESS on successful statistics retrieval, error code otherwise
 */
ze_result_t pci::getStats(zes_device_handle_t device, zes_pci_stats_t *pciStats)
{
	TRACING();

	if (!pciStats) {
		ERR("Invalid argument: pciStats is null\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	memset(pciStats, 0, sizeof(zes_pci_stats_t));

	ze_result_t result = zesDevicePciGetStats(device, pciStats);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get PCI stats: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("  - PCI Stats:");
	DBG("    - Timestamp: {}\n", pciStats->timestamp);
	DBG("    - Replay counter: {}\n", pciStats->replayCounter);
	DBG("    - Packet counter: {}\n", pciStats->packetCounter);
	DBG("    - Received Bytes: {}\n", pciStats->rxCounter);
	DBG("    - Transmitted Bytes: {}\n", pciStats->txCounter);

	return result;
}

/**
 * @brief Gets the PCIe downgrade state for a device
 *
 * This function retrieves the PCIe generation downgrade state information for the
 * specified device, including whether downgrade is supported, currently enabled,
 * and any pending actions required for the configuration to take effect.
 *
 * @param[in] device Handle to the device
 * @param[out] state Reference to PciDowngradeState structure to store the downgrade state
 * @return ze_result_t ZE_RESULT_SUCCESS on successful state retrieval, error code otherwise
 */
ze_result_t pci::getPciDowngradeState(const zes_device_handle_t &device, PciDowngradeState &state)
{
	TRACING();
	ze_result_t res;
	zes_pci_properties_t pciProps = {};
	zes_pci_link_speed_downgrade_ext_properties_t downProps = {};

	downProps.stype = ZES_STRUCTURE_TYPE_PCI_LINK_SPEED_DOWNGRADE_EXT_PROPERTIES;
	pciProps.pNext = &downProps;
	res = zesDevicePciGetProperties(device, &pciProps);
	if (res != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", res, l0_error_to_string(res));
		return res;
	}

	state.downgradeSupported = downProps.pciLinkSpeedUpdateCapable;
	if (!state.downgradeSupported) {
		DBG("PCIe Link Speed Downgrade is not supported\n");
		return ZE_RESULT_SUCCESS;
	}

	zes_pci_state_t pciState = {};
	zes_pci_link_speed_downgrade_ext_state_t downState = {};

	downState.stype = ZES_STRUCTURE_TYPE_PCI_LINK_SPEED_DOWNGRADE_EXT_STATE;
	pciState.pNext = &downState;
	res = zesDevicePciGetState(device, &pciState);
	if (res != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI State: 0x{:X} ({})\n", res, l0_error_to_string(res));
		return res;
	}

	state.downgradeEnabled = downState.pciLinkSpeedDowngradeStatus;

	DBG("  - PCIe Downgrade State:\n");
	DBG("    - Downgrade Supported: {}\n", state.downgradeSupported ? "Yes" : "No");
	DBG("    - Downgrade Enabled: {}\n", state.downgradeEnabled ? "Yes" : "No");
	DBG("    - Pending Action: {}\n", state.pendingAction);

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Sets the PCIe downgrade state for a device
 *
 * This function enables or disables PCIe generation downgrade for the specified device.
 * PCIe downgrade allows the device to operate at a lower PCIe generation for compatibility
 * or power management purposes. A device reset may be required for changes to take effect.
 *
 * @param[in] device Handle to the device
 * @param[in] enabled Boolean flag to enable (true) or disable (false) PCIe downgrade
 * @param[out] state Reference to PciDowngradeState structure to store the updated downgrade state
 * @return ze_result_t ZE_RESULT_SUCCESS on successful state update, error code otherwise
 */
ze_result_t pci::setPciDowngradeState(const zes_device_handle_t &device, bool enabled, PciDowngradeState &state)
{
	TRACING();

	// First check if PCIe downgrade is supported
	PciDowngradeState currentState = {};
	ze_result_t res = getPciDowngradeState(device, currentState);
	if (res != ZE_RESULT_SUCCESS) {
		ERR("Failed to get current PCIe downgrade state: 0x{:X} ({})\n", res, l0_error_to_string(res));
		return res;
	}

	if (!currentState.downgradeSupported) {
		ERR("PCIe Link Speed Downgrade is not supported on this device\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	ze_bool_t downState = (enabled == true) ? true : false;
	zes_device_action_t pendingAction = {};
	res = zesDevicePciLinkSpeedUpdateExt(device, downState, &pendingAction);
	if (res != ZE_RESULT_SUCCESS) {
		ERR("Failed to set PCIe downgrade state: 0x{:X} ({})\n", res, l0_error_to_string(res));
		return res;
	}

	// Update the output state structure
	state.downgradeSupported = currentState.downgradeSupported;
	state.downgradeEnabled = enabled;
	state.pendingAction = pendingAction;

	DBG("PCIe downgrade state set to: {}\n", enabled ? "enabled" : "disabled");
	DBG("Pending Action: {}\n", pendingAction);

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Checks if a string matches the Bus:Device.Function (BDF) format
 *
 * This function validates whether the provided string conforms to the standard
 * PCI BDF address format (domain:bus:device.function) and matches the device's
 * actual PCI address for device identification and filtering.
 *
 * @param bdf String containing the BDF address to validate
 * @return bool True if the BDF format is valid and matches this device, false otherwise
 */
bool pci::isBDF(const char *bdf)
{
	bool isValid = false;
	std::string bdfS(bdf);
	std::regex regexPattern(R"(([0-9a-fA-F]+):([0-9a-fA-F]+):([0-9a-fA-F]+)\.([0-9a-fA-F]+))");
	std::smatch match;

	if (std::regex_match(bdfS, match, regexPattern)) {
		std::string dmn = match[1];
		std::string b = match[2];
		std::string device = match[3];
		std::string function = match[4];

		if (dmn.length() > 4 || b.length() > 2 || device.length() > 2 || function.length() > 1) {
			ERR("Invalid PCI address format. Correct format example: 1234:05:06.7\n");
		} else {
			DBG("Valid PCI address format: {}\n", bdf);
			if (deviceProperties.pciProps.address.domain == strtoul(dmn.c_str(), nullptr, 16) &&
				deviceProperties.pciProps.address.bus == strtoul(b.c_str(), nullptr, 16) &&
				deviceProperties.pciProps.address.device == strtoul(device.c_str(), nullptr, 16) &&
				deviceProperties.pciProps.address.function == strtoul(function.c_str(), nullptr, 16)) {
				DBG("PCI address matches the device properties.\n");
				isValid = true;
			}
		}
	}
	return isValid;
}

/**
 * @brief  Gets the function type of a device: virtual when it is an SR-IOV VF, physical otherwise.
 *
 * @return devFuncType Returns the function type of the device.
 */
devFuncType pci::getFuncType()
{
	TRACING();
	return funcType;
}

/**
 * @brief Initializes the PCI management module for a device
 *
 * This function performs initial setup of PCI monitoring capabilities by
 * retrieving PCI properties and current state information for the specified
 * device for subsequent PCI analysis operations.
 *
 * @param device Handle to the device for PCI initialization
 * @return ze_result_t ZE_RESULT_SUCCESS on successful initialization, error code otherwise
 */
ze_result_t pci::init(zes_device_handle_t device)
{
	ze_result_t result;
	result = getProperties(device, &deviceProperties.pciProps);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get PCI properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	adoptAddress(deviceProperties.pciProps.address);
	return result;
}

/**
 * @brief Initializes the PCI module from an address alone, for a device sysman does not report.
 *
 * Only the address, the BDF string and the MEI device path are known; every
 * other PCI property stays zero.
 *
 * @param[in] address  PCI address of the device.
 */
void pci::initFromAddress(const zes_pci_address_t &address)
{
	TRACING();
	deviceProperties.pciProps = {};
	deviceProperties.pciProps.address = address;
	adoptAddress(address);
}

/**
 * @brief Records @p address and finds the device's MEI path among the GSC devices igsc reports.
 *
 * @param[in] address  PCI address of the device.
 */
void pci::adoptAddress(const zes_pci_address_t &address)
{
	deviceProperties.meiDevicePath.clear();
	deviceProperties.fwStatus = "unknown";
	gfxFirmwareQueried = false;

	domain = address.domain;
	bus = address.bus;
	dev = address.device;
	func = address.function;
	snprintf(bdfStr, sizeof(bdfStr), "%04x:%02x:%02x.%01x", address.domain, address.bus, address.device,
			 address.function);
	// The function number does not tell a VF apart: VFs past the first few, or with ARI, can have function 0.
	// Fall back to it only where the OS cannot tell.
	const std::optional<bool> virtualFunction = isPciVirtualFunction(bdfStr);
	funcType = virtualFunction.value_or(func != 0) ? DEVICE_FUNCTION_TYPE_VIRTUAL : DEVICE_FUNCTION_TYPE_PHYSICAL;

	if (auto path = findMeiDevicePath(address)) {
		DBG("Found matching device: {}\n", path->c_str());
		deviceProperties.meiDevicePath = std::move(*path);
	}
}

/**
 * @brief Reads the GFX firmware version and status from the device's GSC, once.
 *
 * The query opens an IGSC session and asks the GSC firmware for its version, which costs
 * ~200 ms per device as root on some platforms; doing it on first use rather than in init()
 * means only callers that need either value pay for it. /dev/mei* is root-only, so
 * unprivileged callers fail fast.
 */
void pci::queryGfxFirmware()
{
	if (gfxFirmwareQueried) {
		return;
	}
	gfxFirmwareQueried = true;
	if (!deviceProperties.meiDevicePath.empty()) {
		gscupd gsc;
		auto info = gsc.readGfxFirmware(deviceProperties.meiDevicePath);
		deviceProperties.fwStatus = std::move(info.status);
		gfxFwVersion = std::move(info.version);
	}
}

/**
 * @brief Reports the GFX firmware status read from the device's GSC.
 *
 * @retval "unknown"  No MEI device matched this GPU, or the GSC could not be queried.
 * @retval other      The status reported by the GSC firmware.
 */
std::string pci::getFWStatus()
{
	queryGfxFirmware();
	return deviceProperties.fwStatus;
}

/**
 * @brief Finds the device's largest memory BAR and whether Resizable BAR is on for it.
 *
 * @param[in] device Sysman device handle.
 *
 * @retval {SUCCESS, bar}                         The largest memory BAR.
 * @retval {ZE_RESULT_ERROR_UNSUPPORTED_FEATURE}  The device reports no memory BAR.
 * @retval {Other}                                The error from zesDevicePciGetBars.
 */
MemoryBarQuery pci::getMemoryBar(zes_device_handle_t device)
{
	uint32_t barCount = 0;
	ze_result_t result = zesDevicePciGetBars(device, &barCount, nullptr);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get PCI BAR count: 0x{:X} ({})\n", static_cast<uint32_t>(result), l0_error_to_string(result));
		return {result, std::nullopt};
	}
	std::vector<zes_pci_bar_properties_1_2_t> resizable(barCount);
	std::vector<zes_pci_bar_properties_t> bars(barCount);
	for (uint32_t i = 0; i < barCount; ++i) {
		resizable[i].stype = ZES_STRUCTURE_TYPE_PCI_BAR_PROPERTIES_1_2;
		bars[i].stype = ZES_STRUCTURE_TYPE_PCI_BAR_PROPERTIES;
		bars[i].pNext = &resizable[i];
	}
	result = zesDevicePciGetBars(device, &barCount, bars.data());
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get PCI BAR properties: 0x{:X} ({})\n", static_cast<uint32_t>(result),
			l0_error_to_string(result));
		return {result, std::nullopt};
	}
	std::optional<MemoryBar> largest;
	for (uint32_t i = 0; i < barCount; ++i) {
		if (bars[i].type == ZES_PCI_BAR_TYPE_MEM && (!largest || bars[i].size > largest->size)) {
			largest = MemoryBar{.size = bars[i].size,
								.resizableSupported = resizable[i].resizableBarSupported != 0,
								.resizableEnabled = resizable[i].resizableBarEnabled != 0};
		}
	}
	if (!largest) {
		return {ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, std::nullopt};
	}
	return {ZE_RESULT_SUCCESS, largest};
}

/**
 * @brief Reports the GFX firmware version read directly from the device's GSC.
 *
 * Same string as the Level Zero GFX firmware version, without enumerating every firmware
 * component first.
 *
 * @retval std::nullopt No MEI device matched this GPU, or the GSC could not be queried.
 * @retval version      The GFX firmware version.
 */
std::optional<std::string> pci::getGfxFwVersion()
{
	queryGfxFirmware();
	return gfxFwVersion;
}

/**
 * @brief Performs comprehensive PCI monitoring runtime operations
 *
 * This function executes a complete PCI monitoring cycle including statistics
 * retrieval, state checking, and BAR information gathering for thorough PCI
 * performance analysis and system topology assessment.
 *
 * @param device Handle to the device for PCI operations
 * @return ze_result_t ZE_RESULT_SUCCESS on successful execution, error code otherwise
 */
ze_result_t pci::zesRun(zes_device_handle_t device)
{
	zes_pci_stats_t pciStats = {};
	zes_pci_link_status_t pciLinkStatus = ZES_PCI_LINK_STATUS_UNKNOWN;

	getState(device, pciLinkStatus);
	getBars(device);
	getStats(device, &pciStats);

	return ZE_RESULT_SUCCESS;
}
