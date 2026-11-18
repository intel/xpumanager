/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CMD_STATS_H
#define _CMD_STATS_H

#include "cmds.h"
#include "printer.h"
#include "table_builder.h"
#include <enginegroup.h>
#include <os.h>
#include <chrono>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <limits>
#include <functional>
#include <sstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <ze_api.h>
#include "proc_fdinfo.h"

enum statsCmdType
{
	STATS_HELP,
	STATS_JSON,
	STATS_DEVICE,
	STATS_EU,
	STATS_RAS,
	STATS_SAMPLES,
	STATS_INTERVAL,
	STATS_LIST_OFFLINE_PAGES,
	TOTAL_STATS,
};

struct statsCmdStruct;

constexpr size_t DEFAULT_SAMPLE_COUNT = 2;
constexpr std::chrono::milliseconds DEFAULT_SAMPLE_INTERVAL{100};

struct SummaryStats
{
	bool valid = false;
	double current = 0.0;
	double min = 0.0;
	double max = 0.0;
	double avg = 0.0;
};

/**
 * @brief Configured GPU frequency range of one tile, as Level Zero reports it
 *
 * The limits set with `config --frequencyrange` (or the driver default), not the lowest and
 * highest clock sampled during the run, which SummaryStats::min and SummaryStats::max hold.
 */
struct FrequencyRange
{
	double min = 0.0; ///< Lower limit in MHz; negative means Level Zero reports no lower limit
	double max = 0.0; ///< Upper limit in MHz; negative means Level Zero reports no upper limit
};

struct MemoryCounters
{
	uint64_t read = 0;
	uint64_t write = 0;
	uint64_t maxBandwidth = 0;
	uint64_t timestamp = 0;
	bool valid = false;
};

struct PciCounters
{
	uint64_t read = 0;
	uint64_t write = 0;
	uint64_t timestamp = 0;
	bool valid = false;
};

/**
 * @brief Per-tile EU Array metrics samples for statistics collection
 *
 * Stores EU Active/Stall/Idle percentage samples per tile, collected using
 * the Level Zero metrics API (ComputeBasic metric group). These metrics
 * represent the normalized utilization of Execution Units across all tiles.
 */
struct EuArrayMetrics
{
	std::map<uint32_t, std::vector<double>> activePerTile; // tile_id -> EU active % samples
	std::map<uint32_t, std::vector<double>> stallPerTile;  // tile_id -> EU stall % samples
	std::map<uint32_t, std::vector<double>> idlePerTile;   // tile_id -> EU idle % samples
	bool valid = false;
};

struct RasCounter
{
	std::map<uint32_t, uint64_t> correctablePerTile;   // tile_id -> correctable count
	std::map<uint32_t, uint64_t> uncorrectablePerTile; // tile_id -> uncorrectable count
	uint64_t correctableTotal = 0;
	uint64_t uncorrectableTotal = 0;
	uint64_t total = 0;
	bool valid = false;
	const char *categoryName = nullptr;
};

struct EngineSnapshot
{
	uint64_t activeTime = 0;
	uint64_t timestamp = 0;
	bool valid = false;
};

struct EngineInstanceTracker
{
	uint32_t engineIndex = 0;
	EngineSnapshot baseline{};
	std::vector<double> samples;
};

struct PowerSnapshot
{
	uint64_t energy = 0;
	uint64_t timestamp = 0;
	bool valid = false;
};

struct TilePowerSnapshot
{
	std::map<uint32_t, uint64_t> energy;	// tile_id -> energy in microjoules
	std::map<uint32_t, uint64_t> timestamp; // tile_id -> timestamp in microseconds
	bool valid = false;
};

struct TileMemoryBandwidthSnapshot
{
	std::map<uint32_t, uint64_t> readCounter;  // tile_id -> read counter in bytes
	std::map<uint32_t, uint64_t> writeCounter; // tile_id -> write counter in bytes
	std::map<uint32_t, uint64_t> maxBandwidth; // tile_id -> max bandwidth in bytes/sec
	std::map<uint32_t, uint64_t> timestamp;	   // tile_id -> timestamp in microseconds
	bool valid = false;
};

struct PcieBandwidthSnapshot
{
	uint64_t rxCounter = 0; // received bytes counter
	uint64_t txCounter = 0; // transmitted bytes counter
	uint64_t timestamp = 0; // timestamp in microseconds
	bool valid = false;
};

struct TileEngineSnapshot
{
	std::map<uint32_t, uint64_t> activeTime; // tile_id -> active time
	std::map<uint32_t, uint64_t> timestamp;	 // tile_id -> timestamp
	bool valid = false;
};

struct FabricPortSample
{
	uint32_t index = 0;
	zes_fabric_port_id_t portId = {};
	zes_fabric_port_id_t remoteId = {};
	zes_fabric_port_properties_t properties = {};
	zes_fabric_port_throughput_t throughput = {};
	bool hasProperties = false;
	bool hasThroughput = false;
};

struct ProcessUtilEntry
{
	uint32_t pid = 0;
	std::string name;
	ProcUtil util;
};

struct DeviceMetrics
{
	uint32_t deviceIndex = 0;
	std::string pciBdf;
	std::string deviceType;
	std::string startTimeIso;
	std::string endTimeIso;
	double elapsedSeconds = 0.0;

	bool energyValid = false;
	double energyConsumedJ = 0.0;

	SummaryStats gpuUtil;
	SummaryStats computeUtil;
	SummaryStats renderUtil;
	SummaryStats mediaUtil;
	SummaryStats copyUtil;

	SummaryStats gpuPower;
	SummaryStats gpuFrequency;
	SummaryStats mediaFrequency;
	SummaryStats memoryFrequency;
	SummaryStats memoryVoltage;
	SummaryStats fanSpeedPercent;
	SummaryStats fanSpeedRpm;

	std::map<uint32_t, std::vector<double>> gpuPowerPerTile;		// tile_id -> power samples in watts
	std::map<uint32_t, std::vector<double>> gpuFrequencyPerTile;	// tile_id -> GPU freq samples in MHz
	std::map<uint32_t, std::vector<double>> mediaFrequencyPerTile;	// tile_id -> media freq samples in MHz
	std::map<uint32_t, std::vector<double>> memoryFrequencyPerTile; // tile_id -> memory freq samples in MHz
	std::map<uint32_t, std::vector<double>> memoryVoltagePerTile;	// tile_id -> memory voltage samples in V
	std::map<uint32_t, std::vector<double>> gpuCoreTempPerTile;		// tile_id -> GPU core temp samples in Celsius
	std::map<uint32_t, std::vector<double>> memoryTempPerTile;		// tile_id -> memory temp samples in Celsius
	std::map<uint32_t, std::vector<double>> vrTempPerTile;			// tile_id -> VR (max) temp samples in Celsius
	std::map<uint32_t, std::vector<double>> vrTempPerSensor;	  // sensor_index -> single VR sensor samples in Celsius
	std::map<uint32_t, uint32_t> vrSensorTileIds;				  // sensor_index -> tile_id
	std::map<uint32_t, std::vector<double>> compositeTempPerTile; // tile_id -> composite temp samples in Celsius
	std::map<uint32_t, std::vector<double>> fanSpeedPercentSamplesPerFan; // fan_id -> fan speed samples in percent

	/// tile_id -> configured GPU frequency range, read once per run for the tiles in gpuFrequencyPerTile
	std::map<uint32_t, FrequencyRange> gpuFrequencyRangePerTile;

	std::map<uint32_t, std::vector<double>> memoryReadKBpsPerTile;	// tile_id -> read throughput samples in kB/s
	std::map<uint32_t, std::vector<double>> memoryWriteKBpsPerTile; // tile_id -> write throughput samples in kB/s
	std::map<uint32_t, std::vector<double>> memoryBandwidthPercentPerTile; // tile_id -> bandwidth utilization samples %
	std::map<uint32_t, std::vector<double>> memoryUsedMiBPerTile;		   // tile_id -> used memory samples in MiB
	std::map<uint32_t, std::vector<double>> memoryUtilPercentPerTile;	   // tile_id -> memory utilization samples %

	// PCIe throughput samples (device-level, not per-tile)
	std::vector<double> pcieReadKBpsSamples;  // PCIe read throughput samples in kB/s
	std::vector<double> pcieWriteKBpsSamples; // PCIe write throughput samples in kB/s

	// Per-tile utilization samples: overall GPU (the busiest engine on the tile), then one
	// entry per engine class aggregated across the engines of that class
	std::map<uint32_t, std::vector<double>> gpuUtilPerTile;		// tile_id -> busiest engine utilization samples %
	std::map<uint32_t, std::vector<double>> computeUtilPerTile; // tile_id -> compute engine utilization samples %
	std::map<uint32_t, std::vector<double>> renderUtilPerTile;	// tile_id -> render engine utilization samples %
	std::map<uint32_t, std::vector<double>> mediaUtilPerTile;	// tile_id -> media engine utilization samples %
	std::map<uint32_t, std::vector<double>> copyUtilPerTile;	// tile_id -> copy engine utilization samples %

	SummaryStats gpuCoreTemp;
	SummaryStats memoryTemp;
	SummaryStats vrTemp;

	SummaryStats memoryReadKBps;
	SummaryStats memoryWriteKBps;
	SummaryStats memoryBandwidthPercent;
	SummaryStats memoryUsedMiB;
	SummaryStats memoryUtilPercent;

	SummaryStats pciReadKBps;
	SummaryStats pciWriteKBps;

	SummaryStats fabricRxKBps;
	SummaryStats fabricTxKBps;

	std::map<zes_ras_error_category_exp_t, RasCounter> rasCounters;
	EuArrayMetrics euMetrics;
	ze_result_t euResult = ZE_RESULT_SUCCESS; ///< Result of the last EU collection; see absentFor()

	uint32_t offlinePageCount = 0;

	std::vector<std::string> computeEngineDetails;
	std::vector<std::string> renderEngineDetails;
	std::vector<std::string> decoderEngineDetails;
	std::vector<std::string> encoderEngineDetails;
	std::vector<std::string> copyEngineDetails;
	std::vector<std::string> mediaEmEngineDetails;

	bool hasFabricData = false;

	std::vector<ProcessUtilEntry> processUtils;
};

/**
 * @brief Printer for stats table output
 */
class StatsTextPrinter : public Printer
{
public:
	StatsTextPrinter() : Printer() {}
	void print(nlohmann::ordered_json *jsonObj) override;

private:
	void printDeviceTable(const nlohmann::ordered_json &deviceJson);
	static void addPerTileMetricRows(TableBuilder &table, const nlohmann::ordered_json &json, const std::string &label,
									 const std::vector<std::string> &path, int precision = 0);
	static void addPerTileSensorMetricRows(TableBuilder &table, const nlohmann::ordered_json &json,
										   const std::string &label, const std::vector<std::string> &path,
										   int precision = 0);
	static void addPerTileRangeRows(TableBuilder &table, const nlohmann::ordered_json &json, const std::string &label,
									const std::vector<std::string> &path, int precision = 0);
	static void addPerFanMetricRows(TableBuilder &table, const nlohmann::ordered_json &json, const std::string &label,
									const std::vector<std::string> &path, int precision = 0);
	static void addMetricRow(TableBuilder &table, const nlohmann::ordered_json &deviceJson, const std::string &label,
							 const std::vector<std::string> &path);
	static void addEngineInstanceRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson,
									  const std::string &label, const std::vector<std::string> &path);
	static void addRasCounterRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson);
	static void addProcessUtilRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson);
};

class OfflinePagesTextPrinter : public Printer
{
public:
	OfflinePagesTextPrinter() : Printer() {}
	void print(nlohmann::ordered_json *jsonObj) override;

private:
	static void printOfflinePagesTable(const nlohmann::ordered_json &deviceJson);
};

/**
 * @brief Aggregate verdict for one --list-offline-pages invocation.
 *
 * Offline-page reporting depends on the GPU, its driver and the build, so a run can
 * end up with no data through no fault of any single device. This carries both halves
 * of that outcome: what the process should exit with, and the single notice to print.
 */
struct OfflinePagesOutcome
{
	/// ZE_RESULT_SUCCESS only when every queried device succeeded; otherwise the first
	/// failure seen, so a command that produced no data cannot report success.
	ze_result_t exitResult = ZE_RESULT_SUCCESS;

	/// One-shot "not supported" notice, empty when no device answered unsupported.
	/// Returned rather than logged so the decision is testable without a GPU.
	std::string summaryMessage;
};

/// fdinfo engine keys ("ccs", "vcs", ...). Transparent comparator so a std::string_view key
/// can be looked up without building a std::string.
using FdinfoEngineKeys = std::set<std::string, std::less<>>;

/// One fdinfo sampling window, as cmdStats::collectProcessUtils() closes it.
struct FdinfoUtilWindow
{
	fdinfo::PidUtilMap utilMap;	 ///< Per-process engine utilisation, the caller's own PID excluded.
	FdinfoEngineKeys measurable; ///< Engine classes fdinfo reported for the device, busy or not.
};

class cmdStats : public cmds
{

public:
	cmdStats() { name = "stats"; }
	~cmdStats() {}
	void help(HELP helpType = FULL_HELP);
	ze_result_t eu(devInfo *d);
	ze_result_t ras(devInfo *d);
	int run(arg_struct *args);

	// Pure helpers for the --list-offline-pages path. Public so they can be unit tested
	// without a GPU: pageOffline is not virtual, so the HAL cannot be substituted.
	static void annotateOfflinePagesFailure(ze_result_t result, nlohmann::ordered_json &deviceJson);
	static OfflinePagesOutcome summarizeOfflinePages(const std::vector<ze_result_t> &deviceResults);

	// Pure fdinfo fallback helpers for the process/engine-utilization path. Public so they
	// can be unit tested directly, without a device or Level Zero handle.
	static void deriveEngineTrackersFromFdinfo(const fdinfo::PidUtilMap &utilMap, const FdinfoEngineKeys &measurable,
											   std::vector<EngineInstanceTracker> &trackers,
											   std::string_view engineKey);
	static void applyFdinfoUtilFallback(const fdinfo::PidUtilMap &utilMap, const FdinfoEngineKeys &measurable,
										DeviceMetrics &metrics);
	static std::vector<ProcessUtilEntry> buildProcessUtilEntries(const fdinfo::PidUtilMap &utilMap,
																 const std::vector<zes_process_state_t> &processList,
																 uint32_t selfPid);

	// RAS counter collection for -r. Public so it can be unit tested without a GPU: a device
	// without RAS error sets needs no Level Zero handle.
	static ze_result_t collectRasCounters(devInfo *device, DeviceMetrics &metrics);

	// VR temperature JSON for stats. Public so it can be unit tested without a GPU: it only
	// reads the samples already collected in DeviceMetrics.
	static void addVrTemperatureJson(const DeviceMetrics &metrics, nlohmann::ordered_json &deviceJson);

	// Context for reading the sampled values: the configured GPU frequency range and the sampling
	// window. Public so they can be unit tested without a GPU: a default-constructed frequency HAL
	// has no frequency domains and needs no Level Zero handle.
	static void collectGpuFrequencyRanges(frequency *frequencyHandler,
										  const std::map<uint32_t, std::vector<double>> &gpuFrequencyPerTile,
										  std::map<uint32_t, FrequencyRange> &ranges);
	static void populateGpuFrequencyRangeJson(const std::map<uint32_t, FrequencyRange> &ranges,
											  nlohmann::ordered_json &deviceJson);
	static void populateSamplingJson(size_t sampleCount, std::chrono::milliseconds sampleInterval,
									 nlohmann::ordered_json &deviceJson);

protected:
	[[nodiscard]] CommandPlan needs(std::span<char *const> cmdArgs) const override;

private:
	static ze_result_t runListOfflinePages(std::vector<devInfo> &deviceList, Printer *printer, bool jsonMode);
	static std::string formatIso8601Timestamp(const std::chrono::system_clock::time_point &timePoint);
	static double computeUtilPercent(const EngineSnapshot &start, const EngineSnapshot &end);
	static SummaryStats computeSummaryStats(const std::vector<double> &samples);

	static ze_result_t enumerateEnginesByType(enginegroup *engineGroup, zes_engine_group_t engineType,
											  std::vector<EngineInstanceTracker> &trackers);
	static ze_result_t captureEnginesByType(enginegroup *engineGroup, zes_engine_group_t engineType,
											std::vector<EngineInstanceTracker> &trackers);
	static void populateEngineStats(const std::vector<EngineInstanceTracker> &trackers, const std::string &jsonKey,
									nlohmann::ordered_json &deviceJson, std::vector<std::string> &detailsVector);

	static ze_result_t collectPowerMetricsPerTile(power *powerHandler, TilePowerSnapshot &baseline,
												  std::map<uint32_t, std::vector<double>> &powerSamplesPerTile);
	static ze_result_t
	collectFrequencyMetricsPerTile(frequency *frequencyHandler,
								   std::map<uint32_t, std::vector<double>> &gpuFreqSamplesPerTile,
								   std::map<uint32_t, std::vector<double>> &mediaFreqSamplesPerTile,
								   std::map<uint32_t, std::vector<double>> &memoryFreqSamplesPerTile,
								   std::map<uint32_t, std::vector<double>> &memoryVoltageSamplesPerTile);
	static ze_result_t collectTemperatureMetricsPerTile(temperature *tempHandler,
														std::map<uint32_t, std::vector<double>> &gpuCoreTempPerTile,
														std::map<uint32_t, std::vector<double>> &memoryTempPerTile,
														std::map<uint32_t, std::vector<double>> &vrTempPerTile,
														std::map<uint32_t, std::vector<double>> &vrTempPerSensor,
														std::map<uint32_t, uint32_t> &vrSensorTileIds,
														std::map<uint32_t, std::vector<double>> &compositeTempPerTile);
	static ze_result_t collectFanMetrics(fan *fanHandler,
										 std::map<uint32_t, std::vector<double>> &fanSpeedPercentSamplesPerFan);
	static ze_result_t
	collectMemoryMetricsPerTile(memory *memoryHandler, bool isIGPU, TileMemoryBandwidthSnapshot &baseline,
								std::map<uint32_t, std::vector<double>> &memoryReadKBpsPerTile,
								std::map<uint32_t, std::vector<double>> &memoryWriteKBpsPerTile,
								std::map<uint32_t, std::vector<double>> &memoryBandwidthPercentPerTile,
								std::map<uint32_t, std::vector<double>> &memoryUsedMiBPerTile,
								std::map<uint32_t, std::vector<double>> &memoryUtilPercentPerTile);
	static ze_result_t collectPcieMetrics(pci *pciHandler, zes_device_handle_t device, PcieBandwidthSnapshot &baseline,
										  std::vector<double> &pcieReadKBpsSamples,
										  std::vector<double> &pcieWriteKBpsSamples);
	static ze_result_t collectEngineUtilPerTile(enginegroup *engineGroup, zes_engine_group_t engineType,
												TileEngineSnapshot &baseline,
												std::map<uint32_t, std::vector<double>> &utilPerTile);
	static ze_result_t collectGpuUtilPerTile(enginegroup *engineGroup, std::vector<EngineActivitySample> &baseline,
											 std::map<uint32_t, std::vector<double>> &utilPerTile);
	static ze_result_t collectEuMetricsPerTile(metric *metricHandler, ze_device_handle_t device,
											   ze_driver_handle_t driver, EuArrayMetrics &euMetrics);
	static ze_result_t collectDeviceStats(devInfo *device, size_t sampleCount, std::chrono::milliseconds sampleInterval,
										  DeviceMetrics &metrics, nlohmann::ordered_json &deviceJson, bool collectRas,
										  bool collectEuMetrics);
	static ze_result_t listOfflinePages(devInfo *device, nlohmann::ordered_json &deviceJson);
	static FdinfoUtilWindow collectProcessUtils(devInfo *device, const std::vector<fdinfo::ProcessSnapshot> &fdBefore,
												DeviceMetrics &metrics);
};

using statsSubCmdFunc = ze_result_t (cmdStats::*)(devInfo *d);

struct statsCmdStruct
{
	statsSubCmdFunc func{nullptr};
	bool enabled{false};
	std::string val{};
	Privilege required{Privilege::NONE}; ///< What the option needs; see planFromOptions()
	DriverMode driver{DriverMode::None}; ///< Driver mode the option needs beyond the plan's
};

#endif
