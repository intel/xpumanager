/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CMD_SMI_H
#define _CMD_SMI_H

#include <optional>
#include "proc_fdinfo.h"
#include "cmds.h"
#include "cmd_ps.h"
#include "table_builder.h"
#include <enginegroup.h>
#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <cstdint>

/**
 * @brief Per-device snapshot needed to compute delta-based metrics (power, utilization)
 */
struct SmiBaseline
{
	// power: tile_id -> (energy_microjoules, timestamp_microseconds)
	std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileEnergy;

	// engine util: one busyness counter reading per engine group the device exposes
	std::vector<EngineActivitySample> engineActivity;

	// engine util from fdinfo instead, where sysman engine counters aren't allowed; the
	// snapshots are taken once for all devices by collectAndRender()
	bool useFdinfo = false;
};

/**
 * @brief Per-device metrics collected for display
 */
struct SmiDeviceStats
{
	uint32_t devIndex = 0;
	std::string name;
	std::string pciBdf;
	std::string driverVersion;
	std::string kmdVersion;

	// Static properties
	std::optional<bool> eccEnabled; ///< nullopt when no source can tell
	std::string eccUnknown{"N/A"};	///< What to show when eccEnabled is nullopt, e.g. "N/A (needs zeInit)"

	// Fan
	int32_t fanSpeedPct = -1;
	bool fanValid = false;

	// Temperature
	double gpuTempC = 0.0;
	bool tempValid = false;

	// Power: current draw + TDP limit
	double powerCurrentW = 0.0;
	double powerTdpW = 0.0;
	bool powerValid = false;

	// Memory
	double memUsedMiB = 0.0;
	double memTotalMiB = 0.0;
	bool memValid = false;

	// GPU utilization (from engine activity)
	double gpuUtilPercent = 0.0;
	bool utilValid = false;
};

/**
 * @brief Default GPU status output for xpu-smi with no arguments
 *
 * Displays a snapshot of all detected GPU devices including temperature,
 * power draw, memory usage, and utilization alongside a process listing.
 * The output uses a multi-column table format adapted for
 * Intel discrete GPU telemetry available via Level Zero / Sysman.
 */
class cmdSmi : public cmds
{
public:
	cmdSmi() { name = "smi"; }
	~cmdSmi() {}
	void help(HELP helpType = FULL_HELP);
	int run(arg_struct *args);
	std::pair<ze_result_t, std::string> collectAndRender(arg_struct *args);
	[[nodiscard]] static std::string bannerKmdVersion(const std::vector<SmiDeviceStats> &devStats);

	/// --all: keep the idle runtime contexts a multi-GPU process holds on GPUs it is not
	/// using in the process table, as "ps --all" does.
	bool showAll = false;

	// Pure helpers for the GPU table and its Name slot. Public so the layout can be unit
	// tested without a GPU: they read nothing but their arguments.
	[[nodiscard]] static std::string shortDeviceName(std::string_view deviceName);
	[[nodiscard]] static std::vector<std::string> wrapDeviceName(std::string_view deviceName, size_t width);
	[[nodiscard]] static TableBuilder buildGpuTable(const std::vector<SmiDeviceStats> &devStats,
													const std::string &lzVersion);
	static void applyFdinfoUtil(SmiDeviceStats &stats, const ProcUtil &util);
	[[nodiscard]] static std::string privilegeNote(const std::vector<SmiDeviceStats> &devStats, bool privileged);

private:
	static void collectStaticProps(SmiDeviceStats &stats, devInfo *dev);
	static void collectFan(SmiDeviceStats &stats, devInfo *dev);
	static void collectTemperature(SmiDeviceStats &stats, devInfo *dev);
	static void collectMemory(SmiDeviceStats &stats, devInfo *dev);
	static void collectPowerTdp(SmiDeviceStats &stats, devInfo *dev);
	static void captureBaseline(SmiBaseline &baseline, devInfo *dev);
	static void computeFromBaseline(SmiDeviceStats &stats, const SmiBaseline &baseline, devInfo *dev);

	[[nodiscard]] static TableBuilder buildProcessTable(const std::vector<devInfo> &deviceList,
														const std::vector<std::vector<psInfo>> &procsPerDevice);
};

#endif
