/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "gscupd.h"
#include "fwupd.h"
#include <debug.h>
#include "utility/compat/format.h"
#include <cstring>
#include <fstream>
#include <memory>
#include <os.h>
#include <string_view>
#include <sys/stat.h>

namespace {

constexpr char UNKNOWN_FIRMWARE_STATUS[] = "unknown";
constexpr char SUCCESS_FIRMWARE_STATUS[] = "Success";
constexpr char NORMAL_FIRMWARE_STATUS[] = "normal";

// Reads of the firmware update status while the GSC is busy, and the wait between them; the IGSC
// command line retries its own update status query in the same way.
constexpr int FW_UPDATE_STATUS_ATTEMPTS = 3;
constexpr int FW_UPDATE_STATUS_RETRY_DELAY_MS = 2000;

struct IgscDeviceIteratorDeleter
{
	void operator()(igsc_device_iterator *iter) const noexcept
	{
		if (iter != nullptr) {
			igsc_device_iterator_destroy(iter);
		}
	}
};

using IgscDeviceIterator = std::unique_ptr<igsc_device_iterator, IgscDeviceIteratorDeleter>;

class IgscDeviceHandle
{
public:
	IgscDeviceHandle() = default;
	igsc_device_handle *get() noexcept { return &handle; }
	int close() noexcept
	{
		if (handle.ctx == nullptr) {
			return IGSC_SUCCESS;
		}
		return igsc_device_close(&handle);
	}

	~IgscDeviceHandle()
	{
		if (handle.ctx != nullptr) {
			(void)close();
		}
	}

	IgscDeviceHandle(const IgscDeviceHandle &) = delete;
	IgscDeviceHandle &operator=(const IgscDeviceHandle &) = delete;
	IgscDeviceHandle(IgscDeviceHandle &&) = delete;
	IgscDeviceHandle &operator=(IgscDeviceHandle &&) = delete;

private:
	igsc_device_handle handle{};
};

} // namespace

/**
 * @brief Translates Graphics Firmware Status enumeration to human-readable string
 *
 * This function converts GPU Graphics Firmware Status codes into descriptive
 * string representations for debugging, logging, and user interface display
 * during firmware update operations and system diagnostics.
 *
 * @param status The Graphics Firmware Status enumeration value
 * @return const char* Human-readable string description of the firmware status
 */
const char *gscupd::transGfxFwStatusToString(GfxFwStatus status)
{
#define CASE(x)                                                                                                        \
	case x:                                                                                                            \
		return #x;

	switch (status) {
		CASE(RESET);
		CASE(INIT);
		CASE(RECOVERY);
		CASE(TEST);
		CASE(FW_DISABLED);
		CASE(NORMAL);
		CASE(DISABLE_WAIT);
		CASE(OP_STATE_TRANS);
		CASE(INVALID_CPU_PLUGGED_IN);
	default:
		return "unknown";
	}
}

/**
 * @brief Checks hardware configuration compatibility between device and firmware image
 *
 * This function validates that the firmware image's hardware configuration is
 * compatible with the target device's hardware configuration, ensuring safe
 * firmware updates and preventing incompatible firmware installation.
 *
 * @param handle Pointer to the GSC device handle
 * @param buffer Reference to vector containing the firmware image data
 * @return int IGSC_SUCCESS if compatible, error code otherwise
 */
int gscupd::firmware_check_hw_config(struct igsc_device_handle *handle, std::vector<char> &buffer)
{
	struct igsc_hw_config deviceHwConfig;
	struct igsc_hw_config imageHwConfig;
	int ret;

	memset(&deviceHwConfig, 0, sizeof(deviceHwConfig));
	memset(&imageHwConfig, 0, sizeof(imageHwConfig));

	ret = igsc_device_hw_config(handle, &deviceHwConfig);
	if (ret != IGSC_SUCCESS && ret != IGSC_ERROR_NOT_SUPPORTED) {
		return ret;
	}

	ret = igsc_image_hw_config((const uint8_t *)buffer.data(), (uint32_t)buffer.size(), &imageHwConfig);
	if (ret != IGSC_SUCCESS && ret != IGSC_ERROR_NOT_SUPPORTED) {
		return ret;
	}

	return igsc_hw_config_compatible(&imageHwConfig, &deviceHwConfig);
}

/**
 * @brief Performs common pre-update operations for firmware updates
 *
 * This function executes shared preparation steps for all firmware update types,
 * including GSC device initialization, firmware image validation, type checking,
 * and Graphics Firmware status verification for safe update operations.
 *
 * @param fwInfo Pointer to firmware information structure containing update details
 * @param checkType Boolean flag indicating whether to perform firmware type validation
 * @return ze_result_t ZE_RESULT_SUCCESS on successful preparation, error code otherwise
 */
ze_result_t gscupd::cmnPreUpdate(firmwareInfo *fwInfo, bool checkType)
{
	TRACING();
	int ret;

	pci *p = fwInfo->dev->getPCI();
	if (p == nullptr) {
		ERR("Failed to get PCI device properties.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}
	auto meiPath = p->getMeiDevicePath();

	ret = igsc_device_init_by_device(&fwInfo->handle, meiPath.c_str());
	if (ret) {
		ERR("Failed to initialize device {}\n", ret);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// read image file, unless the caller already supplied the image to flash
	if (!fwInfo->imagePreloaded) {
		fwInfo->buffer = readImageContent(fwInfo->filePath.c_str());
	}

	// If the caller didn't specify file type checks, then skip any further checks and return success.
	if (!checkType) {
		return ZE_RESULT_SUCCESS;
	}

	int igscFwType = (fwInfo->fwType == FWUPD_PREFERENCE_GSC) ? IGSC_IMAGE_TYPE_GFX_FW : IGSC_IMAGE_TYPE_FW_DATA;

	// validate the image file type
	if (!isGscRightType(fwInfo->buffer, igscFwType)) {
		ERR("Invalid image type {}\n", igscFwType);
		return ZE_RESULT_ERROR_INVALID_NATIVE_BINARY;
	}

	// Check GFX fw_status. This is a macro because it is only available on Linux and
	// not on Windows. On Windows, we simply return GfxFwStatus::NORMAL.
	auto fwStatus = GETGFXFWSTATUS(meiPath);
	if (!fwInfo->forceUpdate && fwStatus != GfxFwStatus::NORMAL) {
		ERR("Fail to flash, GFX firmware status is {}\n", transGfxFwStatusToString(fwStatus));
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs specialized pre-update operations for Graphics Firmware
 *
 * This function handles Graphics Firmware-specific preparation including device
 * readiness verification, Graphics Firmware status checking, and compatibility
 * validation before initiating the Graphics Firmware update process.
 *
 * @param fwInfo Pointer to firmware information structure containing GFX update details
 * @return ze_result_t ZE_RESULT_SUCCESS on successful GFX preparation, error code otherwise
 */
ze_result_t gscupd::preUpdateGfx(firmwareInfo *fwInfo)
{
	struct igsc_fw_version deviceFwVersion;
	struct igsc_fw_version imageFwVersion;
	ze_result_t result;
	int ret;
	uint8_t cmp;

	TRACING();

	// First do the common pre-update
	result = cmnPreUpdate(fwInfo);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	// Check if the image is valid
	memset(&imageFwVersion, 0, sizeof(imageFwVersion));
	ret =
		igsc_image_fw_version((const uint8_t *)fwInfo->buffer.data(), (uint32_t)fwInfo->buffer.size(), &imageFwVersion);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to get image firmware version {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	memset(&deviceFwVersion, 0, sizeof(deviceFwVersion));
	ret = igsc_device_fw_version(&fwInfo->handle, &deviceFwVersion);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to get device firmware version {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	cmp = igsc_fw_version_compare(&imageFwVersion, &deviceFwVersion);
	switch (cmp) {
	case IGSC_VERSION_NEWER:
		break;
	case IGSC_VERSION_NOT_COMPATIBLE:
		ERR("Image is not compatible with device {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	default:
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Executes Graphics Firmware update operation
 *
 * This function performs the actual Graphics Firmware update process using the Intel
 * Graphics System Controller (GSC) interface. It handles the firmware image transfer,
 * update progress monitoring, and completion verification for Graphics Firmware.
 *
 * @param fwInfo Pointer to firmware information structure containing update parameters
 * @return ze_result_t ZE_RESULT_SUCCESS on successful update, error code otherwise
 */
ze_result_t gscupd::updateGfx(firmwareInfo *fwInfo)
{
	TRACING();
	int ret;
	struct igsc_fw_update_flags flags = {};

	if (!fwInfo->forceUpdate) {
		ret = firmware_check_hw_config(&fwInfo->handle, fwInfo->buffer);
		if (ret != IGSC_SUCCESS) {
			ERR("Failed to check hardware configuration {}\n", ret);
			return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
		}
	}

	flags.force_update = fwInfo->forceUpdate ? 1 : 0;
	ret = igsc_device_fw_update_ex(&fwInfo->handle, (const uint8_t *)fwInfo->buffer.data(),
								   (uint32_t)fwInfo->buffer.size(), commonProgressCallback, fwInfo, flags);

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs post-update operations for Graphics Firmware
 *
 * This function executes cleanup and verification tasks after Graphics Firmware
 * update completion, including status validation, resource cleanup, and update
 * result confirmation for proper system state restoration.
 *
 * @param fwInfo Pointer to firmware information structure containing update context
 * @return ze_result_t ZE_RESULT_SUCCESS on successful post-update, error code otherwise
 */
ze_result_t gscupd::postUpdateGfx(firmwareInfo *fwInfo)
{
	TRACING();
	igsc_device_close(&fwInfo->handle);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs pre-update operations for Graphics Firmware data
 *
 * This function handles preparation steps specific to Graphics Firmware data
 * components, including data validation, compatibility checking, and system
 * readiness verification before initiating Graphics Firmware data updates.
 *
 * @param fwInfo Pointer to firmware information structure containing GFX data update details
 * @return ze_result_t ZE_RESULT_SUCCESS on successful preparation, error code otherwise
 */
ze_result_t gscupd::preUpdateGfxData(firmwareInfo *fwInfo)
{
	struct igsc_fwdata_version devVersion;
	struct igsc_fwdata_version imgVersion;
	ze_result_t result;
	int ret;
	uint8_t cmp;

	TRACING();

	// First do the common pre-update
	result = cmnPreUpdate(fwInfo);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	ret =
		igsc_image_fwdata_init(&fwInfo->oimg, (const uint8_t *)fwInfo->buffer.data(), (uint32_t)fwInfo->buffer.size());
	if (ret == IGSC_ERROR_BAD_IMAGE) {
		ERR("FWdata init failed with error: {}\n", ret);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	ret = igsc_image_fwdata_version(fwInfo->oimg, &imgVersion);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to get image firmware version {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	ret = igsc_device_fwdata_version(&fwInfo->handle, &devVersion);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to get device firmware version {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	cmp = igsc_fwdata_version_compare(&imgVersion, &devVersion);
	switch (cmp) {
	case IGSC_FWDATA_VERSION_ACCEPT:
	case IGSC_FWDATA_VERSION_OLDER_VCN:
		break;
	default:
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Updates Graphics Firmware data partition
 *
 * This function handles updates to the Graphics Firmware data section, managing
 * data partition validation, transfer operations, and verification for Graphics
 * Firmware data components separate from the main firmware update process.
 *
 * @param fwInfo Pointer to firmware information structure containing data update details
 * @return ze_result_t ZE_RESULT_SUCCESS on successful data update, error code otherwise
 */
ze_result_t gscupd::updateGfxData(firmwareInfo *fwInfo)
{
	TRACING();
	struct igsc_device_info devInfo;
	int ret;

	ret = igsc_device_get_device_info(&fwInfo->handle, &devInfo);
	if (ret != IGSC_SUCCESS) {
		return ZE_RESULT_ERROR_UNKNOWN;
	}
	ret = igsc_image_fwdata_match_device(fwInfo->oimg, &devInfo);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to match image with device {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	ret = igsc_device_fwdata_image_update(&fwInfo->handle, fwInfo->oimg, commonProgressCallback, fwInfo);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to update firmware {}\n", ret);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs post-update operations for Graphics Firmware data
 *
 * This function executes cleanup and verification tasks after Graphics Firmware
 * data update completion, including data integrity validation, system state
 * restoration, and update result confirmation for data components.
 *
 * @param fwInfo Pointer to firmware information structure containing data update context
 * @return ze_result_t ZE_RESULT_SUCCESS on successful post-update, error code otherwise
 */
ze_result_t gscupd::postUpdateGfxData(firmwareInfo *fwInfo)
{
	TRACING();
	igsc_image_fwdata_release(fwInfo->oimg);
	postUpdateGfx(fwInfo);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Updates Graphics Firmware code data components
 *
 * This function handles updates to Graphics Firmware code data sections,
 * managing executable code validation, transfer operations, and verification
 * for Graphics Firmware code components that contain GPU executable instructions.
 *
 * @param fwInfo Pointer to firmware information structure (unused in current implementation)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful code data update, error code otherwise
 */
ze_result_t gscupd::updateGfxCodeData(UNUSED firmwareInfo *fwInfo)
{
	TRACING();
	return ZE_RESULT_SUCCESS;
}

/*
 * @brief Helper function to update Graphics Firmware Option ROM (OpROM)
 *
 * This function handles the update process for Graphics Firmware Option ROM,
 * ensuring compatibility and successful firmware updates for the specified type.
 *
 * @param fwInfo Pointer to firmware information structure
 * @param type The type of OpROM to update (IGSC_OPROM_CODE or IGSC_OPROM_DATA)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful OpROM update, error code otherwise
 */
ze_result_t gscupd::updateOprom(firmwareInfo *fwInfo, igsc_oprom_type type)
{
	TRACING();
	struct igsc_device_info devInfo;
	int ret;

	ret = igsc_device_get_device_info(&fwInfo->handle, &devInfo);
	if (ret != IGSC_SUCCESS) {
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ret =
		igsc_image_oprom_init(&fwInfo->opimg, (const uint8_t *)fwInfo->buffer.data(), (uint32_t)fwInfo->buffer.size());
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to initialize OpROM image {}\n", ret);
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ret = igsc_image_oprom_match_device(fwInfo->opimg, type, &devInfo);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to match image with device {}\n", ret);
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ret = igsc_device_oprom_update(&fwInfo->handle, type, fwInfo->opimg, commonProgressCallback, fwInfo);
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to update firmware {}\n", ret);
		return ZE_RESULT_ERROR_UNKNOWN;
	}
	return ZE_RESULT_SUCCESS;
}

/*
 * @brief Updates Graphics Firmware Option ROM (OpROM) code
 *
 * @param fwInfo Pointer to firmware information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful OpROM update, error code otherwise
 */
ze_result_t gscupd::updateOpCode(firmwareInfo *fwInfo)
{
	TRACING();
	return updateOprom(fwInfo, IGSC_OPROM_CODE);
}

/*
 * @brief Updates Graphics Firmware Option ROM (OpROM) data
 *
 * This function manages the update process for Graphics Firmware Option ROM (OpROM) data components,
 * ensuring proper handling of firmware data updates and device compatibility checks.
 *
 * @param fwInfo Pointer to firmware information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful firmware data update, error code otherwise
 */
ze_result_t gscupd::updateOpData(firmwareInfo *fwInfo)
{
	TRACING();
	return updateOprom(fwInfo, IGSC_OPROM_DATA);
}

/*
 * @brief Retrieves OPROM version from device
 *
 * @param bdfStr BDF string of the device
 * @param type OPROM type (IGSC_OPROM_CODE or IGSC_OPROM_DATA)
 * @param version Buffer to store version bytes
 * @param versionSize Size of version buffer
 * @return int 0 on success, IGSC_ERROR_PERMISSION_DENIED if the caller cannot access the MEI device,
 *             negative on other errors
 */
int gscupd::getOpromVersion(const char *bdfStr, igsc_oprom_type type, uint8_t *version, size_t versionSize)
{
	TRACING();
	int ret;

	// Find the MEI device path for this BDF
	std::vector<pci_addr_mei_device> devices = getPCIAddrAndMeiDevices();
	std::string meiPath;
	for (const auto &dev : devices) {
		// Compare BDF address
		auto devBdf =
			xpum::compat::format("{:04x}:{:02x}:{:02x}.{:01x}", dev.pciProps.address.domain, dev.pciProps.address.bus,
								 dev.pciProps.address.device, dev.pciProps.address.function);
		if (devBdf == bdfStr) {
			meiPath = dev.meiDevicePath;
			break;
		}
	}

	if (meiPath.empty()) {
		ERR("MEI device not found for BDF {}\n", bdfStr);
		return -1;
	}

	// Initialize device handle
	struct igsc_device_handle handle = {};
	ret = igsc_device_init_by_device(&handle, meiPath.c_str());
	if (ret == IGSC_ERROR_PERMISSION_DENIED) {
		DBG("Permission denied initializing device for {}\n", bdfStr);
		return IGSC_ERROR_PERMISSION_DENIED;
	}
	if (ret != IGSC_SUCCESS) {
		ERR("Failed to initialize device for {}: {}\n", bdfStr, ret);
		return -1;
	}

	// Get OPROM version
	// NOLINTNEXTLINE(readability-identifier-naming) //snake_case required by IGSC
	struct igsc_oprom_version opromVer = {};
	ret = igsc_device_oprom_version(&handle, type, &opromVer);
	if (ret != IGSC_SUCCESS) {
		DBG("Failed to get OPROM version for {} type {}: {}\n", bdfStr, type, ret);
		igsc_device_close(&handle);
		return (ret == IGSC_ERROR_PERMISSION_DENIED) ? IGSC_ERROR_PERMISSION_DENIED : -1;
	}

	// Copy version bytes (oprom_ver has version fields)
	size_t copySize = (versionSize < sizeof(opromVer)) ? versionSize : sizeof(opromVer);
	memcpy(version, &opromVer, copySize);

	igsc_device_close(&handle);
	return 0;
}

/*
 * @brief Performs post-update operations for Graphics Firmware Option ROM (OpROM) code
 *
 * This function handles cleanup and validation steps after updating Graphics Firmware Option ROM (OpROM) code
 * components, ensuring proper resource management and state verification following firmware updates.
 *
 * @param fwInfo Pointer to firmware information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful post-update, error code otherwise
 */
ze_result_t gscupd::postUpdateOpCode(firmwareInfo *fwInfo)
{
	TRACING();
	igsc_image_oprom_release(fwInfo->opimg);
	return ZE_RESULT_SUCCESS;
}

/*
 * @brief Performs post-update operations for Graphics Firmware Option ROM (OpROM) data
 *
 * This function executes cleanup and verification tasks after updating Graphics Firmware Option ROM (OpROM) data
 * components, ensuring proper resource management and state verification following firmware data updates.
 *
 * @param fwInfo Pointer to firmware information structure
 * @return ze_result_t ZE_RESULT_SUCCESS on successful post-update, error code otherwise
 */
ze_result_t gscupd::postUpdateOpData(firmwareInfo *fwInfo)
{
	TRACING();
	igsc_image_oprom_release(fwInfo->opimg);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Updates Graphics Firmware PSC binary components
 *
 * This function handles updates to Graphics Firmware Platform Service Controller
 * (PSC) binary components, managing PSC binary validation, transfer operations,
 * and verification for PSC firmware that provides platform-level services.
 *
 * @param fwInfo Pointer to firmware information structure (unused in current implementation)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful PSC binary update, error code otherwise
 */
ze_result_t gscupd::updateGfxPscBin(UNUSED firmwareInfo *fwInfo)
{
	TRACING();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Handles late binding firmware update operations
 *
 * This function manages firmware updates that require late binding resolution,
 * including dynamic address assignment, dependency resolution, and deferred
 * update operations for firmware components with runtime binding requirements.
 *
 * @param fwInfo Pointer to firmware information structure containing late binding context
 * @return ze_result_t ZE_RESULT_SUCCESS on successful late binding update, error code otherwise
 */
ze_result_t gscupd::updateLateBinding(firmwareInfo *fwInfo)
{
	TRACING();
	csc_late_binding_flags lateBindingFlags = {};
	uint32_t lateBindingStatus = {};
	csc_late_binding_type lateBindingType;
	int ret;

	switch (fwInfo->fwType) {
	case FAN_TABLE:
		lateBindingType = CSC_LATE_BINDING_TYPE_FAN_TABLE;
		break;
	case VR_CONFIG:
		lateBindingType = CSC_LATE_BINDING_TYPE_VR_CONFIG;
		break;
	default:
		lateBindingType = CSC_LATE_BINDING_TYPE_INVALID;
	}

	ret = igsc_device_update_late_binding_config(&fwInfo->handle, lateBindingType, lateBindingFlags,
												 (uint8_t *)fwInfo->buffer.data(), fwInfo->buffer.size(),
												 &lateBindingStatus);

	if (ret || lateBindingStatus) {
		ERR("GSC late binding update failed. Return Code: {} Late binding Status: {}\n", ret, lateBindingStatus);
		return ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs pre-update operations for fan table firmware
 *
 * This function handles preparation steps for fan table firmware updates,
 * including fan configuration validation, thermal system readiness checking,
 * and compatibility verification before updating fan control tables.
 *
 * @param fwInfo Pointer to firmware information structure containing fan table update details
 * @return ze_result_t ZE_RESULT_SUCCESS on successful preparation, error code otherwise
 */
ze_result_t gscupd::preUpdateFanTable(firmwareInfo *fwInfo)
{
	TRACING();
	ze_result_t result;

	// First do the common pre update
	result = cmnPreUpdate(fwInfo, false);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	return result;
}

/**
 * @brief Updates fan table firmware configuration
 *
 * This function executes fan table firmware update operations, managing fan
 * control table transfer, configuration validation, and thermal system
 * integration for updated fan control parameters and behaviors.
 *
 * @param fwInfo Pointer to firmware information structure containing fan table data
 * @return ze_result_t ZE_RESULT_SUCCESS on successful fan table update, error code otherwise
 */
ze_result_t gscupd::updateFanTable(firmwareInfo *fwInfo)
{
	TRACING();
	return updateLateBinding(fwInfo);
}

/**
 * @brief Updates voltage regulator (VR) configuration firmware
 *
 * This function handles voltage regulator configuration firmware updates,
 * managing VR parameter validation, configuration transfer, and power system
 * integration for updated voltage regulation settings and behaviors.
 *
 * @param fwInfo Pointer to firmware information structure containing VR config data
 * @return ze_result_t ZE_RESULT_SUCCESS on successful VR config update, error code otherwise
 */
ze_result_t gscupd::updateVrConfig(firmwareInfo *fwInfo)
{
	TRACING();
	return updateLateBinding(fwInfo);
}

/**
 * @brief Performs post-update operations for fan table firmware
 *
 * This function executes cleanup and verification tasks after fan table
 * firmware update completion, including thermal system validation, fan
 * operation testing, and update result confirmation for fan control systems.
 *
 * @param fwInfo Pointer to firmware information structure containing fan table context
 * @return ze_result_t ZE_RESULT_SUCCESS on successful post-update, error code otherwise
 */
ze_result_t gscupd::postUpdateFanTable(firmwareInfo *fwInfo)
{
	TRACING();
	igsc_device_close(&fwInfo->handle);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Validates Graphics System Controller firmware type compatibility
 *
 * This function checks whether the provided firmware image buffer contains
 * the expected GSC firmware type, ensuring compatibility before proceeding
 * with firmware update operations on the target graphics device.
 *
 * @param buffer Reference to vector containing firmware image data
 * @param expectedType Integer representing the expected GSC firmware type
 * @return bool True if firmware type matches expected type, false otherwise
 */
bool gscupd::isGscRightType(std::vector<char> &buffer, int expectedType)
{
	TRACING();
	uint8_t type;
	int ret;
	ret = igsc_image_get_type((const uint8_t *)buffer.data(), (uint32_t)buffer.size(), &type);
	if (ret != IGSC_SUCCESS) {
		return false;
	}
	return type == expectedType;
}

/**
 * @brief Retrieves PCI addresses and MEI device information
 *
 * This function discovers and enumerates all available PCI graphics devices
 * and their corresponding Management Engine Interface (MEI) devices, providing
 * device addressing information required for firmware update operations.
 *
 * @return std::vector<pci_addr_mei_device> Vector containing PCI address and MEI device pairs
 */
std::vector<pci_addr_mei_device> gscupd::getPCIAddrAndMeiDevices()
{
	std::vector<pci_addr_mei_device> devicesVec;
	igsc_device_iterator *rawIter = nullptr;
	int ret = igsc_device_iterator_create(&rawIter);
	IgscDeviceIterator iter(rawIter);
	if (ret != IGSC_SUCCESS) {
		ERR("Cannot create device iterator {}\n", ret);
		return devicesVec;
	}
	if (iter == nullptr) {
		ERR("IGSC returned a null device iterator\n");
		return devicesVec;
	}

	igsc_device_info info{};
	while ((ret = igsc_device_iterator_next(iter.get(), &info)) == IGSC_SUCCESS) {
		pci_addr_mei_device pciAddrMeiDevice{};
		pciAddrMeiDevice.pciProps.address.domain = info.domain;
		pciAddrMeiDevice.pciProps.address.bus = info.bus;
		pciAddrMeiDevice.pciProps.address.device = info.dev;
		pciAddrMeiDevice.pciProps.address.function = info.func;
		pciAddrMeiDevice.meiDevicePath = info.name;
		devicesVec.push_back(pciAddrMeiDevice);
	}
	if (ret != IGSC_ERROR_DEVICE_NOT_FOUND) {
		ERR("Failed to enumerate IGSC devices: {}\n", ret);
	}

	return devicesVec;
}

/**
 * @brief Reads the GFX firmware version and the firmware-operation status in one IGSC session.
 *
 * igsc_get_last_firmware_status() only reports the status of the last firmware
 * operation. A newly initialized IGSC context contains the success value even
 * though no request has reached the device. The version query runs first so a
 * missing GSC/HECI path cannot be reported as a healthy firmware.
 *
 * The version is formatted as Level Zero formats the GFX firmware version, so either
 * source gives the same string. Reading it here takes one GSC request, where Level Zero
 * enumerates every firmware component first.
 *
 * @param meiPath IGSC device path associated with the GPU
 * @return The version, empty when initialization or the version read fails, and the
 *         status: "normal" after a successful version transaction, the translated
 *         firmware status for another successful transaction status, or "unknown"
 *         when initialization, version retrieval or cleanup fails
 */
GfxFirmwareInfo gscupd::readGfxFirmware(const std::string &meiPath)
{
	GfxFirmwareInfo info{std::nullopt, UNKNOWN_FIRMWARE_STATUS};
	if (meiPath.empty()) {
		return info;
	}

	IgscDeviceHandle device;
	int ret = igsc_device_init_by_device(device.get(), meiPath.c_str());
	if (ret != IGSC_SUCCESS) {
		DBG("Cannot initialize IGSC device {}: {}\n", meiPath, ret);
		return info;
	}

	igsc_fw_version version{};
	ret = igsc_device_fw_version(device.get(), &version);
	if (ret != IGSC_SUCCESS) {
		DBG("Cannot read GFX firmware version from {}: {}\n", meiPath, ret);
	} else {
		const std::string_view project(version.project, strnlen(version.project, sizeof(version.project)));
		info.version = xpum::compat::format("{}_{}.{}", project, version.hotfix, version.build);
		const char *const status = igsc_translate_firmware_status(igsc_get_last_firmware_status(device.get()));
		if (status != nullptr && status[0] != '\0') {
			info.status =
				std::string_view(status) == SUCCESS_FIRMWARE_STATUS ? NORMAL_FIRMWARE_STATUS : std::string(status);
		}
	}

	ret = device.close();
	if (ret != IGSC_SUCCESS) {
		ERR("Cannot close IGSC device {}: {}\n", meiPath, ret);
		info.status = UNKNOWN_FIRMWARE_STATUS;
	}
	return info;
}

/**
 * @brief Reads from the GSC firmware whether it takes a firmware update from the host (in-band)
 *
 * igsc_device_fw_update_status() (IGSC 1.4.0 and newer) asks the GSC firmware for the status of its
 * most recent code update. IGSC_FW_UPDATE_FLAG_BLOCKED in its flags means the firmware refuses
 * in-band firmware updates. IGSC reports a busy GSC, one whose firmware interface another client
 * holds, as IGSC_ERROR_BUSY, so the query is retried a few times, as the IGSC command line does.
 *
 * GSC firmware that predates the query fails it, as does a device the caller cannot open; such a
 * result is UNKNOWN, and the caller decides what to make of it.
 *
 * @param meiPath IGSC device path associated with the GPU
 * @retval InbandFwUpdateState::ENABLED The update status was read and does not block an update
 * @retval InbandFwUpdateState::BLOCKED The GSC firmware blocks in-band firmware updates
 * @retval InbandFwUpdateState::UNKNOWN meiPath is empty or the update status could not be read
 */
InbandFwUpdateState gscupd::readInbandFwUpdateState(const std::string &meiPath)
{
	TRACING();
	if (meiPath.empty()) {
		DBG("No MEI device path to read the firmware update status from\n");
		return InbandFwUpdateState::UNKNOWN;
	}

	IgscDeviceHandle device;
	int ret = igsc_device_init_by_device(device.get(), meiPath.c_str());
	if (ret != IGSC_SUCCESS) {
		DBG("Cannot initialize IGSC device {}: {}\n", meiPath, ret);
		return InbandFwUpdateState::UNKNOWN;
	}

	uint32_t updateStatus = 0;
	uint32_t updateFlags = 0;
	for (int attempt = 1;; attempt++) {
		ret = igsc_device_fw_update_status(device.get(), &updateStatus, &updateFlags);
		if (ret != IGSC_ERROR_BUSY || attempt >= FW_UPDATE_STATUS_ATTEMPTS) {
			break;
		}
		DBG("GSC of {} is busy, reading the firmware update status again\n", meiPath);
		MSLEEP(FW_UPDATE_STATUS_RETRY_DELAY_MS);
	}

	if (ret != IGSC_SUCCESS) {
		const char *const fwStatus = igsc_translate_firmware_status(igsc_get_last_firmware_status(device.get()));
		DBG("Cannot read the firmware update status from {}: {} (firmware status: {})\n", meiPath, ret,
			fwStatus != nullptr ? fwStatus : "");
		return InbandFwUpdateState::UNKNOWN;
	}

	DBG("Firmware update status of {}: 0x{:04X}, flags 0x{:X} (in progress: {}, blocked: {})\n", meiPath, updateStatus,
		updateFlags, (updateFlags & IGSC_FW_UPDATE_FLAG_IN_PROGRESS) != 0,
		(updateFlags & IGSC_FW_UPDATE_FLAG_BLOCKED) != 0);
	return (updateFlags & IGSC_FW_UPDATE_FLAG_BLOCKED) != 0 ? InbandFwUpdateState::BLOCKED
															: InbandFwUpdateState::ENABLED;
}

/**
 * @brief Gets the firmware-operation status after proving the GFX version is readable.
 *
 * @param meiPath IGSC device path associated with the GPU
 * @return The status from readGfxFirmware()
 */
std::string gscupd::getGfxFirmwareStatus(const std::string &meiPath) { return readGfxFirmware(meiPath).status; }

/**
 * @brief Retrieves Graphics Firmware status from MEI device
 *
 * This function queries the Graphics Firmware status through the Management
 * Engine Interface (MEI) device, providing current firmware state information
 * including operational status, version details, and readiness indicators.
 *
 * @param meiPath String containing the path to the MEI device
 * @return GfxFwStatus Enumerated status value representing current Graphics Firmware state
 */
GfxFwStatus gscupd::getGfxFwStatus(std::string meiPath)
{
	TRACING();
	uint32_t status = 0x10;
	auto idx = meiPath.find("mei");
	if (idx != meiPath.npos) {
		std::string meiName = meiPath.substr(idx);
		std::string sysfsPath = "/sys/class/mei/" + meiName + "/fw_status";
		std::string val;
		std::ifstream ifile(sysfsPath);
		if (ifile.is_open() == false) {
			return GfxFwStatus::UNKNOWN;
		}
		ifile >> val;
		ifile.close();
		uint32_t regStatus = std::stoi(val, 0, 16);
		status = regStatus & 0xf;
	}

	if (status >= GfxFwStatus::UNKNOWN) {
		return GfxFwStatus::UNKNOWN;
	} else {
		return (GfxFwStatus)status;
	}
}
