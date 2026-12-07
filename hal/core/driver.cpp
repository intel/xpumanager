/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "driver.h"
#include "driver_util.h"
#include "cperlog.h"
#include "hal.h"
#include "l0_loader_trace.h"
#include "sysman.h"
#include <loader/ze_loader.h>
#include <eu_stall.h>
#include <os.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>
#include <ze_api.h>
#include "utility/compat/format.h"
#include "utility/bdf/bdf.h"

namespace {

/// The PCI address spelled by a canonical BDF ("dddd:bb:dd.f").
[[nodiscard]] std::optional<zes_pci_address_t> addressOf(std::string_view bdf)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	bool parsed = true;
	const auto field = [bdf, &parsed](std::size_t pos, std::size_t len) {
		uint32_t value = 0;
		const char *last = bdf.data() + pos + len;
		const auto [end, ec] = std::from_chars(bdf.data() + pos, last, value, 16);
		parsed = parsed && ec == std::errc{} && end == last;
		return value;
	};
	const zes_pci_address_t address{
		.domain = field(0, 4), .bus = field(5, 2), .device = field(8, 2), .function = field(11, 1)};
	return parsed ? std::optional{address} : std::nullopt;
}

} // namespace

/**
 * @brief Sets the print/debug level for the driver and synchronizes across modules
 *
 * This function ensures that debug level changes are properly synchronized between
 * different compilation units (CLI and library) when using separate builds like meson.
 *
 * @param lvl Debug level to set (e.g., DBG, INFO, WARN, ERR, NO_PRINT)
 */
void driver::setPrintLvl(LogLevel lvl) { setDbgLvlExtended(static_cast<int>(lvl)); }

LogLevel driver::getPrintLvl() { return static_cast<LogLevel>(getDbgLvlExtended()); }

void driver::forceDebugSync(LogLevel lvl) { setDbgLvlExtended(static_cast<int>(lvl)); }

/**
 * @brief Initializes the Level Zero API.
 *
 * This function initializes the Level Zero API with the ZE_INIT_FLAG_GPU_ONLY flag.
 * It retrieves the number of available drivers and their handles.
 *
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::zeInitialize()
{
	TRACING();
	ze_result_t result = zeInit(ZE_INIT_FLAG_GPU_ONLY);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to initialize Level Zero. Error code: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("ZE API initialized successfully.\n");

	// Discover the number of ze driver instances
	result = zeDriverGet(&driverCount, nullptr);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get driver handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Allocate space for ze driver handles
	zeDrivers = new ze_driver_handle_t[driverCount];
	if (zeDrivers == nullptr) {
		ERR("Failed to allocate memory for driver handles.\n");
		return ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY;
	}
	memset(zeDrivers, 0, sizeof(ze_driver_handle_t) * driverCount);

	DBG("Number of zeDrivers: {}\n", driverCount);

	// Retrieve driver handles
	result = zeDriverGet(&driverCount, zeDrivers);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get driver handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Initializes the ZES (Ze Management Services) API.
 *
 * This function initializes the ZES API with the ZE_INIT_FLAG_GPU_ONLY flag.
 * It retrieves the number of available ZES drivers and their handles, as well as all ZES devices.
 *
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::zesInitialize()
{
	TRACING();
	uint32_t zesDriverCount = 0;

	ze_result_t result = zesInit(ZE_INIT_FLAG_GPU_ONLY);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to initialize ZES API: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("ZES API initialized successfully.\n");

	// Discover the number of zes driver instances
	result = zesDriverGet(&zesDriverCount, nullptr);
	if (result != ZE_RESULT_SUCCESS || zesDriverCount == 0) {
		ERR("Failed to get driver count: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Number of zesDrivers: {}\n", zesDriverCount);

	// Allocate space for zes driver handles
	zesDrivers = new zes_driver_handle_t[zesDriverCount];
	if (zesDrivers == nullptr) {
		ERR("Failed to allocate memory for driver handles.\n");
		return ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY;
	}
	memset(zesDrivers, 0, sizeof(zes_driver_handle_t) * zesDriverCount);

	// Retrieve driver handles
	result = zesDriverGet(&zesDriverCount, zesDrivers);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get driver handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// The way that zes devices work is that they are associated with a single zes driver only.
	// So we have to enumerate all the zesDevices here, and then pass them to the device class.
	// There we can associate the zesDevices with the zeDevices.
	result = zesDeviceGet(zesDrivers[0], &totalZesDevicesCount, nullptr);
	if (result != ZE_RESULT_SUCCESS || totalZesDevicesCount == 0) {
		ERR("Failed to get device count: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	totalZesDevices = new zes_device_handle_t[totalZesDevicesCount];
	if (totalZesDevices == nullptr) {
		ERR("Failed to allocate memory for zes device handles.\n");
		return ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY;
	}
	memset(totalZesDevices, 0, sizeof(zes_device_handle_t) * totalZesDevicesCount);

	result = zesDeviceGet(zesDrivers[0], &totalZesDevicesCount, totalZesDevices);

	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Reads the state of a Sysman device from the device state extension.
 *
 * The state is a zes_device_ext_state_t chained to zesDeviceGetState(); see xpum::detail::knownDevState()
 * for when it is known.
 *
 * @param[in] zesDev Sysman handle of the device.
 * @param[in] bdf    PCI address of the device, for the log.
 * @param[in] usable The device is listed as a usable device, see xpum::detail::knownDevState().
 *
 * @return The ZES_DEVICE_STATE_EXT_FLAG_* values of the device, or std::nullopt when the driver cannot tell.
 */
std::optional<zes_device_state_ext_flags_t> driver::readDevState(zes_device_handle_t zesDev, const std::string &bdf,
																 bool usable)
{
	zes_device_ext_state_t extState{};
	extState.stype = ZES_STRUCTURE_TYPE_DEVICE_EXT_STATE;
	zes_device_state_t state{};
	state.stype = ZES_STRUCTURE_TYPE_DEVICE_STATE;
	state.pNext = &extState;
	const ze_result_t result = zesDeviceGetState(zesDev, &state);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get the device state of {}: 0x{:X} ({})\n", bdf, result, l0_error_to_string(result));
	} else {
		DBG("Device state flags of {}: 0x{:X}\n", bdf, extState.flags);
	}
	return xpum::detail::knownDevState(result, extState.flags, usable);
}

/**
 * @brief Initializes the driver and its associated devices.
 *
 * This function initializes the Level Zero and ZES APIs, retrieves driver handles,
 * and initializes each device associated with the drivers. It also configures the
 * `ZET_ENABLE_METRICS` environment variable.
 * On xe debug/CI kernels where the EU stall firmware path is broken, this function forces
 * EU metrics off before Level Zero initialization to avoid a firmware hang followed by a
 * crash in libze_intel_gpu.so.
 * Users may also set `XPU_SMI_DISABLE_EU_METRICS=1` to force EU metrics off on any kernel.
 *
 * @param[in] runtime How much of the compute runtime to bring up. ComputeRuntime::NoEngines
 *                    sets NEO_L0_SYSMAN_NO_CONTEXT_MODE, so the runtime initializes no engine and
 *                    submits no work, and refuses EU stall streams (refuseEuStallStreams()), so
 *                    the metrics library skips its IP sampling probe. The OA metrics still work.
 *
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::init(ComputeRuntime runtime) // NOLINT(readability-function-cognitive-complexity)
{
	TRACING(); // NOLINT(misc-const-correctness)
	// Every device's pci::init() looks its MEI node up; one listing serves them all.
	const MeiDeviceListScope meiDevices;

	// Keep EU metrics disabled for explicit user override or on affected kernels
	// before Level Zero initialization.
	std::string unsafeKernelRelease;
	const bool euMetricsSafe{
		euMetricsSafeOnThisKernel(&unsafeKernelRelease)}; // NOLINT(cppcoreguidelines-init-variables)
	if (euMetricsSafe) {
		SETENV("ZET_ENABLE_METRICS", "1"); // NOLINT(concurrency-mt-unsafe)
	} else if (hasEnv("XPU_SMI_DISABLE_EU_METRICS")) {
		ERR("XPU_SMI_DISABLE_EU_METRICS is set; leaving ZET_ENABLE_METRICS disabled.\n");
	} else if (!unsafeKernelRelease.empty()) {
		ERR("xe EU stall firmware known-broken on this kernel ({}); "
			"disabling ZET_ENABLE_METRICS to prevent crash.\n",
			unsafeKernelRelease);
	}

	// The runtime reads its environment once, when sysman loads it, so this precedes zesInit.
	if (runtime == ComputeRuntime::NoEngines) {
		SETENV("NEO_L0_SYSMAN_NO_CONTEXT_MODE", "1"); // NOLINT(concurrency-mt-unsafe)
		refuseEuStallStreams();
		DBG("Compute runtime without engines: no engine contexts, no EU stall streams.\n");
	}

	// The loader reads its logging variables at zesInit.
	xpum::l0_loader_trace::enableLoaderLogging();

	// Set COMPOSITE device hierarchy mode to ensure zeDeviceGet returns root devices.
	// zesDeviceGet always returns root device handles.
	// Setting to COMPOSITE mode ensures correct device mapping via UUID.
	SETENV("ZE_FLAT_DEVICE_HIERARCHY", "COMPOSITE");

	// Set ZE_ENABLE_PCI_ID_DEVICE_ORDER to ensure consistent device ordering
	SETENV("ZE_ENABLE_PCI_ID_DEVICE_ORDER", "1");

	// A management tool sees every device, whatever mask was set for applications.
	// ZE_AFFINITY_MASK hides devices from zeDeviceGet but not from zesDeviceGet, so a
	// masked-out healthy GPU would otherwise be taken for one in survivability mode,
	// and device indices would no longer match those amc derives from sysfs.
	if (hasEnv("ZE_AFFINITY_MASK")) {
		DBG("Ignoring ZE_AFFINITY_MASK; xpu-smi reports all devices.\n");
		UNSETENV("ZE_AFFINITY_MASK");
	}

	ze_result_t result;

	result = zesInitialize();
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	// On the config --reset path the Level Zero compute runtime (zeInit) is
	// deliberately skipped: it creates execution queues on the device that
	// become stale after the reset and trigger warnings during cleanup at
	// process exit. Enumerating purely through sysman (zesInit) avoids
	// creating those queues while still giving us the handles needed to
	// perform the reset.
	if (runtime == ComputeRuntime::Off) {
		result = smOnlyEnumerate();
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
		initialized = true;
		return ZE_RESULT_SUCCESS;
	}

	// When the compute runtime cannot come up, e.g. with ZE_RESULT_ERROR_DEPENDENCY_UNAVAILABLE (missing
	// ReBAR, P2P dispatch failure, unsupported device ID) or because every GPU is in survivability mode, the
	// devices are enumerated through Sysman alone. They can still be monitored, reset and flashed through
	// Sysman, and they are numbered as amc and config --reset number them.
	result = zeInitialize();
	if (result != ZE_RESULT_SUCCESS) {
		DBG("zeInit failed: 0x{:X} ({}); falling back to sysman-only enumeration.\n", result,
			l0_error_to_string(result));
		result = smOnlyEnumerate();
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
		initialized = true;
		return ZE_RESULT_SUCCESS;
	}
	if (result == ZE_RESULT_SUCCESS) {
		// Use local vector to avoid memset on non-trivial type
		std::vector<devGroup> localDevs(driverCount);

		for (uint32_t i = 0; i < driverCount; i++) {
			ze_api_version_t apiVersion = {};
			result = zeDriverGetApiVersion(zeDrivers[i], &apiVersion);
			if (result == ZE_RESULT_SUCCESS) {
#define PRINT_API_VERSION(i, x)                                                                                        \
	case x:                                                                                                            \
		DBG("Driver {} API Version: {}\n", i, #x);                                                                     \
		break;

				switch (apiVersion) {
					PRINT_API_VERSION(i, ZE_API_VERSION_1_0);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_1);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_2);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_3);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_4);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_5);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_6);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_7);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_8);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_9);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_10);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_11);
					PRINT_API_VERSION(i, ZE_API_VERSION_1_12);
				default:
					DBG("Unknown version\n");
					break;
				}
			} else {
				ERR("Failed to get API version for driver {}. Error code: {}\n", i, result);
				return result;
			}

			DBG("\n==============================================\n");

			// Get zeDevices associated with the driver
			result = zeDeviceGet(zeDrivers[i], &localDevs[i].totalDevicesCount, nullptr);
			if (result != ZE_RESULT_SUCCESS) {
				ERR("Failed to get driver handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
				return result;
			}

			// Resize vectors for zeDevices and dev
			localDevs[i].zeDevices.resize(localDevs[i].totalDevicesCount);
			localDevs[i].dev = std::vector<device>(localDevs[i].totalDevicesCount);

			// Retrieve zeDevices for the driver
			result = zeDeviceGet(zeDrivers[i], &localDevs[i].totalDevicesCount, localDevs[i].zeDevices.data());
			if (result != ZE_RESULT_SUCCESS) {
				ERR("Failed to get device handles: 0x{:X} ({})\n", result, l0_error_to_string(result));
				return result;
			}

			for (uint32_t j = 0; j < localDevs[i].totalDevicesCount; j++) {
				DBG("Driver {} Device {}: {}\n", i, j, (void *)localDevs[i].zeDevices[j]);

				// Initialize each device in the group
				result = localDevs[i].dev[j].init(zeDrivers[i], zesDrivers[0], localDevs[i].zeDevices[j],
												  totalZesDevices, +totalZesDevicesCount);
				if (result != ZE_RESULT_SUCCESS) {
					ERR("Failed to initialize device for driver {}. Error code: {}\n", i, result);
					return result;
				}
			}
		}

		// Copy from local vector to raw array for DLL boundary
		devs = new devGroup[driverCount];
		for (uint32_t i = 0; i < driverCount; i++) {
			devs[i] = std::move(localDevs[i]);
		}
	}

	// zesDeviceGet lists every device, so each one's Sysman state is read. Every device the compute runtime does
	// not report, e.g. one in survivability mode, is listed after the reported devices, in PCI order, whatever its
	// state: zesDeviceGet ignores ZE_ENABLE_PCI_ID_DEVICE_ORDER, and getLevelZeroGpuOrder(), which numbers devices
	// without Level Zero for amc and config --reset, counts them too. A device the compute runtime reports keeps
	// its place and gets its state, so it is not listed twice.
	struct StateDevice
	{
		std::tuple<uint32_t, uint32_t, uint32_t, uint32_t> address;
		zes_device_handle_t handle;
		zes_device_state_ext_flags_t state;
	};
	std::vector<StateDevice> stateDevices;
	for (uint32_t k = 0; k < totalZesDevicesCount; k++) {
		const zes_device_handle_t handle = totalZesDevices[k];
		// A device the compute runtime reports was matched to its Sysman handle by UUID in device::init().
		device *reportedDev = nullptr;
		for (devGroup &dg : reportedGroups()) {
			for (device &dev : dg.dev) {
				if (dev.getZesDevice() == handle) {
					reportedDev = &dev;
				}
			}
		}
		if (reportedDev != nullptr) {
			if (const auto state = readDevState(handle, reportedDev->getBDFStr(), true); state.has_value()) {
				reportedDev->setDevState(*state);
			}
			continue;
		}
		// The PCI address identifies the device in every command, so one whose address cannot be read is left out.
		zes_pci_properties_t pciProps{};
		pciProps.stype = ZES_STRUCTURE_TYPE_PCI_PROPERTIES;
		result = zesDevicePciGetProperties(handle, &pciProps);
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to read the PCI address of a device the compute runtime does not report: 0x{:X} ({}). The "
				"device is not listed.\n",
				result, l0_error_to_string(result));
			continue;
		}
		char bdfStr[BDF_STR_LEN];
		snprintf(bdfStr, sizeof(bdfStr), "%04x:%02x:%02x.%01x", pciProps.address.domain, pciProps.address.bus,
				 pciProps.address.device, pciProps.address.function);
		const std::optional<zes_device_state_ext_flags_t> state = readDevState(handle, bdfStr, false);
		// A device whose state cannot be read is listed as "unknown".
		if (!state.has_value()) {
			ERR("Cannot tell the state of device {}: the Level Zero driver does not report it.\n", bdfStr);
		}
		stateDevices.push_back(
			{{pciProps.address.domain, pciProps.address.bus, pciProps.address.device, pciProps.address.function},
			 handle,
			 state.value_or(0)});
	}
	if (!stateDevices.empty()) {
		std::ranges::sort(stateDevices, {}, &StateDevice::address);
		svZesDevs.zesDriver = zesDrivers[0];
		svZesDevs.survDevCount = static_cast<uint32_t>(stateDevices.size());
		svZesDevs.survDevices = new device[svZesDevs.survDevCount];
		for (uint32_t devIndex = 0; devIndex < svZesDevs.survDevCount; devIndex++) {
			svZesDevs.survDevices[devIndex].smDevInit(zesDrivers[0], stateDevices[devIndex].handle);
			svZesDevs.survDevices[devIndex].setDevState(stateDevices[devIndex].state);
		}
	}

	initialized = true;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Enumerates devices using sysman handles only (no zeInit).
 *
 * Mirrors the device set that findDevice()/findOneToken() expect: a single
 * devGroup holding every sysman device, each initialised through smDevInit()
 * so its BDF, PCI, and VF instances are usable. Because the Level Zero compute
 * runtime is never initialised, the ze* handles remain null and the device is
 * driven purely through sysman — which is all that resetDevice() needs.
 * Devices are numbered as init() numbers them (healthy first, then survivability,
 * each in PCI order), so a device ID means the same GPU on both paths and in amc.
 *
 * zesInitialize() must have already populated totalZesDevices /
 * totalZesDevicesCount before this is called.
 *
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::smOnlyEnumerate()
{
	TRACING();

	if (totalZesDevices == nullptr || totalZesDevicesCount == 0) {
		ERR("No sysman devices available for reset-path enumeration.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	// zesDeviceGet ignores ZE_ENABLE_PCI_ID_DEVICE_ORDER, so put the devices in the order
	// init() numbers them: healthy GPUs first, then survivability ones, each in PCI order.
	// The compute runtime that tells those apart in init() is not loaded here, so use the
	// order predicted from the OS, the same one amc uses. Devices it does not list (or every
	// device, where the OS layer cannot predict the order) follow in PCI order.
	std::vector<std::string> predicted;
	std::ignore = getLevelZeroGpuOrder(&predicted);
	struct OrderedDevice
	{
		size_t rank; // position in the predicted order, or predicted.size() if absent
		std::tuple<uint32_t, uint32_t, uint32_t, uint32_t> address;
		zes_device_handle_t handle;
	};
	std::vector<OrderedDevice> ordered;
	ordered.reserve(totalZesDevicesCount);
	for (uint32_t k = 0; k < totalZesDevicesCount; k++) {
		zes_pci_properties_t pciProps{};
		pciProps.stype = ZES_STRUCTURE_TYPE_PCI_PROPERTIES;
		// A device whose PCI address cannot be read is not in the predicted order, so it is numbered last.
		if (const ze_result_t pciResult = zesDevicePciGetProperties(totalZesDevices[k], &pciProps);
			pciResult != ZE_RESULT_SUCCESS) {
			ERR("Failed to read the PCI address of Sysman device {}: 0x{:X} ({}). It is numbered after the other "
				"devices.\n",
				k, pciResult, l0_error_to_string(pciResult));
		}
		char bdfStr[BDF_STR_LEN];
		snprintf(bdfStr, sizeof(bdfStr), "%04x:%02x:%02x.%01x", pciProps.address.domain, pciProps.address.bus,
				 pciProps.address.device, pciProps.address.function);
		const auto found = std::ranges::find(predicted, std::string_view{bdfStr});
		ordered.push_back(
			{static_cast<size_t>(found - predicted.begin()),
			 {pciProps.address.domain, pciProps.address.bus, pciProps.address.device, pciProps.address.function},
			 totalZesDevices[k]});
	}
	std::ranges::sort(ordered, [](const OrderedDevice &a, const OrderedDevice &b) {
		return std::tie(a.rank, a.address) < std::tie(b.rank, b.address);
	});

	// A single synthetic driver group holds all sysman devices. findOneToken()
	// walks devs[0..driverCount) and indexes devices sequentially, which is the
	// same ordering the compute-runtime path produces for a single driver.
	driverCount = 1;
	std::vector<devGroup> localDevs(driverCount);
	localDevs[0].totalDevicesCount = totalZesDevicesCount;
	localDevs[0].dev = std::vector<device>(totalZesDevicesCount);
	localDevs[0].zeDevices.assign(totalZesDevicesCount, nullptr);

	for (uint32_t j = 0; j < totalZesDevicesCount; j++) {
		ze_result_t result = localDevs[0].dev[j].smDevInit(zesDrivers[0], ordered[j].handle);
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to sysman-initialize device {} on reset path: 0x{:X} ({})\n", j, result,
				l0_error_to_string(result));
			return result;
		}
		DBG("Sysman-only device {}: {}\n", j, localDevs[0].dev[j].getBDFStr());
		if (const auto state = readDevState(ordered[j].handle, localDevs[0].dev[j].getBDFStr(), true);
			state.has_value()) {
			localDevs[0].dev[j].setDevState(*state);
		}
	}

	// Copy from local vector to raw array for DLL boundary (matches init()).
	devs = new devGroup[driverCount];
	for (uint32_t i = 0; i < driverCount; i++) {
		devs[i] = std::move(localDevs[i]);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Destructor for the driver class.
 *
 * This destructor releases the memory allocated for driver and device handles.
 */
driver::~driver()
{
	if (devs != nullptr) {
		delete[] devs;
		devs = nullptr;
	}
	// Clean up the ZE driver handles
	if (zeDrivers != nullptr) {
		delete[] zeDrivers;
		zeDrivers = nullptr;
	}
	// Clean up the ZES driver handles
	if (zesDrivers != nullptr) {
		delete[] zesDrivers;
		zesDrivers = nullptr;
	}

	// Clean up the ZES device handles
	if (totalZesDevices != nullptr) {
		delete[] totalZesDevices;
		totalZesDevices = nullptr;
	}

	// Clean up survivability devices
	if (svZesDevs.survDevices != nullptr) {
		delete[] svZesDevs.survDevices;
		svZesDevs.survDevices = nullptr;
		svZesDevs.survDevCount = 0;
	}
}

/**
 * @brief Retrieves and prints the extension properties for a given Level Zero driver.
 *
 * This function retrieves and prints the extension properties supported by the specified Level Zero driver.
 *
 * @param driver The handle to the Level Zero driver.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::getExtensionProperties(ze_driver_handle_t drvr)
{
	uint32_t extensionCount = 0;
	ze_result_t result = zeDriverGetExtensionProperties(drvr, &extensionCount, NULL);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get extension count. Error code: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	if (extensionCount == 0) {
		DBG("No extensions available for this driver.\n");
		return ZE_RESULT_SUCCESS;
	}

	std::vector<ze_driver_extension_properties_t> extensions(extensionCount);

	result = zeDriverGetExtensionProperties(drvr, &extensionCount, extensions.data());
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get extension properties. Error code: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Extension Properties:\n");
	for (uint32_t i = 0; i < extensionCount; ++i) {
		DBG("  Extension {}: {}, version 0x{:X}\n", i + 1, extensions[i].name, extensions[i].version);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieves and prints the properties of a given Level Zero driver.
 *
 * This function retrieves and prints the properties of the specified Level Zero driver,
 * including its UUID and driver version.
 *
 * @param driver The handle to the Level Zero driver.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::getDriverProperties(ze_driver_handle_t drvr)
{
	ze_driver_properties_t driverProperties = {};
	ze_result_t result = zeDriverGetProperties(drvr, &driverProperties);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get driver properties. Error code: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Driver Properties:\n");
	DBG("  UUID: ");
	for (int j = 0; j < ZE_MAX_DRIVER_UUID_SIZE; ++j) {
		DBG("{:02x}", driverProperties.uuid.id[j]);
	}
	DBG("\n");
	DBG("  Driver Version: 0x{:X}\n", driverProperties.driverVersion);
	return result;
}

/**
 * @brief Retrieves and prints the IPC (Inter-Process Communication) properties of a Level Zero driver.
 *
 * This function retrieves and prints the IPC properties of the specified Level Zero driver,
 * indicating whether it supports passing memory allocations and event pools between processes.
 *
 * @param driver The handle to the Level Zero driver.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::getIpcProperties(ze_driver_handle_t drvr)
{
	ze_driver_ipc_properties_t ipcProperties;
	ze_result_t result = zeDriverGetIpcProperties(drvr, &ipcProperties);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get IPC properties. Error code: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// If successful, print the IPC properties
	DBG("IPC Properties:\n");
	DBG("  Supports passing memory allocations between processes: {}\n",
		ipcProperties.flags & ZE_IPC_PROPERTY_FLAG_MEMORY ? "Yes" : "No");
	DBG("  Supports passing event pools between processes: {}\n",
		ipcProperties.flags & ZE_IPC_PROPERTY_FLAG_EVENT_POOL ? "Yes" : "No");

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Runs the functions related to the driver class and its associated devices.
 *
 * This function iterates over each driver and its associated devices, retrieving driver properties,
 * IPC properties, and extension properties. It then runs the device operations for each device.
 *
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::run()
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	// Check if the driver has been initialized
	if (!initialized) {
		ERR("Driver not initialized. Call init() first.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	// Iterate over each driver and get extension properties
	for (uint32_t i = 0; i < driverCount; i++) {
		getDriverProperties(zeDrivers[i]);
		getIpcProperties(zeDrivers[i]);
		getExtensionProperties(zeDrivers[i]);

		// Run device operations
		for (uint32_t j = 0; j < devs[i].totalDevicesCount; j++) {
			result = devs[i].dev[j].run();
			if (result != ZE_RESULT_SUCCESS) {
				ERR("Failed to run device operations: 0x{:X} ({})\n", result, l0_error_to_string(result));
			}
		}
	}
	return result;
}

/**
 * @brief Gets the Level Zero loader's own entry from its component list.
 *
 * The loader registers itself before any layer, so its entry is always first. The
 * layers that follow are not reported: they share the loader's version and carry
 * nothing of diagnostic value. The full list is still fetched because the loader
 * contract allows ZE_RESULT_ERROR_INVALID_SIZE for an undersized array.
 *
 * @retval LoaderComponent  The loader's name, library version and API level.
 * @retval std::nullopt      The loader is not initialized, the query failed, or it
 *                           reported no components. Never an error: this is
 *                           diagnostic data, and a build that cannot describe its
 *                           runtime must still describe itself.
 */
// A member rather than static on purpose: the loader only answers once zeInit has
// run, and an initialized driver instance is what guarantees that.
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
std::optional<LoaderComponent> driver::getLoaderComponent()
{
	size_t count = 0;
	ze_result_t result = zelLoaderGetVersions(&count, nullptr);
	if (result != ZE_RESULT_SUCCESS || count == 0) {
		DBG("zelLoaderGetVersions count query returned 0x{:X} ({}), {} components\n", result,
			l0_error_to_string(result), count);
		return std::nullopt;
	}

	std::vector<zel_component_version_t> raw(count);
	result = zelLoaderGetVersions(&count, raw.data());
	if (result != ZE_RESULT_SUCCESS) {
		DBG("zelLoaderGetVersions data query returned 0x{:X} ({})\n", result, l0_error_to_string(result));
		return std::nullopt;
	}
	// The loader may report fewer components than the count query promised.
	raw.resize(std::min(count, raw.size()));
	if (raw.empty()) {
		return std::nullopt;
	}

	const zel_component_version_t &v = raw.front();
	// component_name is a fixed-size char array that the loader is not required to
	// NUL-terminate when the name fills it exactly, so bound the search by its size.
	const std::string_view name{v.component_name, sizeof(v.component_name)};
	// The ZE_MAJOR_VERSION / ZE_MINOR_VERSION split, done on unsigned operands: both
	// ze_api_version_t and the macros' own literals are signed.
	constexpr uint32_t majorShift = 16U;
	constexpr uint32_t minorMask = 0xFFFFU;
	const auto spec = static_cast<uint32_t>(v.spec_version);
	return LoaderComponent{
		.name = std::string{name.substr(0, name.find('\0'))},
		.version = xpum::compat::format("{}.{}.{}", v.component_lib_version.major, v.component_lib_version.minor,
										v.component_lib_version.patch),
		.specVersion = xpum::compat::format("{}.{}", spec >> majorShift, spec & minorMask),
	};
}

/**
 * @brief Gets the version of the Level Zero loader itself.
 *
 * @retval version       The loader library version, "major.minor.patch".
 * @retval std::nullopt  The loader reported no components; see getLoaderComponent().
 */
std::optional<std::string> driver::getLoaderVersion()
{
	const auto loader = getLoaderComponent();
	if (!loader.has_value()) {
		return std::nullopt;
	}
	return loader->version;
}

/*
 * @brief Retrieves logs and saves them to a specified file.
 *
 * This function retrieves logs using the GETLOGS macro and saves them to the specified file.
 *
 * @param fileName The name of the file to save the logs to.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::getLogs(UNUSED std::string fileName)
{
	TRACING();
	// Result variable prevents MSVC /analyze warning C6326: Potential comparison of a constant with another constant
	int result = GETLOGS(fileName);
	return (result == 0) ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/*
 * @brief Reports whether crash log management is available on this platform.
 *
 * @return true when the OS layer can drive crash log operations (Linux with the
 *         iclg utility present), false otherwise.
 */
bool driver::crashlogSupported()
{
	TRACING();
	return CRASHLOG_AVAILABLE();
}

/*
 * @brief Queries the BDFs of every device that exposes a crash log source.
 *
 * @param[out] bdfs   Set filled with the BDF address of each available source.
 * @param[out] output Any diagnostic text produced while querying the sources.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::crashlogListSources(UNUSED std::set<std::string> &bdfs, UNUSED std::string &output)
{
	TRACING();
	int result = CRASHLOG_LIST_SOURCES(bdfs, output);
	return (result == 0) ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/*
 * @brief Runs an enable/disable/trigger/clear crash log operation for a device.
 *
 * @param[in]  verb   The iclg operation verb (e.g. "enable").
 * @param[in]  bdf    The target device's BDF address.
 * @param[out] output Any diagnostic text produced by the operation.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::crashlogControl(UNUSED const std::string &verb, UNUSED const std::string &bdf,
									UNUSED std::string &output)
{
	TRACING();
	int result = CRASHLOG_CONTROL(verb, bdf, output);
	return (result == 0) ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/*
 * @brief Extracts crash log records for a device into a directory.
 *
 * @param[in]  bdf       The target device's BDF address.
 * @param[in]  outputDir Directory to write records to; empty for the default.
 * @param[out] files     The path of each record actually written.
 * @param[out] output    Any diagnostic text produced by the operation.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::crashlogExtract(UNUSED const std::string &bdf, UNUSED const std::string &outputDir,
									UNUSED std::vector<std::string> &files, UNUSED std::string &output)
{
	TRACING();
	int result = CRASHLOG_EXTRACT(bdf, outputDir, files, output);
	return (result == 0) ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/*
 * @brief Decodes a single extracted crash log record to JSON.
 *
 * @param[in]  inputFile The extracted record to decode.
 * @param[in]  jsonFile  Destination path for the decoded JSON.
 * @param[out] output    Any diagnostic text produced by the operation.
 * @return ze_result_t indicating success or failure.
 */
ze_result_t driver::crashlogDecode(UNUSED const std::string &inputFile, UNUSED const std::string &jsonFile,
								   UNUSED std::string &output)
{
	TRACING();
	int result = CRASHLOG_DECODE(inputFile, jsonFile, output);
	return (result == 0) ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Reads a snapshot of the driver-scoped CPER (Common Platform Error Record) info log buffer.
 *
 * The CPER records are exposed through the standard Level Zero info log API and
 * are shared across all devices of the driver (single ring buffer). This reads whatever is
 * currently buffered into @p cperBlob.
 *
 * @param [out] cperBlob Receives the raw CPER buffer bytes.
 * @retval ZE_RESULT_SUCCESS
 * @retval ZE_RESULT_WARNING_DROPPED_DATA some records were too large for the ring buffer
 * @retval ZE_RESULT_ERROR_UNINITIALIZED  driver not initialized
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE extension unavailable
 */
ze_result_t driver::getCperLog(std::vector<uint8_t> &cperBlob, std::optional<std::string_view> instanceName,
							   CperBufferSizeKb bufferSizeKb, bool peek)
{
	TRACING();
	if (zesDrivers == nullptr) {
		ERR("Driver is not initialized.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	return collectCperLog(zesDrivers[0], cperBlob, instanceName, bufferSizeKb, peek);
}

/**
 * @brief Reads the driver-scoped CPER info log buffer with per-record metadata.
 *
 * Forwards to collectCperLogWithMetadata for the first initialized ZES driver handle.
 *
 * @param [out] cperBlob     Receives the raw CPER buffer bytes.
 * @param [out] metadata     Receives one descriptor per CPER record.
 * @param [in]  instanceName Optional named tracefs instance; nullopt uses the global buffer.
 * @param [in]  bufferSizeKb Optional per-CPU ring-buffer size in KB; nullopt keeps the driver default.
 * @retval ZE_RESULT_SUCCESS
 * @retval ZE_RESULT_WARNING_DROPPED_DATA some records were too large for the ring buffer
 * @retval ZE_RESULT_ERROR_UNINITIALIZED  driver not initialized
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE extension unavailable
 */
ze_result_t driver::getCperLogWithMetadata(std::vector<uint8_t> &cperBlob,
										   std::vector<zes_info_log_metadata_ext_t> &metadata,
										   std::optional<std::string_view> instanceName, CperBufferSizeKb bufferSizeKb,
										   bool peek)
{
	TRACING();
	if (zesDrivers == nullptr) {
		ERR("Driver is not initialized.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	return collectCperLogWithMetadata(zesDrivers[0], cperBlob, metadata, instanceName, bufferSizeKb, peek);
}

namespace hal {
std::string_view resultToString(ze_result_t result) { return l0_error_to_string(result); }
} // namespace hal

/**
 * @brief Resolves a single non-comma token (BDF address, numeric index, or empty) to a device.
 *
 * Empty @p token adds all devices. A purely numeric token matches by device index.
 * Any other token is matched against each device's BDF address.
 *
 * @param[in]  token       Single specifier: empty = all devices, numeric index, or BDF address.
 *                         Must not contain commas — use @c findDevice for comma-separated input.
 * @param[out] devList     Vector to append matching devices to.
 * @param[in]  includeSurv Also match survivability devices, indexed after every normal device
 *                         as discovery lists them.
 * @return @c ZE_RESULT_SUCCESS on success, @c ZE_RESULT_ERROR_INVALID_ARGUMENT if @p token
 *         is non-empty and does not match any known device.
 */
ze_result_t driver::findOneToken(std::string_view token, std::vector<devInfo> *devList, bool includeSurv)
{
	// Null-terminated copy required by isBDF (const char* API) — allocated once, outside the loop
	const std::string bdfStr{token};

	const std::optional<uint32_t> numericId = xpum::detail::parseUint32(token);

	const auto sizeBefore = devList->size();

	// Devices in index order: every normal device first, then the survivability devices when asked for.
	std::vector<std::span<device>> groups;
	for (devGroup &dg : reportedGroups()) {
		groups.emplace_back(dg.dev);
	}
	if (includeSurv) {
		groups.emplace_back(svZesDevs.survDevices, svZesDevs.survDevCount);
	}

	// Empty token means "all devices" — caller passed nullptr or "".
	if (token.empty()) {
		uint32_t deviceIndex = 0;
		for (std::span<device> group : groups) {
			for (device &dev : group) {
				DBG("No BDF provided, adding all devices.\n");
				dev.addInfo(devList, deviceIndex++);
			}
		}
	} else {
		uint32_t deviceIndex = 0;
		for (std::span<device> group : groups) {
			for (device &dev : group) {
				if (dev.isBDF(bdfStr.c_str())) {
					dev.addInfo(devList, deviceIndex);
					return ZE_RESULT_SUCCESS;
				}
				if (numericId && *numericId == deviceIndex) {
					DBG("Found device with index: {}\n", *numericId);
					dev.addInfo(devList, deviceIndex);
					return ZE_RESULT_SUCCESS;
				}
				deviceIndex++;
			}
		}
	}

	if (!token.empty() && devList->size() == sizeBefore) {
		ERR("Device not found: '{}'\n", bdfStr);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Finds one or more devices by BDF address, numeric index, or comma-separated list.
 *
 * Accepts a single token or a comma-separated list, e.g. @c "0,1" or @c "0000:03:00.0,1".
 * Each token is resolved via @c findOneToken independently, results are deduplicated by
 * device index while preserving order. Unrecognised tokens emit an error and are skipped;
 * the call succeeds as long as at least one token matched, unless @c FIND_DEVICE_ALL_TOKENS
 * is set, in which case any unrecognised token fails the call and nothing is appended. A
 * single unrecognised token (no comma) returns @c ZE_RESULT_ERROR_INVALID_ARGUMENT. If
 * @p bdf is nullptr or empty, all devices are added.
 *
 * Devices in survivability mode are only matched with @c FIND_DEVICE_SURVIVABILITY. Their
 * indices continue after every normal device, as discovery lists them.
 *
 * @param[in]  bdf     Device specifier: nullptr/empty = all, numeric index, BDF address,
 *                     or comma-separated combination of the above.
 * @param[out] devList Vector to append matching devices to.
 * @param[in]  flags   @c findDeviceFlags values combined with |.
 * @return @c ZE_RESULT_SUCCESS if at least one token matched (or input was empty).
 *         @c ZE_RESULT_ERROR_INVALID_ARGUMENT if a single token did not match any device, or
 *         any token did not with @c FIND_DEVICE_ALL_TOKENS.
 */
ze_result_t driver::findDevice(const char *bdf, std::vector<devInfo> *devList, uint32_t flags)
{
	const std::string_view bdfView{bdf != nullptr ? bdf : ""};
	const bool includeSurv = (flags & FIND_DEVICE_SURVIVABILITY) != 0;

	if (bdfView.find(',') == std::string_view::npos) {
		return findOneToken(bdfView, devList, includeSurv);
	}

	const auto sizeBefore = devList->size();
	bool allMatched = true;
	for (const auto token : bdfView | std::views::split(',')) {
		const std::string_view sv{token.begin(), token.end()};
		if (sv.empty()) {
			continue;
		}
		// Errors (device not found) are already logged by findOneToken; skip and continue.
		if (findOneToken(sv, devList, includeSurv) != ZE_RESULT_SUCCESS) {
			allMatched = false;
		}
	}
	if (!allMatched && (flags & FIND_DEVICE_ALL_TOKENS) != 0) {
		devList->resize(sizeBefore);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	xpum::detail::deduplicateByIndex(*devList);
	if (devList->size() == sizeBefore) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT; // no token matched anything
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Finds a survivability device based on its BDF address or index.
 *
 * This function searches for a survivability device based on its BDF address. If no BDF is
 * provided, it adds all survivability devices to the list.
 *
 * @param [in] bdf The BDF address of the device to find. If nullptr or empty, all survivability devices are added.
 * @param [out] survDevList A pointer to a vector to store the survivability device information.
 */
void driver::findSurvDevice(const char *bdf, std::vector<devInfo> *survDevList)
{
	// Surv device indices continue sequentially after all normal devices
	uint32_t deviceIndex = 0;
	for (const devGroup &dg : reportedGroups()) {
		deviceIndex += dg.totalDevicesCount;
	}

	const std::string_view bdfView{bdf ? bdf : ""};
	const std::optional<uint32_t> numericId = xpum::detail::parseUint32(bdfView);

	for (uint32_t k = 0; k < svZesDevs.survDevCount; k++) {
		device &dev = svZesDevs.survDevices[k];
		if (bdfView.empty()) {
			dev.addInfo(survDevList, deviceIndex);
		} else {
			if (dev.isBDF(bdf)) {
				dev.addInfo(survDevList, deviceIndex);
				return;
			} else if (numericId && *numericId == deviceIndex) {
				dev.addInfo(survDevList, deviceIndex);
				return;
			}
		}
		deviceIndex++;
	}
}

/**
 * @brief findDevice() for recovery: a BDF that Level Zero does not report still resolves.
 *
 * When the driver found no usable GPU, or not the one named, an Intel GPU
 * device at that BDF on the PCI bus resolves to a device that has no Level Zero
 * handles (see device::pciOnlyInit()); PCI reset and cold reset work on it.
 * Works whether or not init() succeeded, including when it failed partway. A
 * device index still needs Level Zero, which is what numbers the devices; a
 * PCI-only device is numbered after the reported and survivability devices.
 *
 * @param[in]  bdf      Comma-separated BDFs or device indices; empty means all reported devices.
 * @param[out] devList  Receives the matching devices.
 *
 * @retval ZE_RESULT_SUCCESS                At least one token matched (or @p bdf is empty).
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT No token matched; each miss has been logged.
 */
ze_result_t driver::findDeviceForRecovery(const char *bdf, std::vector<devInfo> *devList)
{
	TRACING();
	const std::string_view spec{bdf != nullptr ? bdf : ""};
	if (spec.empty()) {
		return findDevice(bdf, devList);
	}

	// Number PCI-only devices after the reported and survivability ones, so no two share an index.
	uint32_t firstPciOnlyIndex = svZesDevs.survDevCount;
	for (const devGroup &dg : reportedGroups()) {
		firstPciOnlyIndex += static_cast<uint32_t>(dg.dev.size());
	}

	const auto sizeBefore = devList->size();
	for (const auto part : spec | std::views::split(',')) {
		std::string token{part.begin(), part.end()};
		if (token.empty()) {
			continue;
		}
		if (!isValidBdf(token)) {
			if (findOneToken(token, devList, false) != ZE_RESULT_SUCCESS && !initialized) {
				ERR("Without a working Level Zero driver, address the device by PCI BDF (e.g. 0000:03:00.0).\n");
			}
			continue;
		}
		std::ranges::transform(token, token.begin(),
							   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

		bool reported = false;
		uint32_t index = 0;
		for (devGroup &dg : reportedGroups()) {
			for (device &dev : dg.dev) {
				if (!reported && dev.isBDF(token.c_str())) {
					dev.addInfo(devList, index);
					reported = true;
				}
				index++;
			}
		}
		if (reported) {
			continue;
		}
		if (device *dev = pciOnlyDevice(token)) {
			const auto position =
				std::ranges::find(pciOnlyDevs, dev, &std::unique_ptr<device>::get) - pciOnlyDevs.begin();
			DBG("{} is not reported by Level Zero; using it through PCI alone.\n", token);
			dev->addInfo(devList, firstPciOnlyIndex + static_cast<uint32_t>(position));
			continue;
		}
		ERR("Device not found: '{}' is not an Intel GPU on the PCI bus.\n", token);
	}
	xpum::detail::deduplicateByIndex(*devList);
	return devList->size() == sizeBefore ? ZE_RESULT_ERROR_INVALID_ARGUMENT : ZE_RESULT_SUCCESS;
}

/**
 * @brief The device at @p bdf without Level Zero, created the first time it is asked for.
 *
 * @param[in] bdf  Canonical lower-case BDF.
 *
 * @retval device   An Intel GPU (see isIntelGpu()) sits at @p bdf.
 * @retval nullptr  Nothing, or something else, sits there.
 */
device *driver::pciOnlyDevice(const std::string &bdf)
{
	TRACING();
	for (const auto &dev : pciOnlyDevs) {
		if (dev->isBDF(bdf.c_str())) {
			return dev.get();
		}
	}
	const auto address = addressOf(bdf);
	if (!address || !isIntelGpu(bdf)) {
		return nullptr;
	}
	auto &dev = pciOnlyDevs.emplace_back(std::make_unique<device>());
	dev->pciOnlyInit(*address);
	return dev.get();
}
