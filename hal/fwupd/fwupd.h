/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _FWUPD_H_
#define _FWUPD_H_

#include <device.h>
#include <os.h>
#include <string>
#include <vector>
#include <zes_api.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4200)
#endif

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

#include <igsc_lib.h>

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#ifdef _MSC_VER
#pragma warning(pop)
#endif

enum fwType
{
	GFX,
	GFX_DATA,
	GFX_CODE_DATA,
	OP_CODE,
	OP_DATA,
	GFX_PSCBIN,
	FAN_TABLE,
	VR_CONFIG,
	AMC,
	FDO,
	COMPOSITE,
	MAX_FW_TYPE,
};

/**
 * @brief ComponentIdentifier values used by Intel GPU PLDM (DSP0267 Type 5) firmware packages
 *
 * These are the vendor-defined identifiers carried in the Component Image Information Area of a
 * composite package. firmware::updateComposite() maps them onto the firmware types this stack can
 * flash; see compositeComponents[] in firmware.cpp.
 */
typedef enum
{
	PLDM_COMPONENT_ID_UNUSED = 0x0001,
	PLDM_COMPONENT_ID_IFWI = 0x0002,
	PLDM_COMPONENT_ID_AMC_RECOVERY = 0x0003,
	PLDM_COMPONENT_ID_AMC = 0x0004,
	PLDM_COMPONENT_ID_VR_CONFIG_RECOVERY = 0x0005,
	PLDM_COMPONENT_ID_VR_CONFIG = 0x0006,
	PLDM_COMPONENT_ID_GFX_CODE_RECOVERY = 0x0007,
	PLDM_COMPONENT_ID_GFX_CODE = 0x0008,
	PLDM_COMPONENT_ID_GFX_DATA_RECOVERY = 0x0009,
	PLDM_COMPONENT_ID_GFX_DATA = 0x000A,
} pldm_component_id_t;

/**
 * @brief Which components of a composite package a single updateFW() call is responsible for
 *
 * A composite update runs in two passes: the components reachable through sysman are flashed in
 * parallel across devices, then the components owned by the AMC (AMC and VR_CONFIG) are flashed
 * once per AMC card. The scope keeps one orchestrator serving both passes without flashing the
 * same AMC once per attached GPU.
 */
enum compositeScope
{
	COMPOSITE_SCOPE_NONE, // not a composite update
	COMPOSITE_SCOPE_GPU,  // components flashed through sysman on this device
	COMPOSITE_SCOPE_AMC,  // components flashed through the AMC over PLDM (AMC, VR_CONFIG)
};

enum fwupdPreference
{
	FWUPD_PREFERENCE_GSC,
	FWUPD_PREFERENCE_SYSMAN,
	FWUPD_PREFERENCE_AMC,
	FWUPD_PREFERENCE_MAX,
};

/**
 * @brief How one component of a composite package ended, for the summary printed after the update
 */
enum class componentStatus
{
	Updated,	 // flashed
	Skipped,	 // the device already has the same or a newer version; counts as passed
	Failed,		 // flashing it failed
	NotAttempted // left out because an earlier component of the same device failed
};

struct componentOutcome
{
	std::string name; // e.g. "GFX_CODE"
	componentStatus status;
};

struct firmwareInfo
{
	bool jsonOutput;
	bool assumeYes;
	bool forceUpdate;
	bool setSvn; // --set-svn: commit the pending SVN of the AMC firmware that runs now; nothing is flashed
	std::string deviceId;
	uint32_t amcIndex;
	uint32_t deviceIndex;
	int fwType;				  // GFX, GFX_DATA, GFX_CODE_DATA, GFX_PSCBIN, FAN_TABLE, VR_CONFIG, AMC, FDO, COMPOSITE
	std::string firmwareType; // This is the string representation of fwType
	std::string filePath;
	device *dev;
	fwupdPreference preference;
	uint32_t totalThreads;
	uint32_t curThread;

	// Composite (PLDM Type 5) package handling. Only meaningful while a COMPOSITE update is running.
	bool fdoOnly;				 // --fdo was passed: flash the IFWI component and nothing else
	compositeScope scope;		 // which components this call is responsible for
	std::string imageLabel;		 // component being flashed, e.g. "GFX_CODE 1/3", for progress and errors
	uint16_t pldmComponentId;	 // component to select from filePath, 0 for the whole package
	uint32_t componentsApplied;	 // out: components flashed by this call, set by a COMPOSITE update
	uint32_t componentsUpToDate; // out: components skipped because the device already has them, set by a COMPOSITE
								 // update
	// out: set by an update handler that left a component of a COMPOSITE update unflashed because the device
	// already has the same or a newer version; the component then counts as passed
	bool upToDate;
	// out: every component of a COMPOSITE update this call took up, in package order, with how it ended
	std::vector<componentOutcome> componentResults;

	igsc_device_handle handle;
	std::vector<char> buffer;
	// buffer already holds the image to flash, do not read filePath: set for a component of a composite package
	// and by fwupd::updateGfxData(), which reads the image to check its version
	bool imagePreloaded;
	igsc_fwdata_image *oimg;
	igsc_oprom_image *opimg;

	zes_firmware_handle_t firmwareHandle;
};

struct firmwareProgressInfo
{
	zes_firmware_handle_t firmwareHandle;
	std::mutex firmwareProgressMutex;
	bool flashComplete;
	uint32_t deviceIndex;
	uint32_t curThread;
	uint32_t totalThreads;
	const char *label; // what is being flashed, shown on the progress line; null when there is nothing to add
};

/**
 * @brief What fwupd::inspectFwDataImage() found out about a GFX_DATA image
 */
struct fwDataImageCheck
{
	std::string reason; // why the device would refuse the image; empty when it accepts it or it cannot be judged
	// The image is not newer than the device: its OEM manufacturing data version is the same or lower, or its
	// ARB SVN is lower. Only set when both versions were read.
	bool notNewer = false;
	std::string versions; // the versions that were compared, for messages; empty when they were not read
};

/**
 * @brief How a GFX code image compares with the GFX firmware of the device, see fwupd::checkGfxImage()
 */
struct gfxImageCheck
{
	enum class verdict
	{
		Unknown, // either version could not be read, or IGSC could not compare them
		Newer,
		Same,
		Older,
		NotCompatible, // the image is for a different platform
	};
	verdict result = verdict::Unknown;
	std::string imageVersion;  // e.g. "DG02_1.3000"; empty when it could not be read
	std::string deviceVersion; // empty when it could not be read
};

class fwupd
{

public:
	fwupd() {}
	virtual ~fwupd() {}
	std::vector<char> readImageContent(const char *filePath);
	ze_result_t updateFW(firmwareInfo *fwInfo);
	[[nodiscard]] static std::string checkFwDataImage(const std::string &meiPath, const std::vector<char> &image);
	[[nodiscard]] static fwDataImageCheck inspectFwDataImage(const std::string &meiPath,
															 const std::vector<char> &image);
	[[nodiscard]] static gfxImageCheck checkGfxImage(const std::string &meiPath, const std::vector<char> &image);

	/**
	 * @brief Tells whether an update handler has already printed its own error for a failed update
	 *
	 * updateFW() explains ZE_RESULT_ERROR_UNINITIALIZED, ZE_RESULT_ERROR_INVALID_ARGUMENT and
	 * ZE_RESULT_ERROR_INVALID_SIZE, and updateGfxData() explains ZE_RESULT_ERROR_UNSUPPORTED_VERSION, so a
	 * caller adds a generic error line only for the other codes.
	 *
	 * @param [in] result Result of the failed update handler
	 * @return bool true if the handler has already printed an error for result
	 */
	[[nodiscard]] static constexpr bool failureAlreadyReported(ze_result_t result) noexcept
	{
		return result == ZE_RESULT_ERROR_UNINITIALIZED || result == ZE_RESULT_ERROR_INVALID_ARGUMENT ||
			   result == ZE_RESULT_ERROR_INVALID_SIZE || result == ZE_RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	virtual ze_result_t preUpdateAMC(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateAMC(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t postUpdateAMC(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateGfx(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateGfx(firmwareInfo *fwInfo);
	virtual ze_result_t postUpdateGfx(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateGfxData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateGfxData(firmwareInfo *fwInfo);
	virtual ze_result_t preUpdateFdo(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateFdo(firmwareInfo *fwInfo) { return updateFW(fwInfo); };
	virtual ze_result_t postUpdateFdo(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t postUpdateOpCode(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateOpCode(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateOpCode(firmwareInfo *fwInfo) { return updateFW(fwInfo); };
	virtual ze_result_t postUpdateOpData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateOpData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateOpData(firmwareInfo *fwInfo) { return updateFW(fwInfo); };
	virtual ze_result_t postUpdateGfxData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateGfxCodeData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateGfxCodeData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t postUpdateGfxCodeData(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateGfxPscBin(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateGfxPscBin(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t postUpdateGfxPscBin(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateFanTable(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateFanTable(firmwareInfo *fwInfo) { return updateFW(fwInfo); };
	virtual ze_result_t postUpdateFanTable(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t preUpdateVrConfig(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
	virtual ze_result_t updateVrConfig(UNUSED firmwareInfo *fwInfo) { return updateFW(fwInfo); };
	virtual ze_result_t postUpdateVrConfig(UNUSED firmwareInfo *fwInfo) { return ZE_RESULT_SUCCESS; };
};

using updateFW = ze_result_t (fwupd::*)(firmwareInfo *fwInfo);

struct updateFWCmdStruct
{
	int fw;
	std::string fwName;
	fwupdPreference preference;
	updateFW preUpdateFunc;
	updateFW updateFunc;
	updateFW postUpdateFunc;
	zes_firmware_handle_t firmwareHandle;
	std::string name;
	std::string version;
};

void commonProgressCallback(uint32_t done, uint32_t total, void *ctx);

#endif
