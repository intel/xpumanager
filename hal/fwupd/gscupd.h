/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _GSCUPD_H
#define _GSCUPD_H

#include "fwupd.h"
#include <device.h>
#include <optional>
#include <pci.h>
#include <string>
#include <vector>
#include <zes_api.h>

enum GfxFwStatus
{
	RESET,
	INIT,
	RECOVERY,
	TEST,
	FW_DISABLED,
	NORMAL,
	DISABLE_WAIT,
	OP_STATE_TRANS,
	INVALID_CPU_PLUGGED_IN,
	UNKNOWN
};

/// Whether the GSC firmware takes a firmware update from the host (in-band), as igsc_device_fw_update_status()
/// reports it.
enum class InbandFwUpdateState
{
	ENABLED, // the update status was read and does not block an update
	BLOCKED, // the update status carries IGSC_FW_UPDATE_FLAG_BLOCKED
	UNKNOWN, // the update status could not be read, e.g. the GSC firmware predates the query
};

/// What one IGSC session reports about the GFX firmware.
struct GfxFirmwareInfo
{
	std::optional<std::string> version; // as Level Zero formats it: <project>_<hotfix>.<build>
	std::string status;
};

struct img
{
	uint32_t size;
	uint8_t blob[1];
};

class gscupd : public fwupd
{
public:
	gscupd() {}
	~gscupd() {}

	ze_result_t cmnPreUpdate(firmwareInfo *fwInfo, bool checkType = true);

	ze_result_t preUpdateGfx(firmwareInfo *fwInfo) override;
	ze_result_t updateGfx(firmwareInfo *fwInfo) override;
	ze_result_t postUpdateGfx(firmwareInfo *fwInfo) override;

	ze_result_t preUpdateGfxData(firmwareInfo *fwInfo) override;
	ze_result_t updateGfxData(firmwareInfo *fwInfo) override;
	ze_result_t postUpdateGfxData(firmwareInfo *fwInfo) override;

	ze_result_t updateGfxCodeData(firmwareInfo *fwInfo) override;
	ze_result_t updateOpCode(firmwareInfo *fwInfo) override;
	ze_result_t updateOpData(firmwareInfo *fwInfo) override;
	ze_result_t postUpdateOpCode(UNUSED firmwareInfo *fwInfo) override;
	ze_result_t postUpdateOpData(UNUSED firmwareInfo *fwInfo) override;
	ze_result_t updateGfxPscBin(firmwareInfo *fwInfo) override;

	ze_result_t preUpdateFanTable(firmwareInfo *fwInfo) override;
	ze_result_t updateFanTable(firmwareInfo *fwInfo) override;
	ze_result_t postUpdateFanTable(firmwareInfo *fwInfo) override;

	ze_result_t updateLateBinding(firmwareInfo *fwInfo);

	ze_result_t updateVrConfig(firmwareInfo *fwInfo) override;

	ze_result_t updateOprom(firmwareInfo *fwInfo, igsc_oprom_type type);
	int getOpromVersion(const char *bdfStr, igsc_oprom_type type, uint8_t *version, size_t versionSize);
	bool isGscRightType(std::vector<char> &buffer, int expectedType);
	std::vector<pci_addr_mei_device> getPCIAddrAndMeiDevices();
	GfxFirmwareInfo readGfxFirmware(const std::string &meiPath);
	std::string getGfxFirmwareStatus(const std::string &meiPath);
	[[nodiscard]] static InbandFwUpdateState readInbandFwUpdateState(const std::string &meiPath);
	GfxFwStatus getGfxFwStatus(std::string meiPath);
	int firmware_check_hw_config(struct igsc_device_handle *handle, std::vector<char> &buffer);
	const char *transGfxFwStatusToString(GfxFwStatus status);
};

#endif
