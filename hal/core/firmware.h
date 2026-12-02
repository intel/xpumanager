/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _FIRMWARE_H
#define _FIRMWARE_H

#include "amc_prefetch.h"
#include "sysman.h"
#include <fwupd.h>
#include <os.h>
#include <span>
#include <string>
#include <string_view>

#define TOSTR(x) #x

// One row of the PLDM ComponentIdentifier to firmware type mapping, defined in firmware.cpp.
struct compositeComponentMap;
// Security revision number state of an AMC, defined in hal/amc/amc_svn.h
enum class amcSvnState;

class LIBXPUM_API firmware : public sysman
{
private:
	uint32_t firmwareCount;
	zes_firmware_handle_t *firmwareList;
	zes_firmware_properties_t *propertiesList;
	updateFWCmdStruct *updateFWCmds;
	fwupd **fwupdArray;
	// Enumeration goes through the GSC over MEI and costs ~1 s per device as root on some
	// platforms, so it runs on first use instead of in init().
	zes_device_handle_t zesDevice = nullptr;
	// Driver of zesDevice, needed to check which Sysman extensions it supports
	zes_driver_handle_t zesDriver = nullptr;
	bool enumerated = false;
	ze_result_t enumResult = ZE_RESULT_SUCCESS;
	// zesDeviceEnumFirmwares succeeded, so a failed enumResult comes from a property query
	bool firmwareListed = false;
	// Name of every firmware the device reported, known here or not, to explain a missing type.
	std::vector<std::string> enumeratedNames;

	[[nodiscard]] ze_result_t ensureEnumerated();
	[[nodiscard]] ze_result_t checkFlashOverride(const firmwareInfo *fwInfo);
	std::string describeEnumerated() const;

	ze_result_t runUpdateSequence(updateFWCmdStruct &cmd, firmwareInfo *fwInfo);
	ze_result_t updateComposite(firmwareInfo *fwInfo);
	const compositeComponentMap *selectComponent(uint16_t identifier, const firmwareInfo *fwInfo, bool logSkips);

public:
	firmware();
	~firmware();
	ze_result_t getProperties(zes_firmware_handle_t firmwareHandle);
	ze_result_t enumFirmwares(zes_device_handle_t device);
	ze_result_t updateFW(firmwareInfo *fwInfo);
	[[nodiscard]] static ze_result_t checkInbandUpdateEnabled(uint32_t deviceIndex, pci *p);
	[[nodiscard]] bool offersFirmware(const std::string &fwName, std::string *exposed = nullptr);
	ze_result_t getFWversion(fwType type, const char *bdfStr, char *version, uint32_t size);
	ze_result_t getAmcSerialNumber(const char *bdfStr, char *serialNum, uint32_t size);
	ze_result_t getAmcPartNumber(const char *bdfStr, char *partNum, uint32_t size);
	ze_result_t getAmcTdp(const char *bdfStr, char *tdp, size_t *bufferSize);
	ze_result_t getAmcTdpWatts(const char *bdfStr, uint32_t *watts);
	ze_result_t getAmcSvnState(const char *bdfStr, amcSvnState *state);
	int getAmcIndex(std::string gpuBdfStr);
	void prefetchAmc(std::span<const AmcPrefetchRequest> requests);
	[[nodiscard]] static bool amcPartNumberCached(std::string_view bdf);
	[[nodiscard]] static bool amcTdpCached(std::string_view bdf);
	bool hasAmcFirmware();
	void setZesDriver(zes_driver_handle_t zesD) { zesDriver = zesD; }

	ze_result_t init(zes_device_handle_t device) override;
	ze_result_t zesRun(zes_device_handle_t device) override;
};

#endif