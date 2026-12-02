/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "firmware.h"
#include "extension_utils.h"
#include <amcupd.h>
#include <charconv>
#include <cstring>
#include <gscupd.h>
#include <optional>
#include <pldmextraction.h>
#include <board_cache.h>
#include <string>
#include <string_view>
#include <sysmanupd.h>
#include <tuple>
#include <utility>
#include <ze_api.h>

namespace {

/**
 * @brief Reads the TDP of a GPU's board from this boot's cache
 *
 * @param[in] bdf PCI BDF string of the GPU.
 *
 * @retval watts   The cached TDP in watts.
 * @retval nullopt Nothing is cached, or what is cached is not a TDP above zero.
 */
[[nodiscard]] std::optional<uint32_t> cachedTdpWatts(std::string_view bdf)
{
	const auto cached = loadCachedBoardValue(BoardValue::TdpWatts, bdf);
	if (!cached) {
		return std::nullopt;
	}
	uint32_t value = 0;
	const auto [ptr, ec] = std::from_chars(cached->data(), cached->data() + cached->size(), value);
	if (ec != std::errc{} || ptr != cached->data() + cached->size() || value == 0) {
		DBG("Ignoring invalid cached TDP '{}' for {}\n", *cached, bdf);
		return std::nullopt;
	}
	return value;
}

} // namespace

/**
 * @brief One PLDM ComponentIdentifier and the firmware type it is flashed as
 *
 * Together these rows are the only oracle for what a component in a composite package is: the
 * package carries no other hint about which endpoint an image belongs to. A component whose
 * identifier is absent from this table is never flashed.
 */
struct compositeComponentMap
{
	uint16_t id;			// ComponentIdentifier from the Component Image Information Area
	const char *name;		// identifier name, for progress lines and debug output
	int fw;					// firmware type to flash it as, MAX_FW_TYPE when there is no endpoint
	bool optIn;				// only flashed when the user explicitly asked for it (--fdo)
	const char *skipReason; // why it is not flashed by default, null when it is
};

// Every identifier a composite package can carry. Recovery images and the reserved identifier
// have no endpoint this stack can flash, so they are listed with MAX_FW_TYPE and skipped by name
// rather than falling into the "unknown identifier" case. The VR configuration is owned by the AMC,
// so in a composite package it is flashed as an AMC component over PLDM rather than through sysman.
static const compositeComponentMap compositeComponents[] = {
	{PLDM_COMPONENT_ID_UNUSED, "UNUSED", MAX_FW_TYPE, false, "the identifier is reserved and carries no image"},
	{PLDM_COMPONENT_ID_IFWI, "IFWI", FDO, true, "it is a device recovery image, pass --fdo to flash it"},
	{PLDM_COMPONENT_ID_AMC_RECOVERY, "AMC_RECOVERY", MAX_FW_TYPE, false, "recovery images are not flashed"},
	{PLDM_COMPONENT_ID_AMC, "AMC", AMC, false, nullptr},
	{PLDM_COMPONENT_ID_VR_CONFIG_RECOVERY, "VR_CONFIG_RECOVERY", MAX_FW_TYPE, false, "recovery images are not flashed"},
	{PLDM_COMPONENT_ID_VR_CONFIG, "VR_CONFIG", AMC, false, nullptr},
	{PLDM_COMPONENT_ID_GFX_CODE_RECOVERY, "GFX_CODE_RECOVERY", MAX_FW_TYPE, false, "recovery images are not flashed"},
	{PLDM_COMPONENT_ID_GFX_CODE, "GFX_CODE", GFX, false, nullptr},
	{PLDM_COMPONENT_ID_GFX_DATA_RECOVERY, "GFX_DATA_RECOVERY", MAX_FW_TYPE, false, "recovery images are not flashed"},
	{PLDM_COMPONENT_ID_GFX_DATA, "GFX_DATA", GFX_DATA, false, nullptr},
};

firmware::firmware() : firmwareCount(0), firmwareList(nullptr), propertiesList(nullptr), fwupdArray(nullptr)
{
	updateFWCmds = new updateFWCmdStruct[MAX_FW_TYPE]{
		{GFX, TOSTR(GFX), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateGfx, &fwupd::updateGfx, &fwupd::postUpdateGfx,
		 nullptr, "", ""},
		{GFX_DATA, TOSTR(GFX_DATA), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateGfxData, &fwupd::updateGfxData,
		 &fwupd::postUpdateGfxData, nullptr, "", ""},
		{GFX_CODE_DATA, TOSTR(GFX_CODE_DATA), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateGfxData, &fwupd::updateGfxData,
		 &fwupd::postUpdateGfxData, nullptr, "", ""},
		{OP_CODE, TOSTR(OP_CODE), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateOpCode, &fwupd::updateOpCode,
		 &fwupd::postUpdateOpCode, nullptr, "", ""},
		{OP_DATA, TOSTR(OP_DATA), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateOpData, &fwupd::updateOpData,
		 &fwupd::postUpdateOpData, nullptr, "", ""},
		{GFX_PSCBIN, TOSTR(GFX_PSCBIN), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateGfxPscBin, &fwupd::updateGfxPscBin,
		 &fwupd::postUpdateGfxPscBin, nullptr, "", ""},
		{FAN_TABLE, TOSTR(FAN_TABLE), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateFanTable, &fwupd::updateFanTable,
		 &fwupd::postUpdateFanTable, nullptr, "", ""},
		{VR_CONFIG, TOSTR(VR_CONFIG), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateVrConfig, &fwupd::updateVrConfig,
		 &fwupd::postUpdateVrConfig, nullptr, "", ""},
		{AMC, TOSTR(AMC), FWUPD_PREFERENCE_AMC, &fwupd::preUpdateAMC, &fwupd::updateAMC, &fwupd::postUpdateAMC, nullptr,
		 "", ""},
		{FDO, TOSTR(FDO), FWUPD_PREFERENCE_SYSMAN, &fwupd::preUpdateFdo, &fwupd::updateFdo, &fwupd::postUpdateFdo,
		 nullptr, "", ""},
		// COMPOSITE is not a firmware endpoint and so has no handlers of its own: updateFW() routes it
		// to updateComposite(), which unwraps the package and re-enters the rows above per component.
		{COMPOSITE, TOSTR(COMPOSITE), FWUPD_PREFERENCE_SYSMAN, nullptr, nullptr, nullptr, nullptr, "", ""},
	};
}

/**
 * @brief Destructor for the firmware class
 *
 * This destructor performs cleanup operations for the firmware management
 * object, releasing allocated memory for firmware update command structures
 * and firmware handle lists to ensure proper resource deallocation.
 */
firmware::~firmware()
{
	if (updateFWCmds) {
		delete[] updateFWCmds;
		updateFWCmds = nullptr;
	}

	if (firmwareList) {
		delete[] firmwareList;
		firmwareList = nullptr;
	}

	if (fwupdArray) {
		for (uint32_t i = 0; i < FWUPD_PREFERENCE_MAX; i++) {
			if (fwupdArray[i]) {
				delete fwupdArray[i];
				fwupdArray[i] = nullptr;
			}
		}
		delete[] fwupdArray;
		fwupdArray = nullptr;
	}
}

/**
 * @brief Enumerates all available firmware modules for a device
 *
 * This function discovers and catalogs all firmware components available
 * on the specified device, including graphics firmware, data firmware,
 * and other system firmware modules.
 *
 * A device that exposes no firmware is not an error here. Level Zero Sysman lists no GSC firmware
 * when it cannot use the IGSC library, possibly none at all, and an update of such a device
 * explains that, see runUpdateSequence().
 *
 * @param device Handle to the Level Zero Sysman device
 * @return ze_result_t ZE_RESULT_SUCCESS on successful enumeration, also when the device exposes no
 *         firmware, error code otherwise
 */
ze_result_t firmware::enumFirmwares(zes_device_handle_t device)
{
	ze_result_t result = zesDeviceEnumFirmwares(device, &firmwareCount, nullptr);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to enumerate firmwares. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	if (firmwareCount == 0) {
		DBG("Device has no firmwares.\n");
		return result;
	}

	DBG("Device has {} firmwares.\n", firmwareCount);

	firmwareList = new zes_firmware_handle_t[firmwareCount];
	result = zesDeviceEnumFirmwares(device, &firmwareCount, firmwareList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to retrieve firmware properties.\n");
		return result;
	}

	return result;
}

/**
 * @brief Retrieves properties for a specific firmware handle
 *
 * This function obtains detailed properties and information about a
 * specific firmware component, including version, type, and capabilities.
 *
 * A firmware whose name is not known here has no update path, so it is skipped; that is not an
 * error.
 *
 * @param firmwareHandle Handle to the specific firmware component
 * @return ze_result_t ZE_RESULT_SUCCESS on successful property retrieval, also for an unknown name,
 *         error code otherwise
 */
ze_result_t firmware::getProperties(zes_firmware_handle_t firmwareHandle)
{
	TRACING();
	int index = -1;
	zes_firmware_properties_t properties = {};
	properties.stype = ZES_STRUCTURE_TYPE_FIRMWARE_PROPERTIES;
	properties.pNext = nullptr;
	ze_result_t result = zesFirmwareGetProperties(firmwareHandle, &properties);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get firmware properties. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Firmware Name: {}, Version: {}\n", properties.name, properties.version);
	enumeratedNames.emplace_back(properties.name);
	DBG("Can control: {}\n", properties.canControl);
	if (STRCASECMP(properties.name, "GFX") == 0) {
		index = GFX;
	} else if (STRCASECMP(properties.name, "AMC") == 0) {
		index = AMC;
	} else if (STRCASECMP(properties.name, "GFX_DATA") == 0) {
		index = GFX_DATA;
	} else if (STRCASECMP(properties.name, "FLASH_OVERRIDE") == 0) {
		index = FDO;
	} else if (STRCASECMP(properties.name, "OPTIONROM") == 0) {
		index = OP_CODE;
	} else if (STRCASECMP(properties.name, "PSC") == 0) {
		index = GFX_PSCBIN;
	} else if (STRCASECMP(properties.name, "FANTABLE") == 0) {
		index = FAN_TABLE;
	} else if (STRCASECMP(properties.name, "VRCONFIG") == 0) {
		index = VR_CONFIG;
	} else {
		// For example a firmware type a newer driver adds. The properties were read, so the enumeration
		// has not failed: report success, without a handle to update.
		DBG("Firmware Type: Unknown\n");
		return ZE_RESULT_SUCCESS;
	}

	// Store the firmware handle and properties
	updateFWCmds[index].firmwareHandle = firmwareHandle;
	updateFWCmds[index].name = properties.name;
	updateFWCmds[index].version = properties.version;

	if (index == OP_CODE) {
		updateFWCmds[OP_DATA].firmwareHandle = firmwareHandle;
		updateFWCmds[OP_DATA].name = std::string("OP_DATA");
		updateFWCmds[OP_DATA].version = properties.version;
	}

	return result;
}

/**
 * @brief Gets the version string for a specific firmware type
 *
 * This function retrieves the version information for the specified
 * firmware type and copies it to the provided buffer.
 *
 * @param type The firmware type to query
 * @param bdfStr The BDF string of the device (e.g., "0000:00:02.0")
 * @param version Pointer to buffer to store the version string
 * @param size Size of the version buffer (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS if version retrieved,
 *         ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS if the AMC cannot be accessed by the caller,
 *         error code otherwise
 */
ze_result_t firmware::getFWversion(fwType type, const char *bdfStr, char *version, UNUSED uint32_t size)
{
	TRACING();

	ze_result_t result = ZE_RESULT_SUCCESS;
	if (type < GFX || type >= MAX_FW_TYPE) {
		ERR("Invalid firmware type: {}\n", type);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// The AMC version comes from the AMC itself, so the Sysman firmware enumeration, a round trip
	// to the GSC per device that costs up to ~0.75 s as root, is not needed for it.
	if (type == fwType::AMC && fwupdArray && fwupdArray[FWUPD_PREFERENCE_AMC]) {
		amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
		if (a->init() == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			return ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
		}
		// Only the version: reading the serial number too cost a FRU table read and lost the
		// version whenever the serial number could not be read.
		// A failed read clears the version rather than leaving one from an earlier call.
		updateFWCmds[AMC].version = a->amcGetVersionByBdf(bdfStr).value_or(std::string{});
		STRCPY_S(version, size, updateFWCmds[AMC].version.c_str());
		return result;
	}

	// A failed enumeration is logged where it happens and leaves the version empty, as when
	// enumeration ran in init().
	std::ignore = ensureEnumerated();

	STRCPY_S(version, size, updateFWCmds[type].version.c_str());

	return result;
}

/**
 * @brief Retrieve the AMC serial number for the GPU identified by bdfStr.
 *
 * Uses the already-initialized amcupd singleton (via fwupdArray[FWUPD_PREFERENCE_AMC]).
 * amcupd::init() is guarded by std::call_once, so AMC initialization only ever
 * happens once regardless of how many times this function is called.
 *
 * @param[in]  bdfStr     PCI BDF string of the GPU whose AMC serial number is requested.
 * @param[out] serialNum  Buffer to receive the null-terminated serial number string.
 * @param[in]  size       Size of serialNum buffer in bytes.
 * @return ZE_RESULT_SUCCESS on success, ZE_RESULT_ERROR_UNINITIALIZED when no AMC
 *         is registered for this device, ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS when the
 *         caller cannot access the AMC, ZE_RESULT_ERROR_NOT_AVAILABLE on lookup failure.
 */
ze_result_t firmware::getAmcSerialNumber(const char *bdfStr, char *serialNum, uint32_t size)
{
	TRACING();

	if (!fwupdArray || !fwupdArray[FWUPD_PREFERENCE_AMC]) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	if (!bdfStr || !serialNum || size == 0) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
	if (a == nullptr) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}
	if (a->init() == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		return ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
	}
	const auto sn = a->amcGetSerialNumberByBdf(std::string(bdfStr));
	if (!sn) {
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	STRCPY_S(serialNum, size, sn->c_str());
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieves the AMC FRU part number for the GPU identified by bdfStr.
 *
 * A part number cached earlier in this boot for the same device instance is used first: it
 * cannot change, and the AMC may be slow or busy with another process. One read live from the
 * AMC is cached for the rest of the boot.
 *
 * @param[in]  bdfStr   PCI BDF string of the GPU whose part number is requested.
 * @param[out] partNum  Buffer to receive the null-terminated part number string.
 * @param[in]  size     Size of the partNum buffer in bytes.
 *
 * @retval ZE_RESULT_SUCCESS                Part number retrieved successfully.
 * @retval ZE_RESULT_ERROR_UNINITIALIZED    No AMC entry present in fwupdArray or amcupd cast is null.
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT Null pointer or zero-size buffer passed.
 * @retval ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS The caller cannot access the AMC device.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE    AMC init failure, BDF not found, or part number retrieval failed.
 */
ze_result_t firmware::getAmcPartNumber(const char *bdfStr, char *partNum, uint32_t size)
{
	TRACING();

	if (!fwupdArray || !fwupdArray[FWUPD_PREFERENCE_AMC]) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	if (!bdfStr || !partNum || size == 0) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (const auto cached = loadCachedBoardValue(BoardValue::PartNumber, bdfStr); cached && cached->size() < size) {
		DBG("Part number of {} is from the cache: it was read from the AMC earlier in this boot\n", bdfStr);
		STRCPY_S(partNum, size, cached->c_str());
		return ZE_RESULT_SUCCESS;
	}

	amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
	if (a == nullptr) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}
	if (a->init() == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		return ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
	}

	// Taken before the read, so a card replaced during it does not get this part number cached
	const auto cacheKey = currentBoardCacheKey(bdfStr);
	std::string pn;
	if (a->amcGetPartNumberByBdf(std::string(bdfStr), pn) == -1) {
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	STRCPY_S(partNum, size, pn.c_str());
	DBG("Part number of {} read live from the AMC\n", bdfStr);
	if (cacheKey && !pn.empty()) {
		storeCachedBoardValue(BoardValue::PartNumber, bdfStr, pn, *cacheKey);
	}
	return ZE_RESULT_SUCCESS;
}
/**
 * @brief Tells whether Level Zero Sysman listed any firmware that it reaches through the IGSC library
 *
 * Sysman lists none of these types when it cannot use IGSC. It reaches FDO without IGSC, and AMC
 * is not GSC firmware, so neither counts.
 *
 * @param [in] cmds The MAX_FW_TYPE firmware update command rows, with the handles found by enumeration
 * @return bool true if a handle was found for at least one type that Sysman reaches through IGSC
 */
static bool igscFirmwareListed(const updateFWCmdStruct *cmds)
{
	for (uint32_t i = 0; i < MAX_FW_TYPE; i++) {
		if (cmds[i].fw != fwType::FDO && cmds[i].fw != fwType::AMC && cmds[i].firmwareHandle != nullptr) {
			return true;
		}
	}
	return false;
}

/**
 * @brief Runs the pre-update, update and post-update handlers of one firmware type
 *
 * The post-update handler is always given a chance to run, so a failed pre-update or update
 * still releases whatever the pre-update acquired.
 *
 * A failed update handler gets a generic error line, unless it has already printed its own, see
 * fwupd::failureAlreadyReported().
 *
 * A firmware type other than AMC that the device exposes no Level Zero handle for fails before any
 * handler runs. The error names the type and the device. It also points at the IGSC library when
 * the enumeration succeeded, the type is not FDO, Sysman listed none of the firmware it reaches
 * through IGSC, and xpu-smi's own IGSC can query the device's GSC.
 *
 * @param [in] cmd The firmware update command row to run
 * @param [in,out] fwInfo Pointer to firmware information structure containing update details; the
 *                 handlers may fill in its image buffer
 * @return ze_result_t ZE_RESULT_SUCCESS if update successful, error code otherwise
 */
ze_result_t firmware::runUpdateSequence(updateFWCmdStruct &cmd, firmwareInfo *fwInfo)
{
	TRACING();
	ze_result_t result = ZE_RESULT_SUCCESS;

	if (cmd.preference < 0 || cmd.preference >= FWUPD_PREFERENCE_MAX) {
		ERR("Invalid firmware update preference.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	if (cmd.preUpdateFunc == nullptr || cmd.updateFunc == nullptr || cmd.postUpdateFunc == nullptr) {
		ERR("Firmware type {} cannot be updated directly.\n", cmd.fwName.c_str());
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	// The firmware update class is based on the update preference
	fwupd *fw = fwupdArray[cmd.preference];

	if ((fwInfo->fwType != fwType::AMC) && fwInfo->firmwareHandle == nullptr) {
		// Sysman loads its own IGSC library to reach the GSC firmware. When it lists none of that firmware
		// although xpu-smi's IGSC can query this GPU's GSC, the library Sysman needs is missing or too old.
		// A device without a reachable GSC, such as an integrated GPU, lists none either and gets no hint,
		// and a failed enumeration has already been reported. getFWStatus() is "unknown" when IGSC cannot
		// query the GSC; it goes last, as it talks to the device.
		const bool igscUnusable = enumResult == ZE_RESULT_SUCCESS && fwInfo->fwType != fwType::FDO &&
								  fwInfo->dev != nullptr && !igscFirmwareListed(updateFWCmds) &&
								  fwInfo->dev->getPCI()->getFWStatus() != "unknown";
		// A device in survivability mode may expose only the firmware needed to recover it, so say so when
		// that is why the requested type is missing.
		const std::string survivability = (fwInfo->dev != nullptr && fwInfo->dev->isInSurvMode())
											  ? " in survivability mode (" + describeEnumerated() + ")"
											  : std::string();
		ERR("Level Zero Sysman exposes no {} firmware on device {}{}.{}\n", cmd.fwName.c_str(), fwInfo->deviceIndex,
			survivability.c_str(),
			igscUnusable ? " The GPU runtime needs the shared igsc library to reach the firmware; check that it is "
						   "installed."
						 : "");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// The flash override image only goes to a device that is in flash override mode. This covers
	// both -t FDO and the IFWI component of -t COMPOSITE --fdo, which is flashed through this row.
	if (fwInfo->fwType == fwType::FDO) {
		result = checkFlashOverride(fwInfo);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
	}

	// Call the corresponding pre-update, firmware update and post-update functions in the hal
	result = (fw->*cmd.preUpdateFunc)(fwInfo);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to pre-update firmware 0x{:X} ({})\n", result, l0_error_to_string(result));
		(fw->*cmd.postUpdateFunc)(fwInfo);
		return result;
	}
	result = (fw->*cmd.updateFunc)(fwInfo);
	if (result != ZE_RESULT_SUCCESS) {
		if (!fwupd::failureAlreadyReported(result)) {
			ERR("Failed to update firmware 0x{:X} ({})\n", result, l0_error_to_string(result));
		}
		(fw->*cmd.postUpdateFunc)(fwInfo);
		return result;
	}

	return (fw->*cmd.postUpdateFunc)(fwInfo);
}

/**
 * @brief Confirms the device is in flash override (FDO) mode before the FDO image is flashed
 *
 * Reads the device state through zesDeviceGetState() with zes_device_ext_state_t chained on pNext
 * and requires ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE. Some older drivers do not ignore an unknown
 * pNext as the spec requires and crash on it, so the extension is only attached when the driver
 * advertises ZES_DEVICE_EXT_STATE_NAME. When the mode cannot be confirmed the update is refused.
 *
 * @param [in] fwInfo Firmware information of the update, for the device index in messages
 * @retval ZE_RESULT_SUCCESS                   The device is in flash override mode
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The driver does not report the extended device state
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE       The device is not in flash override mode
 * @retval Other                               The error from reading the device state
 */
ze_result_t firmware::checkFlashOverride(const firmwareInfo *fwInfo)
{
	TRACING();

	if (zesDriver == nullptr || zesDevice == nullptr) {
		ERR("Cannot confirm that device {} is in flash override mode: it has no Level Zero Sysman handle.\n",
			fwInfo->deviceIndex);
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	const auto lookup = zes_ext::findExtensionVersion(zesDriver, ZES_DEVICE_EXT_STATE_NAME);
	if (lookup.queryError != ZE_RESULT_SUCCESS) {
		ERR("Cannot confirm that device {} is in flash override mode: failed to read the driver extensions. 0x{:X} "
			"({})\n",
			fwInfo->deviceIndex, static_cast<uint32_t>(lookup.queryError), l0_error_to_string(lookup.queryError));
		return lookup.queryError;
	}
	if (!lookup.version.has_value()) {
		ERR("Cannot confirm that device {} is in flash override mode: the Level Zero driver does not support {}.\n",
			fwInfo->deviceIndex, ZES_DEVICE_EXT_STATE_NAME);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	zes_device_ext_state_t extState{};
	extState.stype = ZES_STRUCTURE_TYPE_DEVICE_EXT_STATE;
	zes_device_state_t state{};
	state.stype = ZES_STRUCTURE_TYPE_DEVICE_STATE;
	state.pNext = &extState;
	const ze_result_t result = zesDeviceGetState(zesDevice, &state);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Cannot confirm that device {} is in flash override mode: failed to get the device state. 0x{:X} ({})\n",
			fwInfo->deviceIndex, static_cast<uint32_t>(result), l0_error_to_string(result));
		return result;
	}

	DBG("Device {} extended state flags: 0x{:X}\n", fwInfo->deviceIndex, extState.flags);
	if ((extState.flags & ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE) == 0) {
		ERR("Device {} is not in flash override mode (device state flags 0x{:X}). An FDO image can only be flashed "
			"to a device in flash override mode.\n",
			fwInfo->deviceIndex, extState.flags);
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieve the Thermal Design Power (TDP) for the GPU identified by bdfStr.
 *
 * TDP is read from the FRU OTHER_INFORMATION field via the AMC FRU table (per DSP0257).
 *
 * @param[in]  bdfStr     PCI BDF string of the GPU whose TDP is requested.
 * @param[out] tdp        Buffer to receive the null-terminated TDP string, or nullptr to query length.
 * @param[in,out] bufferSize Pointer to buffer size; updated with required length on output.
 * @return ZE_RESULT_SUCCESS on success, ZE_RESULT_ERROR_UNINITIALIZED when no AMC is available,
 *         ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS when the caller cannot access the AMC,
 *         ZE_RESULT_ERROR_NOT_AVAILABLE when TDP is not found in FRU data.
 */
ze_result_t firmware::getAmcTdp(const char *bdfStr, char *tdp, size_t *bufferSize)
{
	TRACING();

	if (!fwupdArray || !fwupdArray[FWUPD_PREFERENCE_AMC]) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	if (!bdfStr || !bufferSize) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
	if (a == nullptr) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}
	if (a->init() == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		return ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
	}

	if (a->amcGetTdp(std::string(bdfStr), tdp, bufferSize) != AMC_SUCCESS) {
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieve the Thermal Design Power (TDP) in watts for the GPU identified by bdfStr.
 *
 * The FRU OTHER_INFORMATION field holds the TDP as a hexadecimal string; this parses it.
 *
 * A TDP cached earlier in this boot for the same device instance is used without asking the AMC:
 * the TDP of a card does not change, and an AMC in use by another process can take many seconds
 * to answer, or not answer at all. A non-zero TDP read live from the AMC is cached for the rest of
 * the boot. Nothing is cached on failure, so a busy AMC is asked again next time.
 *
 * @param[in]  bdfStr PCI BDF string of the GPU whose TDP is requested.
 * @param[out] watts  TDP in watts.
 * @return ZE_RESULT_SUCCESS on success, ZE_RESULT_ERROR_UNINITIALIZED when no AMC is available,
 *         ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS when the caller cannot access the AMC and
 *         nothing is cached, ZE_RESULT_ERROR_NOT_AVAILABLE when TDP is missing from FRU data or
 *         is not valid hexadecimal.
 */
ze_result_t firmware::getAmcTdpWatts(const char *bdfStr, uint32_t *watts)
{
	TRACING();

	if (!bdfStr || !watts) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (!fwupdArray || !fwupdArray[FWUPD_PREFERENCE_AMC]) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	if (const auto cached = cachedTdpWatts(bdfStr)) {
		DBG("TDP of {} is from the cache: it was read from the AMC earlier in this boot\n", bdfStr);
		*watts = *cached;
		return ZE_RESULT_SUCCESS;
	}

	// Taken before the read, so a card replaced during it does not get this TDP cached
	const auto cacheKey = currentBoardCacheKey(bdfStr);
	char tdpBuf[MAX_PATH] = {};
	size_t bufferSize = sizeof(tdpBuf);
	ze_result_t result = getAmcTdp(bdfStr, tdpBuf, &bufferSize);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}
	if (tdpBuf[0] == '\0') {
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	uint32_t value = 0;
	const auto [ptr, ec] = std::from_chars(tdpBuf, tdpBuf + strlen(tdpBuf), value, 16);
	if (ec != std::errc{} || *ptr != '\0') {
		DBG("Invalid hexadecimal TDP '{}' from AMC FRU\n", tdpBuf);
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}

	*watts = value;
	DBG("TDP of {} read live from the AMC\n", bdfStr);
	if (cacheKey && value > 0) {
		storeCachedBoardValue(BoardValue::TdpWatts, bdfStr, std::to_string(value), *cacheKey);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Read the security revision number (SVN) state of the AMC of the GPU identified by bdfStr
 *
 * Read from the AMC on every call, never cached: an update or an SVN commit by another process changes it.
 *
 * @param[in]  bdfStr PCI BDF string of the GPU
 * @param[out] state  Unsupported, Latest or Pending
 * @return ZE_RESULT_SUCCESS on success, ZE_RESULT_ERROR_UNINITIALIZED when no AMC is available,
 *         ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS when the caller cannot access the AMC,
 *         ZE_RESULT_ERROR_NOT_AVAILABLE when the AMC firmware parameters cannot be read
 */
ze_result_t firmware::getAmcSvnState(const char *bdfStr, amcSvnState *state)
{
	TRACING();

	if (!bdfStr || !state) {
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (!fwupdArray || !fwupdArray[FWUPD_PREFERENCE_AMC]) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
	if (a->init() == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		return ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
	}
	if (a->amcGetSvnState(std::string(bdfStr), *state) != AMC_SUCCESS) {
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Refuses a firmware update when the GSC firmware of the device has in-band firmware update disabled
 *
 * Every update xpu-smi runs is in-band: from the host, through Level Zero Sysman, IGSC or the AMC
 * over PLDM. The GSC firmware of the GPU says whether it allows one, see
 * gscupd::readInbandFwUpdateState(). The platform owner sets this, so --force does not override it,
 * and it applies to every firmware type, including the AMC and the components of a composite package.
 * The caller asks once per device before it flashes anything, rather than once per update pass or
 * component; a device in flash override mode has no GSC MEI node to ask and is not checked.
 *
 * When the GSC cannot say, for instance because its firmware predates the query or the device has no
 * GSC MEI node, the update goes ahead, as it did before the query existed.
 *
 * @param [in] deviceIndex Index of the device, for the error message
 * @param [in] p           PCI properties of the device
 * @retval ZE_RESULT_SUCCESS             In-band firmware update is enabled, or the GSC cannot say
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE In-band firmware update is disabled on the device
 */
ze_result_t firmware::checkInbandUpdateEnabled(uint32_t deviceIndex, pci *p)
{
	TRACING();
	if (p == nullptr) {
		DBG("No PCI device to read the in-band firmware update state from, updating anyway\n");
		return ZE_RESULT_SUCCESS;
	}

	switch (gscupd::readInbandFwUpdateState(p->getMeiDevicePath())) {
	case InbandFwUpdateState::BLOCKED:
		ERR("Cannot update the firmware of device {} ({}): in-band firmware update is disabled on it.\n", deviceIndex,
			p->getBDFStr());
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	case InbandFwUpdateState::UNKNOWN:
		DBG("In-band firmware update state of {} is unknown, updating anyway\n", p->getBDFStr());
		break;
	case InbandFwUpdateState::ENABLED:
		break;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Updates firmware with the provided firmware information
 *
 * This function performs a firmware update operation using the information
 * provided in the firmware info structure. It handles the complete update
 * process including pre-update, update, and post-update operations.
 *
 * @param fwInfo Pointer to firmware information structure containing update details
 * @return ze_result_t ZE_RESULT_SUCCESS if update successful, error code otherwise
 */
ze_result_t firmware::updateFW(firmwareInfo *fwInfo)
{
	TRACING();

	// Firmware handles come from enumeration. A failure is logged where it happens and leaves the
	// handle null, as when enumeration ran in init(); the update then fails in its own sequence.
	std::ignore = ensureEnumerated();

	// A composite package is not a single image: it is unwrapped and its components are flashed
	// through the firmware types below.
	if (!STRCASECMP(fwInfo->firmwareType.c_str(), TOSTR(COMPOSITE))) {
		fwInfo->fwType = COMPOSITE;
		return updateComposite(fwInfo);
	}

	for (uint32_t i = 0; i < MAX_FW_TYPE; i++) {
		// Find the matching firmware type
		if (!STRCASECMP(fwInfo->firmwareType.c_str(), updateFWCmds[i].fwName.c_str())) {
			fwInfo->fwType = updateFWCmds[i].fw;
			fwInfo->firmwareHandle = updateFWCmds[i].firmwareHandle;
			return runUpdateSequence(updateFWCmds[i], fwInfo);
		}
	}

	ERR("Invalid firmware type: {}\n", fwInfo->firmwareType.c_str());
	return ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Decides whether a component of a composite package is flashed by this call
 *
 * A component is selected only when it maps to a firmware type, the user opted in to it if it
 * needs opting in, the update pass matches the component's transport, and the device actually
 * exposes the endpoint. Anything else is skipped without affecting the result of the update, as
 * a composite package is built for a family of boards rather than for one device.
 *
 * @param identifier ComponentIdentifier read from the package
 * @param fwInfo Pointer to firmware information structure containing update details
 * @param logSkips true to explain every skip at debug level, false to decide quietly
 * @return const compositeComponentMap* The mapping row to flash, or nullptr to skip the component
 */
const compositeComponentMap *firmware::selectComponent(uint16_t identifier, const firmwareInfo *fwInfo, bool logSkips)
{
	const compositeComponentMap *map = nullptr;

	for (const auto &entry : compositeComponents) {
		if (entry.id == identifier) {
			map = &entry;
			break;
		}
	}

	if (map == nullptr) {
		if (logSkips) {
			DBG("Skipping component 0x{:04X}: unknown component identifier.\n", identifier);
		}
		return nullptr;
	}

	if (map->fw == MAX_FW_TYPE) {
		if (logSkips) {
			DBG("Skipping component {} (0x{:04X}): {}.\n", map->name, identifier, map->skipReason);
		}
		return nullptr;
	}

	// --fdo flashes the opt-in component and nothing else; without it the opt-in component is the
	// only one left out.
	if (map->optIn != fwInfo->fdoOnly) {
		if (logSkips) {
			if (map->optIn) {
				DBG("Skipping component {} (0x{:04X}): {}.\n", map->name, identifier, map->skipReason);
			} else {
				DBG("Skipping component {} (0x{:04X}): --fdo flashes the recovery image only.\n", map->name,
					identifier);
			}
		}
		return nullptr;
	}

	// The AMC is shared by every GPU on the card, so the components it flashes are handled by their
	// own pass rather than once per attached device.
	bool amcPass = (fwInfo->scope == COMPOSITE_SCOPE_AMC);
	if ((map->fw == AMC) != amcPass) {
		if (logSkips) {
			DBG("Skipping component {} (0x{:04X}): not part of this update pass.\n", map->name, identifier);
		}
		return nullptr;
	}

	if (map->fw != AMC && updateFWCmds[map->fw].firmwareHandle == nullptr) {
		if (logSkips) {
			DBG("Skipping component {} (0x{:04X}): device {} has no {} firmware to flash it to.\n", map->name,
				identifier, fwInfo->deviceIndex, updateFWCmds[map->fw].fwName.c_str());
		}
		return nullptr;
	}

	return map;
}

/**
 * @brief Updates every applicable component of a PLDM DSP0267 Type 5 firmware package
 *
 * The package is validated, its Component Image Information Area is read, and each component the
 * device can take is flashed in package table order. Components reachable through sysman are
 * extracted here and handed to zesFirmwareFlash as an in-memory image; components flashed through
 * the AMC (AMC and VR_CONFIG) are left in the package and pulled out by the AMC itself over PLDM,
 * so only their identifier is passed on.
 *
 * Components that do not apply are skipped without failing the update, but a component that has an
 * endpoint and fails to flash aborts the remaining components on this device. A component the device
 * already has is skipped by its update handler, which sets firmwareInfo::upToDate; it counts as passed
 * and is returned in fwInfo->componentsUpToDate rather than in fwInfo->componentsApplied.
 *
 * fwInfo->componentResults names every component this call took up, in package order, with how it ended;
 * those after a failed one are NotAttempted.
 *
 * The number of components flashed is returned in fwInfo->componentsApplied, which is 0 when none
 * applied; that case still returns success, as it is only an error if no update pass flashed anything.
 * It is also set when a component fails, to the components flashed before it, as those are written to
 * the device although the update as a whole failed.
 *
 * @param fwInfo Pointer to firmware information structure containing update details
 * @return ze_result_t ZE_RESULT_SUCCESS if every applicable component was flashed, error code otherwise
 */
ze_result_t firmware::updateComposite(firmwareInfo *fwInfo)
{
	TRACING();

	fwInfo->componentsApplied = 0;
	fwInfo->componentsUpToDate = 0;
	fwInfo->componentResults.clear();

	if (fwupdArray == nullptr || fwupdArray[FWUPD_PREFERENCE_SYSMAN] == nullptr) {
		ERR("Firmware update interfaces are not initialized.\n");
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}

	std::vector<char> package = fwupdArray[FWUPD_PREFERENCE_SYSMAN]->readImageContent(fwInfo->filePath.c_str());
	if (package.empty()) {
		ERR("Firmware package '{}' is empty or unreadable.\n", fwInfo->filePath.c_str());
		return ZE_RESULT_ERROR_INVALID_SIZE;
	}

	const uint8_t *data = reinterpret_cast<const uint8_t *>(package.data());
	const size_t len = package.size();
	const char *formatName = nullptr;

	if (!pldm_fw::isPldmType5(data, len, &formatName)) {
		ERR("Firmware package '{}' is not a PLDM firmware update package.\n", fwInfo->filePath.c_str());
		return ZE_RESULT_ERROR_INVALID_NATIVE_BINARY;
	}
	DBG("Composite package '{}' is {}.\n", fwInfo->filePath.c_str(), formatName);

	// The package checksums cover the header and the payload, so a corrupt file is caught before
	// anything is written to the hardware.
	pldm_fw::ChecksumStatus checksums;
	if (pldm_fw::verifyChecksums(data, len, &checksums) != pldm_fw::Result::Success) {
		ERR("Firmware package '{}' is corrupt: header checksum 0x{:08X} computed 0x{:08X}, payload checksum 0x{:08X} "
			"computed 0x{:08X}.\n",
			fwInfo->filePath.c_str(), checksums.storedHeader, checksums.computedHeader, checksums.storedPayload,
			checksums.computedPayload);
		return ZE_RESULT_ERROR_INVALID_NATIVE_BINARY;
	}

	std::vector<pldm_fw::ComponentInfo> components;
	pldm_fw::Result rc = pldm_fw::getComponentList(data, len, components);
	if (rc != pldm_fw::Result::Success) {
		ERR("Failed to read the component list of '{}': {}\n", fwInfo->filePath.c_str(), pldm_fw::resultToString(rc));
		return ZE_RESULT_ERROR_INVALID_NATIVE_BINARY;
	}

	// Pick what applies before flashing anything, so each component can be labelled "n of total" and the
	// result of each one, including those a failure leaves out, is known by name.
	std::vector<std::pair<const pldm_fw::ComponentInfo *, const compositeComponentMap *>> selected;
	for (const auto &component : components) {
		const compositeComponentMap *map = selectComponent(component.identifier, fwInfo, true);
		if (map != nullptr) {
			selected.emplace_back(&component, map);
		}
	}
	const size_t total = selected.size();

	for (const auto &[component, map] : selected) {
		fwInfo->componentResults.push_back({map->name, componentStatus::NotAttempted});
	}

	uint32_t flashed = 0;  // components flashed successfully
	uint32_t upToDate = 0; // components the device already has, skipped and counted as passed
	for (size_t i = 0; i < total; i++) {
		const pldm_fw::ComponentInfo &component = *selected[i].first;
		const compositeComponentMap *map = selected[i].second;
		componentStatus &status = fwInfo->componentResults[i].status;

		updateFWCmdStruct &cmd = updateFWCmds[map->fw];
		firmwareInfo componentInfo = *fwInfo;
		componentInfo.componentResults.clear();

		const size_t current = i + 1; // numbered for the progress label
		componentInfo.fwType = map->fw;
		componentInfo.firmwareType = cmd.fwName;
		componentInfo.firmwareHandle = cmd.firmwareHandle;
		componentInfo.imageLabel = std::string(map->name) + " " + std::to_string(current) + "/" + std::to_string(total);
		componentInfo.upToDate = false;

		if (map->fw == AMC) {
			// The AMC takes the package file itself and is told which component to pick out of it, so
			// each AMC-routed component is flashed in its own PLDM update session.
			componentInfo.pldmComponentId = component.identifier;
		} else {
			componentInfo.buffer.resize(component.requiredSize);
			size_t written = 0;
			rc = pldm_fw::extractComponent(data, len, component.identifier,
										   reinterpret_cast<uint8_t *>(componentInfo.buffer.data()),
										   componentInfo.buffer.size(), &written, component.occurrence);
			if (rc != pldm_fw::Result::Success) {
				ERR("Failed to extract component {} (0x{:04X}) from '{}': {}\n", map->name, component.identifier,
					fwInfo->filePath.c_str(), pldm_fw::resultToString(rc));
				status = componentStatus::Failed;
				fwInfo->componentsApplied = flashed;
				fwInfo->componentsUpToDate = upToDate;
				return ZE_RESULT_ERROR_INVALID_NATIVE_BINARY;
			}
			componentInfo.buffer.resize(written);
			componentInfo.imagePreloaded = true;
		}

		DBG("Flashing component {} (0x{:04X}, {} bytes, version '{}') as {} on device {}.\n", map->name,
			component.identifier, component.requiredSize, component.version, cmd.fwName.c_str(), fwInfo->deviceIndex);

		ze_result_t result = runUpdateSequence(cmd, &componentInfo);
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to update {} on device {}, the remaining components of '{}' were not applied.\n",
				componentInfo.imageLabel.c_str(), fwInfo->deviceIndex, fwInfo->filePath.c_str());
			status = componentStatus::Failed;
			fwInfo->componentsApplied = flashed;
			fwInfo->componentsUpToDate = upToDate;
			return result;
		}
		if (componentInfo.upToDate) {
			status = componentStatus::Skipped;
			upToDate++;
		} else {
			status = componentStatus::Updated;
			flashed++;
		}
	}

	fwInfo->componentsApplied = flashed;
	fwInfo->componentsUpToDate = upToDate;

	// Not an error here: the other update pass may still have a component to flash, so the caller
	// decides once both passes have run.
	if (flashed == 0 && upToDate == 0) {
		DBG("Package '{}' carries no component that applies to device {} in this update pass.\n",
			fwInfo->filePath.c_str(), fwInfo->deviceIndex);
	}

	return ZE_RESULT_SUCCESS;
}

/*
 * @brief Checks if the device has an AMC card associated with a specific GPU BDF
 *
 * This function determines if there is an AMC card linked to the GPU identified
 * by the provided Bus-Device-Function (BDF) string.
 *
 * @param gpuBdfStr The BDF string of the GPU to check (e.g., "0000:00:02.0")
 * @return Index of the AMC card in amcDeviceList if found, -1 if not found
 */
int firmware::getAmcIndex(std::string gpuBdfStr)
{
	int amc = -1;
	if (fwupdArray && fwupdArray[FWUPD_PREFERENCE_AMC]) {
		amcupd *a = static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC]);
		// Along with the index, let's also find out the serial number and version of the AMC card
		amc = a->amcGetIndex(gpuBdfStr);
	}

	return amc;
}

/**
 * @brief Reads the AMC data of several GPUs ahead of the per-device queries, in parallel
 *
 * The AMC data of a card takes seconds to read the first time in a process, so a command over
 * many GPUs calls this once before its per-device loop rather than paying for the cards one after
 * another. A no-op when this device has no AMC support.
 *
 * @param[in] requests The GPUs and what to read from the AMC of each; those without an AMC are skipped
 */
void firmware::prefetchAmc(std::span<const AmcPrefetchRequest> requests)
{
	if (fwupdArray && fwupdArray[FWUPD_PREFERENCE_AMC]) {
		static_cast<amcupd *>(fwupdArray[FWUPD_PREFERENCE_AMC])->amcPrefetch(requests);
	}
}

/**
 * @brief Says whether getAmcPartNumber() answers for a GPU from this boot's cache, without asking the AMC
 *
 * @param[in] bdf PCI BDF string of the GPU.
 *
 * @retval true  A part number read from the AMC earlier in this boot is cached.
 * @retval false Nothing is cached; the AMC would be asked.
 */
bool firmware::amcPartNumberCached(std::string_view bdf)
{
	return loadCachedBoardValue(BoardValue::PartNumber, bdf).has_value();
}

/**
 * @brief Says whether getAmcTdpWatts() answers for a GPU from this boot's cache, without asking the AMC
 *
 * @param[in] bdf PCI BDF string of the GPU.
 *
 * @retval true  A valid TDP read from the AMC earlier in this boot is cached.
 * @retval false Nothing valid is cached; the AMC would be asked.
 */
bool firmware::amcTdpCached(std::string_view bdf) { return cachedTdpWatts(bdf).has_value(); }

/**
 * @brief Checks if AMC firmware was enumerated by Level Zero
 *
 * This function checks whether the device has AMC firmware by examining
 * the firmware handles that were enumerated by Level Zero. This is a
 * reliable way to detect AMC capability without hardcoding device IDs.
 *
 * @return bool True if AMC firmware is available, false otherwise
 */
bool firmware::hasAmcFirmware()
{
	if (!propertiesList || firmwareCount == 0) {
		return false;
	}

	// Check if any enumerated firmware has "AMC" in its name
	for (uint32_t i = 0; i < firmwareCount; i++) {
		if (strstr(propertiesList[i].name, "AMC")) {
			return true;
		}
	}
	return false;
}

/**
 * @brief Initializes the firmware management subsystem for a device
 *
 * This function initializes firmware management capabilities for the
 * specified device, including enumeration of available firmware modules
 * and preparation for firmware operations.
 *
 * @param device Handle to the Level Zero Sysman device
 * @return ze_result_t ZE_RESULT_SUCCESS on successful initialization, error code otherwise
 */
ze_result_t firmware::init(zes_device_handle_t device)
{
	zesDevice = device;
	enumerated = false;

	// Create a fwupd array that holds all different types of firmware updates. The AMC entry is
	// used during device init (getAmcIndex), so this part stays eager. It does not depend on the
	// device, so initializing again keeps the one already created.
	if (fwupdArray == nullptr) {
		fwupdArray = new fwupd *[FWUPD_PREFERENCE_MAX];
		fwupdArray[FWUPD_PREFERENCE_GSC] = new gscupd();
		fwupdArray[FWUPD_PREFERENCE_SYSMAN] = new sysmanupd();
		fwupdArray[FWUPD_PREFERENCE_AMC] = new amcupd();
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Enumerates the device's firmware and reads its properties the first time it is needed
 *
 * zesDeviceEnumFirmwares and zesFirmwareGetProperties talk to the GSC over MEI, which costs
 * ~1 s per device as root on some platforms. Only firmware version queries and updates need
 * the result, so every method that reads updateFWCmds calls this instead of init() doing it.
 * The outcome of the first attempt is kept, so a device is not re-queried. An enumeration after
 * init() starts from nothing: no name, handle or version from an earlier one is kept.
 *
 * Every firmware is queried even when an earlier one fails or has a name not known here, so one
 * firmware never hides the ones listed after it; a device in survivability mode may not answer for
 * every firmware it lists.
 *
 * @retval ZE_RESULT_SUCCESS  Firmware handles and versions are populated (possibly none).
 * @retval other              The error from the enumeration, or from the first failed property query.
 */
ze_result_t firmware::ensureEnumerated()
{
	if (enumerated) {
		return enumResult;
	}
	enumerated = true;

	firmwareListed = false;
	enumeratedNames.clear();
	for (uint32_t i = 0; i < MAX_FW_TYPE; i++) {
		updateFWCmds[i].firmwareHandle = nullptr;
		updateFWCmds[i].name.clear();
		updateFWCmds[i].version.clear();
	}
	delete[] firmwareList;
	firmwareList = nullptr;
	firmwareCount = 0;

	if (zesDevice == nullptr) {
		enumResult = ZE_RESULT_ERROR_UNINITIALIZED;
		return enumResult;
	}

	enumResult = enumFirmwares(zesDevice);
	if (enumResult != ZE_RESULT_SUCCESS) {
		return enumResult;
	}
	firmwareListed = true;
	for (uint32_t i = 0; i < firmwareCount; i++) {
		ze_result_t result = getProperties(firmwareList[i]);
		if (result != ZE_RESULT_SUCCESS && enumResult == ZE_RESULT_SUCCESS) {
			enumResult = result;
		}
	}
	return enumResult;
}

/**
 * @brief Describes what the firmware enumeration found, to explain why a firmware type is missing
 *
 * @return std::string The names the device reported, or why there are none
 */
std::string firmware::describeEnumerated() const
{
	if (enumeratedNames.empty()) {
		if (!firmwareListed) {
			return std::string("firmware enumeration failed: ") + std::string(l0_error_to_string(enumResult));
		}
		if (firmwareCount == 0) {
			return "it exposes no firmware";
		}
		// Every property query failed: the device lists firmware, but none of it could be read.
		return "it lists " + std::to_string(firmwareCount) +
			   " firmware, but none could be read: " + std::string(l0_error_to_string(enumResult));
	}

	std::string names;
	for (const auto &name : enumeratedNames) {
		if (!names.empty()) {
			names += ", ";
		}
		names += name;
	}
	return "it exposes: " + names;
}

/**
 * @brief Tells whether Level Zero Sysman offers a firmware type on this device
 *
 * The firmware is enumerated first if it has not been yet. A device in survivability mode may offer only
 * part of its firmware, or in flash override mode only the FDO image.
 *
 * @param [in] fwName Firmware type, as passed to updatefw -t, e.g. GFX
 * @param [out] exposed When the type is not offered and this is not null, what the device does offer
 * @return true when the device has a Sysman handle for the type
 */
bool firmware::offersFirmware(const std::string &fwName, std::string *exposed)
{
	TRACING();
	std::ignore = ensureEnumerated();
	for (uint32_t i = 0; i < MAX_FW_TYPE; i++) {
		if (!STRCASECMP(fwName.c_str(), updateFWCmds[i].fwName.c_str())) {
			if (updateFWCmds[i].firmwareHandle != nullptr) {
				return true;
			}
			break;
		}
	}
	if (exposed != nullptr) {
		*exposed = describeEnumerated();
	}
	return false;
}

/**
 * @brief Executes firmware-related runtime operations
 *
 * This function is called during runtime operations for firmware management.
 * Currently serves as a placeholder for future firmware runtime functionality.
 *
 * @param device Handle to the Level Zero Sysman device (currently unused)
 * @return ze_result_t Always returns ZE_RESULT_SUCCESS
 */
ze_result_t firmware::zesRun(UNUSED zes_device_handle_t device) { return ZE_RESULT_SUCCESS; }
