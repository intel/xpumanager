/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CMD_CONFIG_H
#define _CMD_CONFIG_H

#include "cmds.h"
#include <os.h>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

enum configCmdType
{
	CONFIGHELP,
	CONFIGJSON,
	CONFIGDEVICE,
	TILE,
	SET_HEALTH_STATUS,
	FREQUENCYRANGE,
	FREQUENCYLOCK,
	RESETFREQUENCYRANGE,
	POWERLIMIT,
	POWERTYPE,
	STANDBYMODE,
	SCHEDULERMODE,
	MEMORYECC,
	RESET,
	COLDRESET,
	IGNORE_GPU_USER_PROCESSES,
	FORCE_RESET_GPUS,
	CLEARRAS,
	PCIEDOWNGRADE,
	FANSPEED,
	FANCURVE,
	FANCURVERPM,
	FANID,
	TOTAL_CONFIG,
};

/**
 * @brief Returns the string name for a config command.
 *
 * @param[in] t The config command type.
 * @return std::string_view The CLI flag name (e.g. "--memoryecc"), or "" if the command has no flag name.
 */
constexpr std::string_view configCmdName(configCmdType t) noexcept
{
	switch (t) {
	case CONFIGHELP:
		return "--help";
	case CONFIGJSON:
		return "--json";
	case CONFIGDEVICE:
		return "--device";
	case TILE:
		return "--tile";
	case SET_HEALTH_STATUS:
		return "--set-health-status";
	case FREQUENCYRANGE:
		return "--frequencyrange";
	case FREQUENCYLOCK:
		return "--frequencylock";
	case RESETFREQUENCYRANGE:
		return "--resetfrequencyrange";
	case POWERLIMIT:
		return "--powerlimit";
	case POWERTYPE:
		return "--powertype";
	case STANDBYMODE:
		return "--standby";
	case SCHEDULERMODE:
		return "--scheduler";
	case MEMORYECC:
		return "--memoryecc";
	case RESET:
		return "--reset";
	case COLDRESET:
		return "--coldreset";
	case IGNORE_GPU_USER_PROCESSES:
		return "--ignore-gpu-user-processes";
	case FORCE_RESET_GPUS:
		return "--force-reset-gpus";
	case CLEARRAS:
		return "--clear-ras-errors";
	case PCIEDOWNGRADE:
		return "--pciedowngrade";
	case FANSPEED:
		return "--fanspeed";
	case FANCURVE:
		return "--fancurve";
	case FANCURVERPM:
		return "--fancurve-rpm";
	case FANID:
		return "--fanid";
	case TOTAL_CONFIG:
		return "";
	}
	return "";
}

// Maps a --set-health-status value to the Sysman health status; documented at its definition in cmd_config.cpp.
[[nodiscard]] std::optional<zes_device_health_status_ext_t> parseHealthStatus(std::string_view status);

// Prints why setting the health status of a GPU failed; documented at its definition in cmd_config.cpp.
void reportHealthStatusFailure(uint32_t gpu, ze_result_t result);

/**
 * @brief Where cmdConfig::checkColdResetPreconditions() reads the state of the system from; tests pass fakes
 */
struct ColdResetLookups
{
	SlotPowerInfo (*slotPower)(const std::string &gpuBdf);			  ///< Whether the GPU's slot can be power-cycled
	std::vector<uint32_t> (*gpuProcesses)(const std::string &gpuBdf); ///< IDs of the processes using the GPU
	std::vector<std::string> (*slotPeers)(const std::string &gpuBdf); ///< Other devices a slot power cycle resets
};

struct configCmdStruct;

class cmdConfig : public cmds
{

public:
	cmdConfig() { name = "config"; }
	~cmdConfig() {}
	void help(HELP helpType = FULL_HELP);
	void displayDeviceConfig(devInfo *d);
	static std::string buildDeviceConfigJson(devInfo *d, size_t indent = 0);
	static void setConfigOption(configCmdType type, std::string val, bool enabled = true);
	ze_result_t setHealthStatus(devInfo *d);
	ze_result_t setFrequencyRange(devInfo *d);
	ze_result_t setFrequencyLock(devInfo *d);
	ze_result_t resetFrequencyRange(devInfo *d);
	ze_result_t setPowerLimit(devInfo *d);
	ze_result_t setStandby(devInfo *d);
	ze_result_t setScheduler(devInfo *d);
	ze_result_t setMemoryEcc(devInfo *d);
	ze_result_t setPCIeGenUpdate(devInfo *d);
	ze_result_t resetDevice(devInfo *d);
	ze_result_t clearRasErrors(devInfo *d);
	ze_result_t setFanSpeed(devInfo *d);
	ze_result_t setFanCurve(devInfo *d);
	ze_result_t setFanCurveRpm(devInfo *d);
	ze_result_t getSelectedFanId(int32_t &fanId);
	ze_result_t coldResetDevice(devInfo *d);
	[[nodiscard]] static ze_result_t checkColdResetPreconditions(devInfo *d, const ColdResetLookups &lookups);
	int run(arg_struct *args);
	[[nodiscard]] bool recoversWithoutDriver(std::span<char *const> cmdArgs) const override;

protected:
	[[nodiscard]] CommandPlan needs(std::span<char *const> cmdArgs) const override;
};

using configSubCmdFunc = ze_result_t (cmdConfig::*)(devInfo *d);

struct configCmdStruct
{
	configSubCmdFunc func{nullptr};
	bool enabled{false};
	std::string val{};
	bool canRunOnIGPU{false};
	Privilege required{Privilege::NONE}; ///< What the option needs; see planFromOptions()
	DriverMode driver{DriverMode::None}; ///< Driver mode the option needs beyond the plan's
};

#endif
