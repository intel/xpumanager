/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_stats.h"
#include "absent.h"
#include <temperature_ext.h>
#include "debug.h"
#include <CLI/CLI.hpp>
#include <sysprocess.h>
#include "memory.h"
#include "fan.h"
#include "metric.h"
#include "pci.h"
#include "printer.h"
#include "os.h"
#include "proc_fdinfo.h"
#include "metrics_registry.h"
#include <assert.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <functional>
#include <future>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <string_view>
#include "utility/compat/format.h"
#include <thread>
#include "utility/watchdog/watchdog.h"

/**
 * @brief Structure pairing an experimental RAS error category enum with its display name
 *
 * This structure maintains the mapping between Level Zero experimental RAS error
 * category enums (zes_ras_error_category_exp_t) and their human-readable string
 * representations, matching the categories reported by zello_sysman.
 */
struct RasCategoryInfo
{
	zes_ras_error_category_exp_t category;
	const char *name;
};

/**
 * @brief Global list of all experimental RAS error categories with their display names
 *
 * This vector defines the experimental RAS error categories reported by the
 * Level Zero experimental RAS API (zesRasGetSupportedCategoriesExp /
 * zesRasGetStateExp2), pairing each enum value with its user-friendly name.
 * The set mirrors what zello_sysman prints: the standard categories (Reset,
 * Programming, Driver, Compute, Non-Compute, Cache, Display, Memory, Scale,
 * L3 Fabric) plus the Intel experimental categories (PCIe, Fabric, SOC Internal).
 * This is the definitive ordered list used to render the stats table so that
 * xpu-smi output matches sysman.
 */
static const std::vector<RasCategoryInfo> RAS_CATEGORIES = {
	{ZES_RAS_ERROR_CATEGORY_EXP_RESET, "Reset"},
	{ZES_RAS_ERROR_CATEGORY_EXP_PROGRAMMING_ERRORS, "Programming Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_DRIVER_ERRORS, "Driver Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_COMPUTE_ERRORS, "Compute Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_NON_COMPUTE_ERRORS, "Non-Compute Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, "Cache Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_DISPLAY_ERRORS, "Display Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_MEMORY_ERRORS, "Memory Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_SCALE_ERRORS, "Scale Errors"},
	{ZES_RAS_ERROR_CATEGORY_EXP_L3FABRIC_ERRORS, "L3 Fabric Errors"},
	// Intel experimental RAS categories (zes_intel_ras_error_category_exp_t in
	// hal/core/extensions/zes_intel_gpu_sysman.h). These extend the standard
	// zes_ras_error_category_exp_t enum and are reported by the driver through the
	// same category field, so they are matched here by their literal values. The
	// extension header is not visible to this layer, hence the explicit casts.
	{static_cast<zes_ras_error_category_exp_t>(10), "PCIe Errors"},			// PCIE_ERRORS
	{static_cast<zes_ras_error_category_exp_t>(11), "Fabric Errors"},		// FABRIC_ERRORS
	{static_cast<zes_ras_error_category_exp_t>(12), "SOC Internal Errors"}, // SOC_INTERNAL_ERRORS
};

/**
 * @brief Resolve an experimental RAS category enum to its display name
 *
 * RAS_CATEGORIES covers every category defined by zes_ras_error_category_exp_t.
 * Returns nullptr for an unrecognized category (e.g. a newer category not yet in
 * the list); callers must guard against a null name.
 *
 * @param [in] category The experimental RAS error category enum value
 * @return const char* The display name for the category, or nullptr if unknown
 */
static const char *rasExpCategoryName(zes_ras_error_category_exp_t category)
{
	for (const auto &info : RAS_CATEGORIES) {
		if (info.category == category) {
			return info.name;
		}
	}
	return nullptr;
}

/**
 * @brief Conversion factor from microjoules to joules
 *
 * Energy values from the HAL power API are returned in microjoules (µJ).
 * This constant converts microjoules to joules for user-friendly display.
 */
static constexpr double MICROJOULES_TO_JOULES = 1000000.0;

/**
 * @brief Conversion factor from microseconds to seconds
 *
 * Timestamp values from the HAL APIs are returned in microseconds (µs).
 * This constant converts microseconds to seconds for rate calculations.
 */
static constexpr double MICROSECONDS_PER_SECOND = 1000000.0;

/**
 * @brief Converts a device health status to display text.
 *
 * @param[in] status Device health status returned by the Sysman device health API.
 * @return Health status text, or "N/A" for an unrecognized status.
 */
static const char *healthStatusToString(zes_device_health_status_ext_t status)
{
	switch (status) {
	case ZES_DEVICE_HEALTH_STATUS_EXT_OK:
		return "OK";
	case ZES_DEVICE_HEALTH_STATUS_EXT_WARNING:
		return "Warning";
	case ZES_DEVICE_HEALTH_STATUS_EXT_CRITICAL:
		return "Critical";
	case ZES_DEVICE_HEALTH_STATUS_EXT_FAILED:
		return "Failed";
	default:
		return "N/A";
	}
}

/**
 * @brief Safely get a nested JSON object by path
 *
 * This helper function navigates through nested JSON objects using a vector
 * of keys, providing better compatibility across different nlohmann_json
 * library versions than json_pointer.
 *
 * @param [in] json The root JSON object
 * @param [in] keys Vector of keys representing the path (e.g., {"power", "gpu_power_w"})
 * @return const nlohmann::ordered_json* Pointer to the nested object, or nullptr if not found
 */
static const nlohmann::ordered_json *getNestedJson(const nlohmann::ordered_json &json,
												   const std::vector<std::string> &keys)
{
	const nlohmann::ordered_json *current = &json;
	for (const auto &key : keys) {
		if (!current->is_object() || !current->contains(key)) {
			return nullptr;
		}
		current = &(*current)[key];
	}
	return current;
}

/**
 * @brief Conversion factor from bytes to kilobytes
 *
 * Memory bandwidth values are converted to kB/s for display.
 */
static constexpr double BYTES_PER_KB = 1024.0;

/**
 * @brief Conversion factor from bytes to mebibytes (MiB)
 *
 * Memory size values are converted to MiB for display.
 */
static constexpr double BYTES_PER_MIB = 1024.0 * 1024.0;

/**
 * @brief Format a time point as ISO 8601 timestamp string with millisecond precision
 *
 * This function converts a std::chrono::system_clock::time_point to an ISO 8601
 * formatted timestamp string in UTC with millisecond precision.
 *
 * @param [in] timePoint The time point to format
 * @return std::string ISO 8601 formatted timestamp string in UTC (e.g., "2025-11-13T10:30:45.123Z")
 */
std::string cmdStats::formatIso8601Timestamp(const std::chrono::system_clock::time_point &timePoint)
{
	TRACING();
	return xpum::compat::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::floor<std::chrono::milliseconds>(timePoint));
}

/**
 * @brief Compute delta between two monotonic 64-bit counters, handling wrap-around
 *
 * Level Zero sysman counters (bandwidth, energy, engine activity, timestamps) are
 * monotonically increasing uint64_t values that may wrap. This helper computes the
 * correct delta regardless of whether the counter has wrapped.
 *
 * @param [in] current Current counter value
 * @param [in] baseline Previous counter value
 * @return Delta accounting for possible wrap-around
 */
static uint64_t deltaWithWrap(uint64_t current, uint64_t baseline)
{
	if (current >= baseline) {
		return current - baseline;
	}
	// Counter wrapped around
	return (UINT64_MAX - baseline) + current + 1;
}

/**
 * @brief Compute engine utilization percentage from two snapshots
 *
 * This function calculates the utilization percentage by comparing the active time
 * and total elapsed time between two engine activity snapshots. It computes the
 * ratio of (delta active time) / (delta timestamp) * 100, clamping the result
 * to the range [0.0, 100.0]. Returns NaN if snapshots are invalid or deltaTime is zero.
 * Handles counter/timestamp wrap-around per Level Zero spec.
 *
 * @param [in] start The starting engine snapshot
 * @param [in] end The ending engine snapshot
 * @return double Utilization percentage (0.0-100.0) or NaN if invalid
 */
double cmdStats::computeUtilPercent(const EngineSnapshot &start, const EngineSnapshot &end)
{
	TRACING();
	if (!start.valid || !end.valid) {
		return std::numeric_limits<double>::quiet_NaN();
	}

	uint64_t deltaActive = deltaWithWrap(end.activeTime, start.activeTime);
	uint64_t deltaTime = deltaWithWrap(end.timestamp, start.timestamp);

	if (deltaTime == 0) {
		return std::numeric_limits<double>::quiet_NaN();
	}

	double util = (static_cast<double>(deltaActive) / static_cast<double>(deltaTime)) * 100.0;
	return std::clamp(util, 0.0, 100.0);
}

/**
 * @brief Compute summary statistics from sample vector
 *
 * This function processes a vector of samples and calculates summary statistics
 * including minimum, maximum, average, and current (most recent) values. It filters
 * out NaN values before computing statistics. If no valid samples exist, returns
 * a stats structure with valid=false. The 'current' value is set to the last valid
 * sample in the vector.
 *
 * @param [in] samples Vector of sample values to compute statistics from
 * @return SummaryStats Structure containing min, max, avg, and current values
 */
SummaryStats cmdStats::computeSummaryStats(const std::vector<double> &samples)
{
	TRACING();
	SummaryStats stats;

	if (samples.empty()) {
		return stats;
	}

	std::vector<double> validSamples;
	validSamples.reserve(samples.size());
	for (auto v : samples) {
		if (!std::isnan(v)) {
			validSamples.push_back(v);
		}
	}

	if (validSamples.empty()) {
		return stats;
	}

	stats.valid = true;
	stats.current = validSamples.back();
	stats.min = *std::min_element(validSamples.begin(), validSamples.end());
	stats.max = *std::max_element(validSamples.begin(), validSamples.end());
	stats.avg =
		std::accumulate(validSamples.begin(), validSamples.end(), 0.0) / static_cast<double>(validSamples.size());

	return stats;
}

/**
 * @brief Collect RAS (Reliability, Availability, Serviceability) error counters
 *
 * This function queries the HAL RAS layer via the experimental RAS API
 * (getErrorsPerTileRasExp) and folds the returned per-type, per-tile error states
 * into DeviceMetrics::rasCounters, keyed by experimental error category
 * (Reset, Programming, Driver, Compute, Non-Compute, Cache, Display, Memory,
 * Scale, L3 Fabric, plus the Intel PCIe/Fabric/SOC Internal categories).
 * Correctable and uncorrectable counts are split by the RAS error set type so
 * the output matches zello_sysman.
 *
 * @param [in] device The device to collect RAS counters from
 * @param [out] metrics Output structure to store RAS counter data
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful, or if the device has no RAS
 *         support, in which case no counters are added
 */
ze_result_t cmdStats::collectRasCounters(devInfo *device, DeviceMetrics &metrics)
{
	TRACING();
	if (device == nullptr || device->dev == nullptr) {
		ERR("Invalid device reference.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto *rasHandler = reinterpret_cast<::ras *>(device->dev->getRAS());
	if (rasHandler == nullptr) {
		DBG("RAS handler not available for device {}.\n", device->index);
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	DBG("Using RAS Experimental extension for error collection.\n");
	std::map<zes_ras_error_type_t, std::vector<ras_state_exp_t>> rasErrStates;
	ze_result_t result = rasHandler->getErrorsPerTileRasExp(rasErrStates);
	if (result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
		// The HAL answers this for a device without RAS error sets, or when the experimental RAS API
		// is unsupported, and has already logged why.
		DBG("RAS error state not supported for device {}.\n", device->index);
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to collect experimental RAS error state: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// Fold the per-type/per-tile experimental RAS states into rasCounters keyed by
	// experimental category. The correctable/uncorrectable split comes from the
	// zes_ras_error_type_t of the enumerated RAS error set (matching zello_sysman).
	for (const auto &[errorType, states] : rasErrStates) {
		const bool correctable = (errorType == ZES_RAS_ERROR_TYPE_CORRECTABLE);
		for (const auto &state : states) {
			RasCounter &counter = metrics.rasCounters[state.category];
			counter.valid = true;
			counter.categoryName = rasExpCategoryName(state.category);

			if (correctable) {
				counter.correctablePerTile[state.tileId] += state.errorCount;
				counter.correctableTotal += state.errorCount;
			} else {
				counter.uncorrectablePerTile[state.tileId] += state.errorCount;
				counter.uncorrectableTotal += state.errorCount;
			}
		}
	}

	for (auto &[category, counter] : metrics.rasCounters) {
		counter.total = counter.correctableTotal + counter.uncorrectableTotal;
		DBG("RAS Category {}: correctable={}, uncorrectable={}, total={}\n",
			counter.categoryName != nullptr ? counter.categoryName : "Unknown", counter.correctableTotal,
			counter.uncorrectableTotal, counter.total);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect power metrics sample per tile
 *
 * This function captures power samples by querying the power HAL layer for each tile
 * and calculating instantaneous power from energy counter deltas. Power is calculated
 * as deltaEnergy (µJ) / deltaTime (µs), which directly produces watts (W).
 *
 * @param [in] powerHandler The HAL power instance
 * @param [in,out] baseline The baseline power snapshot per tile (updated with current reading)
 * @param [out] powerSamplesPerTile Map of tile_id -> vector of power samples in watts
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectPowerMetricsPerTile(power *powerHandler, TilePowerSnapshot &baseline,
												 std::map<uint32_t, std::vector<double>> &powerSamplesPerTile)
{
	TRACING();
	if (powerHandler == nullptr) {
		DBG("Power handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileEnergy;
	ze_result_t result = powerHandler->getEnergyPerTile(tileEnergy);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get per-tile power energy: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return ZE_RESULT_SUCCESS; // Not fatal, device may not support power monitoring
	}

	for (const auto &[tileId, energyData] : tileEnergy) {
		uint64_t energy = energyData.first;
		uint64_t timestamp = energyData.second;

		if (baseline.valid && baseline.energy.count(tileId) > 0 && baseline.timestamp.count(tileId) > 0) {
			uint64_t baseEnergy = baseline.energy[tileId];
			uint64_t baseTimestamp = baseline.timestamp[tileId];

			uint64_t deltaEnergy = deltaWithWrap(energy, baseEnergy);
			uint64_t deltaTime = deltaWithWrap(timestamp, baseTimestamp);

			if (deltaTime > 0) {
				double powerWatts = static_cast<double>(deltaEnergy) / static_cast<double>(deltaTime);
				powerSamplesPerTile[tileId].push_back(powerWatts);

				DBG("Tile {} power sample: {:.2f} W (deltaEnergy={} µJ, deltaTime={} µs)\n", tileId, powerWatts,
					deltaEnergy, deltaTime);
			}
		}

		baseline.energy[tileId] = energy;
		baseline.timestamp[tileId] = timestamp;
	}

	baseline.valid = !tileEnergy.empty();

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect GPU, media, and memory frequency and voltage metrics per tile
 *
 * This function captures current frequency readings for GPU compute, media engine,
 * and memory domains per tile, as well as current memory voltage. Frequencies are
 * sampled from the HAL frequency layer and stored in MHz; voltage is stored in V.
 *
 * @param [in] frequencyHandler The HAL frequency instance
 * @param [out] gpuFreqSamplesPerTile Map of tile_id -> vector of GPU frequency samples in MHz
 * @param [out] mediaFreqSamplesPerTile Map of tile_id -> vector of media frequency samples in MHz
 * @param [out] memoryFreqSamplesPerTile Map of tile_id -> vector of memory frequency samples in MHz
 * @param [out] memoryVoltageSamplesPerTile Map of tile_id -> vector of memory voltage samples in V
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t
cmdStats::collectFrequencyMetricsPerTile(frequency *frequencyHandler,
										 std::map<uint32_t, std::vector<double>> &gpuFreqSamplesPerTile,
										 std::map<uint32_t, std::vector<double>> &mediaFreqSamplesPerTile,
										 std::map<uint32_t, std::vector<double>> &memoryFreqSamplesPerTile,
										 std::map<uint32_t, std::vector<double>> &memoryVoltageSamplesPerTile)
{
	TRACING();
	if (frequencyHandler == nullptr) {
		DBG("Frequency handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	// Level Zero marks an unknown frequency with a negative value. 0 is a real reading: the
	// actual clock of a GT that is idle in C6, so it is kept rather than shown as N/A.
	std::map<uint32_t, double> gpuTileFreqs;
	ze_result_t result = frequencyHandler->getCurFreqPerTile(ZES_FREQ_DOMAIN_GPU, gpuTileFreqs);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &[tileId, freq] : gpuTileFreqs) {
			if (freq >= 0.0) {
				gpuFreqSamplesPerTile[tileId].push_back(freq);
				DBG("Tile {} GPU frequency sample: {:.2f} MHz\n", tileId, freq);
			}
		}
	}

	std::map<uint32_t, double> mediaTileFreqs;
	result = frequencyHandler->getCurFreqPerTile(ZES_FREQ_DOMAIN_MEDIA, mediaTileFreqs);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &[tileId, freq] : mediaTileFreqs) {
			if (freq >= 0.0) {
				mediaFreqSamplesPerTile[tileId].push_back(freq);
				DBG("Tile {} Media frequency sample: {:.2f} MHz\n", tileId, freq);
			}
		}
	}

	std::map<uint32_t, double> memoryTileFreqs;
	result = frequencyHandler->getCurFreqPerTile(ZES_FREQ_DOMAIN_MEMORY, memoryTileFreqs);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &[tileId, freq] : memoryTileFreqs) {
			if (freq >= 0.0) {
				memoryFreqSamplesPerTile[tileId].push_back(freq);
				DBG("Tile {} Memory frequency sample: {:.2f} MHz\n", tileId, freq);
			}
		}
	}

	std::map<uint32_t, double> memoryTileVoltages;
	result = frequencyHandler->getCurVoltagePerTile(ZES_FREQ_DOMAIN_MEMORY, memoryTileVoltages);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &[tileId, voltage] : memoryTileVoltages) {
			if (voltage >= 0.0) {
				memoryVoltageSamplesPerTile[tileId].push_back(voltage);
				DBG("Tile {} Memory voltage sample: {:.4f} V\n", tileId, voltage);
			}
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect GPU core, memory, voltage regulator, and composite temperature metrics per tile
 *
 * This function captures current temperature readings for GPU core,
 * memory, voltage regulator, and composite sensors per tile. Temperatures are sampled from the HAL temperature
 * layer and stored in Celsius for summary statistics computation.
 *
 * @param [in] tempHandler The HAL temperature instance
 * @param [out] gpuCoreTempPerTile Map of tile_id -> vector of GPU core temp samples in Celsius
 * @param [out] memoryTempPerTile Map of tile_id -> vector of memory temp samples in Celsius
 * @param [out] vrTempPerTile Map of tile_id -> vector of VR temp samples (max across the tile's VR sensors)
 * @param [out] vrTempPerSensor Map of sensor_index -> vector of individual VR sensor temp samples in Celsius
 * @param [out] vrSensorTileIds Map of sensor_index -> tile_id
 * @param [out] compositeTempPerTile Map of tile_id -> vector of composite temp samples in Celsius
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectTemperatureMetricsPerTile(temperature *tempHandler,
													   std::map<uint32_t, std::vector<double>> &gpuCoreTempPerTile,
													   std::map<uint32_t, std::vector<double>> &memoryTempPerTile,
													   std::map<uint32_t, std::vector<double>> &vrTempPerTile,
													   std::map<uint32_t, std::vector<double>> &vrTempPerSensor,
													   std::map<uint32_t, uint32_t> &vrSensorTileIds,
													   std::map<uint32_t, std::vector<double>> &compositeTempPerTile)
{
	TRACING();
	if (tempHandler == nullptr) {
		DBG("Temperature handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	std::vector<TemperatureSensorReading> gpuTileTemps;
	ze_result_t result = tempHandler->getTempReadingsPerTile(ZES_TEMP_SENSORS_GPU, gpuTileTemps);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &reading : gpuTileTemps) {
			gpuCoreTempPerTile[reading.tileId].push_back(reading.value);
			DBG("Sensor {} tile {} GPU core temperature sample: {:.2f} C\n", reading.sensorIndex, reading.tileId,
				reading.value);
		}
	}

	std::vector<TemperatureSensorReading> memoryTileTemps;
	result = tempHandler->getTempReadingsPerTile(ZES_TEMP_SENSORS_MEMORY, memoryTileTemps);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &reading : memoryTileTemps) {
			memoryTempPerTile[reading.tileId].push_back(reading.value);
			DBG("Sensor {} tile {} memory temperature sample: {:.2f} C\n", reading.sensorIndex, reading.tileId,
				reading.value);
		}
	}

	// Tile-level VR temperature: the VOLTAGE_REGULATOR sensor reports the maximum across the
	// tile's VR sensors. A pre-v1.19 driver may report several of them on one tile; the tile
	// value is then the maximum of those readings, which keeps the meaning of the field.
	std::vector<TemperatureSensorReading> vrMaxTemps;
	result = tempHandler->getTempReadingsPerTile(ZES_TEMP_SENSORS_VOLTAGE_REGULATOR, vrMaxTemps);
	if (result == ZE_RESULT_SUCCESS) {
		std::map<uint32_t, double> tileMax;
		std::map<uint32_t, size_t> sensorsOnTile;
		for (const auto &reading : vrMaxTemps) {
			auto [it, inserted] = tileMax.emplace(reading.tileId, reading.value);
			if (!inserted) {
				it->second = std::max(it->second, reading.value);
			}
			++sensorsOnTile[reading.tileId];
			DBG("Sensor {} tile {} voltage regulator temperature sample: {:.2f} C\n", reading.sensorIndex,
				reading.tileId, reading.value);
		}
		for (const auto &[tileId, temp] : tileMax) {
			vrTempPerTile[tileId].push_back(temp);
		}
		// Several VOLTAGE_REGULATOR sensors on one tile are individual sensors: show each of them.
		for (const auto &reading : vrMaxTemps) {
			if (sensorsOnTile[reading.tileId] > 1) {
				vrTempPerSensor[reading.sensorIndex].push_back(reading.value);
				vrSensorTileIds[reading.sensorIndex] = reading.tileId;
			}
		}
	}

	// Individual VR sensors (Level Zero spec v1.19+).
	std::vector<TemperatureSensorReading> vrSingleTemps;
	result = tempHandler->getTempReadingsPerTile(XPUM_TEMP_SENSORS_VOLTAGE_REGULATOR_SINGLE, vrSingleTemps);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &reading : vrSingleTemps) {
			vrTempPerSensor[reading.sensorIndex].push_back(reading.value);
			vrSensorTileIds[reading.sensorIndex] = reading.tileId;
			DBG("Sensor {} tile {} single voltage regulator temperature sample: {:.2f} C\n", reading.sensorIndex,
				reading.tileId, reading.value);
		}
	}

	std::vector<TemperatureSensorReading> compositeTileTemps;
	result = tempHandler->getTempReadingsPerTile(ZES_TEMP_SENSORS_COMPOSITE, compositeTileTemps);
	if (result == ZE_RESULT_SUCCESS) {
		for (const auto &reading : compositeTileTemps) {
			compositeTempPerTile[reading.tileId].push_back(reading.value);
			DBG("Sensor {} tile {} composite temperature sample: {:.2f} C\n", reading.sensorIndex, reading.tileId,
				reading.value);
		}
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect fan speed metrics per fan ID in percentage
 *
 * This function captures fan speed samples by querying the fan HAL layer
 * for both percentage and RPM values. Samples are collected for monitoring
 * thermal management system behavior over time.
 *
 * @param [in] fanHandler The HAL fan instance
 * @param [out] fanSpeedPercentSamplesPerFan Map of fan_id -> fan speed percentage samples (0-100)
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectFanMetrics(fan *fanHandler,
										std::map<uint32_t, std::vector<double>> &fanSpeedPercentSamplesPerFan)
{
	TRACING();
	if (fanHandler == nullptr) {
		DBG("Fan handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	uint32_t fanCount = 0;
	ze_result_t result = fanHandler->getFanCount(fanCount);
	if (result != ZE_RESULT_SUCCESS || fanCount == 0) {
		return ZE_RESULT_SUCCESS;
	}

	for (uint32_t fanId = 0; fanId < fanCount; ++fanId) {
		int32_t fanPct = 0;
		result = fanHandler->getSpeedPercentById(fanId, fanPct);
		if (result == ZE_RESULT_SUCCESS && fanPct >= 0) {
			fanSpeedPercentSamplesPerFan[fanId].push_back(static_cast<double>(fanPct));
			DBG("Fan {} speed percentage sample: {:.1f}%\n", fanId, static_cast<double>(fanPct));
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Calculate throughput in kB/s from byte counter delta and time delta
 *
 * Helper function to compute throughput rate from counter deltas. Handles division
 * by zero by returning 0.0.
 *
 * @param [in] deltaBytes Number of bytes transferred
 * @param [in] deltaTimeMicros Time elapsed in microseconds
 * @return Throughput in kB/s, or 0.0 if deltaTimeMicros is zero
 */
static double calculateThroughputKBps(uint64_t deltaBytes, uint64_t deltaTimeMicros)
{
	if (deltaTimeMicros == 0) {
		return 0.0;
	}
	return static_cast<double>(deltaBytes) * MICROSECONDS_PER_SECOND /
		   (static_cast<double>(deltaTimeMicros) * BYTES_PER_KB);
}

/**
 * @brief Generate tile key string for JSON output
 *
 * Creates a standardized tile key in the format "tile_N" for use in JSON structures.
 *
 * @param [in] tileId The tile identifier
 * @return String in format "tile_N"
 */
static std::string makeTileKey(uint32_t tileId) { return xpum::compat::format("tile_{}", tileId); }

/**
 * @brief Collect memory bandwidth and usage metrics per tile
 *
 * This function captures current memory bandwidth counters and memory usage state
 * for each tile. Bandwidth throughput (read/write kB/s) and bandwidth utilization %
 * are calculated from counter deltas between the baseline and current samples.
 * Memory used (MiB) and utilization % are directly sampled.
 *
 * @param [in] memoryHandler The HAL memory instance
 * @param [in] isIGPU True if the device is an integrated GPU
 * @param [in,out] baseline Previous sample snapshot; updated with current values on each call
 * @param [out] memoryReadKBpsPerTile Map of tile_id -> vector of read throughput samples in kB/s
 * @param [out] memoryWriteKBpsPerTile Map of tile_id -> vector of write throughput samples in kB/s
 * @param [out] memoryBandwidthPercentPerTile Map of tile_id -> vector of bandwidth utilization samples %
 * @param [out] memoryUsedMiBPerTile Map of tile_id -> vector of used memory samples in MiB
 * @param [out] memoryUtilPercentPerTile Map of tile_id -> vector of memory utilization samples %
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t
cmdStats::collectMemoryMetricsPerTile(memory *memoryHandler, bool isIGPU, TileMemoryBandwidthSnapshot &baseline,
									  std::map<uint32_t, std::vector<double>> &memoryReadKBpsPerTile,
									  std::map<uint32_t, std::vector<double>> &memoryWriteKBpsPerTile,
									  std::map<uint32_t, std::vector<double>> &memoryBandwidthPercentPerTile,
									  std::map<uint32_t, std::vector<double>> &memoryUsedMiBPerTile,
									  std::map<uint32_t, std::vector<double>> &memoryUtilPercentPerTile)
{
	TRACING();
	if (memoryHandler == nullptr) {
		DBG("Memory handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	std::map<uint32_t, MemoryBandwidthData> tileBandwidth;
	ze_result_t result = memoryHandler->getMemoryBandwidthPerTile(tileBandwidth);
	if (result == ZE_RESULT_SUCCESS && !tileBandwidth.empty()) {
		for (const auto &[tileId, data] : tileBandwidth) {
			if (baseline.valid && baseline.timestamp.find(tileId) != baseline.timestamp.end()) {
				uint64_t deltaTime = deltaWithWrap(data.timestamp, baseline.timestamp[tileId]);

				if (deltaTime > 0) {
					uint64_t deltaRead = deltaWithWrap(data.readCounter, baseline.readCounter[tileId]);
					uint64_t deltaWrite = deltaWithWrap(data.writeCounter, baseline.writeCounter[tileId]);

					double readKBps = calculateThroughputKBps(deltaRead, deltaTime);
					double writeKBps = calculateThroughputKBps(deltaWrite, deltaTime);

					memoryReadKBpsPerTile[tileId].push_back(readKBps);
					memoryWriteKBpsPerTile[tileId].push_back(writeKBps);
					DBG("Tile {} memory read: {:.2f} kB/s, write: {:.2f} kB/s\n", tileId, readKBps, writeKBps);

					if (data.maxBandwidth > 0) {
						double bytesPerSec = (static_cast<double>(deltaRead) + static_cast<double>(deltaWrite)) *
											 MICROSECONDS_PER_SECOND / static_cast<double>(deltaTime);
						double bandwidthPercent = (bytesPerSec / static_cast<double>(data.maxBandwidth)) * 100.0;

						if (bandwidthPercent > 100.0) {
							INFO("Tile {} memory bandwidth {:.2f}% exceeds 100% (bytes/sec: {:.0f}, max: {}) - "
								 "possible counter overflow or measurement error, capping to 100%\n",
								 tileId, bandwidthPercent, bytesPerSec, data.maxBandwidth);
							bandwidthPercent = 100.0;
						}
						memoryBandwidthPercentPerTile[tileId].push_back(bandwidthPercent);
						DBG("Tile {} memory bandwidth: {:.2f}%\n", tileId, bandwidthPercent);
					} else {
						// The driver may report maxBandwidth == 0; with no peak to divide by,
						// report 0% rather than N/A.
						memoryBandwidthPercentPerTile[tileId].push_back(0.0);
						DBG("Tile {} memory bandwidth: maxBandwidth is 0, reporting 0%\n", tileId);
					}
				}
			}

			baseline.readCounter[tileId] = data.readCounter;
			baseline.writeCounter[tileId] = data.writeCounter;
			baseline.maxBandwidth[tileId] = data.maxBandwidth;
			baseline.timestamp[tileId] = data.timestamp;
		}
		baseline.valid = true;
	}

	std::map<uint32_t, MemoryUsageData> tileUsage;
	result = memoryHandler->getMemoryUsagePerTile(tileUsage);
	if (result == ZE_RESULT_SUCCESS && !tileUsage.empty()) {
		for (const auto &[tileId, usage] : tileUsage) {
			double usedMiB = static_cast<double>(usage.usedBytes) / BYTES_PER_MIB;
			memoryUsedMiBPerTile[tileId].push_back(usedMiB);
			memoryUtilPercentPerTile[tileId].push_back(usage.utilizationPercent);
			DBG("Tile {} memory used: {:.2f} MiB, utilization: {:.2f}%\n", tileId, usedMiB, usage.utilizationPercent);
		}
	} else if (isIGPU && result == ZE_RESULT_SUCCESS) {
		// getMemoryUsagePerTile only reports ZES_MEM_LOC_DEVICE modules, so it comes back
		// empty (not an error) on iGPUs whose memory is reported as ZES_MEM_LOC_SYSTEM.
		// Fall back to the system-memory equivalent, which reports the same per-tile data
		// but aggregates ZES_MEM_LOC_SYSTEM modules instead.
		std::map<uint32_t, MemoryUsageData> tileUsageSystem;
		if (memoryHandler->getSystemMemoryUsage(tileUsageSystem) == ZE_RESULT_SUCCESS) {
			for (const auto &[tileId, usage] : tileUsageSystem) {
				double usedMiB = static_cast<double>(usage.usedBytes) / BYTES_PER_MIB;
				memoryUsedMiBPerTile[tileId].push_back(usedMiB);
				memoryUtilPercentPerTile[tileId].push_back(usage.utilizationPercent);
				DBG("Tile {} memory used (fallback): {:.2f} MiB, utilization: {:.2f}%\n", tileId, usedMiB,
					usage.utilizationPercent);
			}
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect PCIe read/write throughput metrics
 *
 * This function captures PCIe bandwidth counters and calculates throughput (kB/s)
 * from counter deltas between the baseline and current samples. Per the Level Zero
 * specification, rxCounter represents bytes received and txCounter represents bytes
 * transmitted - these are separate directional counters (sum of all lanes).
 *
 * @param [in] pciHandler The HAL pci instance
 * @param [in] device The device handle for getting PCI stats
 * @param [in,out] baseline Previous sample snapshot; updated with current values on each call
 * @param [out] pcieReadKBpsSamples Vector of PCIe read throughput samples in kB/s
 * @param [out] pcieWriteKBpsSamples Vector of PCIe write throughput samples in kB/s
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectPcieMetrics(pci *pciHandler, zes_device_handle_t device, PcieBandwidthSnapshot &baseline,
										 std::vector<double> &pcieReadKBpsSamples,
										 std::vector<double> &pcieWriteKBpsSamples)
{
	TRACING();
	if (pciHandler == nullptr) {
		DBG("PCI handler not available.\n");
		return ZE_RESULT_SUCCESS; // Not an error, just not supported
	}

	zes_pci_stats_t pciStats = {};
	ze_result_t result = pciHandler->getStats(device, &pciStats);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get PCIe stats: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return ZE_RESULT_SUCCESS; // Not fatal, device may not support PCIe stats
	}

	if (baseline.valid) {
		uint64_t deltaTime = deltaWithWrap(pciStats.timestamp, baseline.timestamp);
		if (deltaTime == 0) {
			baseline.rxCounter = pciStats.rxCounter;
			baseline.txCounter = pciStats.txCounter;
			baseline.timestamp = pciStats.timestamp;
			return ZE_RESULT_SUCCESS;
		}

		uint64_t deltaRx = deltaWithWrap(pciStats.rxCounter, baseline.rxCounter);
		uint64_t deltaTx = deltaWithWrap(pciStats.txCounter, baseline.txCounter);

		double readKBps =
			static_cast<double>(deltaRx) * MICROSECONDS_PER_SECOND / (static_cast<double>(deltaTime) * BYTES_PER_KB);
		double writeKBps =
			static_cast<double>(deltaTx) * MICROSECONDS_PER_SECOND / (static_cast<double>(deltaTime) * BYTES_PER_KB);

		pcieReadKBpsSamples.push_back(readKBps);
		pcieWriteKBpsSamples.push_back(writeKBps);
		DBG("PCIe read: {:.2f} kB/s, write: {:.2f} kB/s\n", readKBps, writeKBps);
	}

	baseline.rxCounter = pciStats.rxCounter;
	baseline.txCounter = pciStats.txCounter;
	baseline.timestamp = pciStats.timestamp;
	baseline.valid = true;

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect per-tile engine utilization samples
 *
 * This function captures engine activity for a specific engine type aggregated by tile.
 * It calculates utilization percentage from the delta between baseline and current
 * activity counters: util% = (deltaActiveTime / deltaTimestamp) * 100.
 * Each tile gets a single aggregated utilization value representing all engines
 * of that type on that tile.
 *
 * @param [in] engineGroup The HAL enginegroup instance
 * @param [in] engineType The engine group type to query (e.g., ZES_ENGINE_GROUP_COMPUTE_ALL)
 * @param [in,out] baseline Previous sample snapshot per tile; updated with current values
 * @param [out] utilPerTile Map of tile_id -> vector of utilization samples %
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectEngineUtilPerTile(enginegroup *engineGroup, zes_engine_group_t engineType,
											   TileEngineSnapshot &baseline,
											   std::map<uint32_t, std::vector<double>> &utilPerTile)
{
	TRACING();
	if (engineGroup == nullptr) {
		DBG("Engine group handler not available.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileActivity;
	ze_result_t result = engineGroup->getEngineActivityPerTile(engineType, tileActivity);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	for (const auto &[tileId, activity] : tileActivity) {
		uint64_t activeTime = activity.first;
		uint64_t timestamp = activity.second;

		if (baseline.valid && baseline.activeTime.count(tileId) > 0 && baseline.timestamp.count(tileId) > 0) {
			uint64_t baseActiveTime = baseline.activeTime[tileId];
			uint64_t baseTimestamp = baseline.timestamp[tileId];

			uint64_t deltaActive = deltaWithWrap(activeTime, baseActiveTime);
			uint64_t deltaTime = deltaWithWrap(timestamp, baseTimestamp);

			if (deltaTime > 0) {
				double util = (static_cast<double>(deltaActive) / static_cast<double>(deltaTime)) * 100.0;
				util = std::clamp(util, 0.0, 100.0);
				utilPerTile[tileId].push_back(util);
				DBG("Engine type {} tile {} util: {:.2f}%\n", engineType, tileId, util);
			}
		}

		baseline.activeTime[tileId] = activeTime;
		baseline.timestamp[tileId] = timestamp;
	}

	baseline.valid = !tileActivity.empty();

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect per-tile GPU utilization samples
 *
 * Overall GPU utilization is the busyness of the busiest engine on each tile, which is
 * what identifies the engine bottlenecking a workload. ZES_ENGINE_GROUP_ALL is not used
 * for this: it averages the busyness of every engine on the device, so a workload
 * saturating one of nine engines would be reported as 11%.
 *
 * @param [in] engineGroup The HAL enginegroup instance
 * @param [in,out] baseline Previous engine activity snapshot; replaced with the current one
 * @param [out] utilPerTile Map of tile_id -> vector of utilization samples %
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectGpuUtilPerTile(enginegroup *engineGroup, std::vector<EngineActivitySample> &baseline,
											std::map<uint32_t, std::vector<double>> &utilPerTile)
{
	TRACING();
	if (engineGroup == nullptr) {
		DBG("Engine group handler not available.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::vector<EngineActivitySample> current;
	ze_result_t result = engineGroup->getAllEngineActivity(current);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	for (const auto &[tileId, util] : enginegroup::computeGpuUtilPerTile(baseline, current)) {
		utilPerTile[tileId].push_back(util);
		DBG("GPU util tile {}: {:.2f}%\n", tileId, util);
	}

	baseline = std::move(current);

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Collect one sample of device utilization from fdinfo, for a single-tile device
 *
 * Used where the platform does not allow the sysman engine counters
 * (@c sysmanEngineCountersAllowed). fdinfo is device-wide, so the figures are filed under
 * tile 0 and the caller only uses this on single-tile devices. Overall GPU utilization is
 * the busiest engine class, as on the sysman path.
 *
 * @param [in] device The device being sampled
 * @param [in,out] baseline Previous fdinfo snapshot; replaced with the current one
 * @param [in,out] metrics Receives one sample for each utilization fdinfo could compute
 */
static void collectFdinfoUtil(const devInfo *device, std::vector<fdinfo::ProcessSnapshot> &baseline,
							  DeviceMetrics &metrics)
{
	auto current = fdinfo::capture(devPciAddr(*device));
	const auto util = fdinfo::aggregateDeviceUtil(baseline, current);
	baseline = std::move(current);

	const auto push = [](std::map<uint32_t, std::vector<double>> &perTile, std::optional<float> value) {
		if (value) {
			perTile[0].push_back(static_cast<double>(*value));
		}
	};
	push(metrics.gpuUtilPerTile, metrics::busiestEngineClass(util.compute, util.render, util.media, util.copy));
	push(metrics.computeUtilPerTile, util.compute);
	push(metrics.renderUtilPerTile, util.render);
	push(metrics.mediaUtilPerTile, util.media);
	push(metrics.copyUtilPerTile, util.copy);
}

/**
 * @brief Collects EU Array metrics (Active/Stall/Idle) per tile using Level Zero metrics API
 *
 * This function uses the HAL metric class to collect Execution Unit utilization metrics
 * from the ComputeBasic metric group. The metrics represent:
 * - EU Active %: Time EUs spent actively executing instructions
 * - EU Stall %: Time EUs were stalled waiting for resources
 * - EU Idle %: Time EUs had no work to execute
 *
 * @param [in] metricHandler The HAL metric instance
 * @param [in] device Level Zero device handle for the GPU
 * @param [in] driver Level Zero driver handle
 * @param [out] euMetrics Output structure to store EU metrics samples per tile
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectEuMetricsPerTile(metric *metricHandler, ze_device_handle_t device,
											  ze_driver_handle_t driver, EuArrayMetrics &euMetrics)
{
	TRACING();
	// The metric streamer belongs to the compute runtime: without a compute handle there is none.
	if (device == nullptr) {
		return ZE_RESULT_ERROR_UNINITIALIZED;
	}
	if (metricHandler == nullptr || driver == nullptr) {
		DBG("Metric handler or driver not available.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::vector<EuMetricsData> metricsData;
	ze_result_t result = metricHandler->getEuActiveStallIdle(device, driver, metricsData);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to collect EU metrics: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	if (metricsData.empty()) {
		DBG("No EU metrics data returned.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	for (const auto &data : metricsData) {
		// Determine tile ID: UINT32_MAX means root device (single tile), otherwise use subdeviceId
		uint32_t tileId = (data.subdeviceId == UINT32_MAX) ? 0 : data.subdeviceId;

		// Convert raw metric value to percentage (0-100)
		double scaleFactor = static_cast<double>(data.scaleFactor);
		double activePercent = static_cast<double>(data.euActive) / scaleFactor;
		double stallPercent = static_cast<double>(data.euStall) / scaleFactor;
		double idlePercent = static_cast<double>(data.euIdle) / scaleFactor;

		activePercent = std::clamp(activePercent, 0.0, 100.0);
		stallPercent = std::clamp(stallPercent, 0.0, 100.0);
		idlePercent = std::clamp(idlePercent, 0.0, 100.0);

		euMetrics.activePerTile[tileId].push_back(activePercent);
		euMetrics.stallPerTile[tileId].push_back(stallPercent);
		euMetrics.idlePerTile[tileId].push_back(idlePercent);

		DBG("EU metrics tile {}: Active={:.2f}%, Stall={:.2f}%, Idle={:.2f}%\n", tileId, activePercent, stallPercent,
			idlePercent);
	}

	euMetrics.valid = true;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Enumerate and initialize trackers for all engines of a specific type
 *
 * This function queries the HAL layer to determine how many engine instances exist
 * for the specified engine type, then creates and initializes an EngineInstanceTracker
 * for each one. The trackers vector is cleared first, then populated with one tracker
 * per engine instance, with each tracker's engineIndex field set sequentially (0, 1, 2...).
 * This prepares the tracking infrastructure for collecting utilization samples.
 *
 * @param [in] eng The HAL enginegroup instance
 * @param [in] engineType The engine group type to filter by (e.g., ZES_ENGINE_GROUP_COMPUTE_SINGLE)
 * @param [out] trackers Output vector of engine trackers, one per engine instance
 * @return ze_result_t ZE_RESULT_SUCCESS if enumeration successful
 */
ze_result_t cmdStats::enumerateEnginesByType(enginegroup *engineGroup, zes_engine_group_t engineType,
											 std::vector<EngineInstanceTracker> &trackers)
{
	TRACING();
	trackers.clear();

	if (engineGroup == nullptr) {
		return ZE_RESULT_SUCCESS;
	}

	uint32_t engineCount = 0;
	ze_result_t result = engineGroup->getEngineCountByType(&engineCount, engineType);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get engine count for type {}: 0x{:X} ({})\n", engineType, result, l0_error_to_string(result));
		return result;
	}

	if (engineCount == 0) {
		DBG("No engines found for type {}\n", engineType);
		return ZE_RESULT_SUCCESS;
	}

	for (uint32_t i = 0; i < engineCount; ++i) {
		EngineInstanceTracker tracker;
		tracker.engineIndex = i;
		trackers.push_back(tracker);
	}

	DBG("Enumerated {} engines of type {}\n", engineCount, engineType);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Capture utilization snapshot for all engines of a specific type
 *
 * This function iterates through all engine trackers and captures the current
 * activity statistics (active time and timestamp) from the HAL layer for each
 * engine instance. The captured data is stored in each tracker's baseline snapshot.
 * If an engine doesn't support activity monitoring (returns UNSUPPORTED_FEATURE),
 * the tracker is marked as invalid. This function is typically called to establish
 * a baseline before collecting samples, or to update the baseline between samples.
 *
 * @param [in] eng The HAL enginegroup instance
 * @param [in] engineType The engine group type to query
 * @param [in,out] trackers Vector of engine trackers to update with new snapshots
 * @return ze_result_t ZE_RESULT_SUCCESS if capture successful
 */
ze_result_t cmdStats::captureEnginesByType(enginegroup *engineGroup, zes_engine_group_t engineType,
										   std::vector<EngineInstanceTracker> &trackers)
{
	TRACING();
	if (engineGroup == nullptr || trackers.empty()) {
		return ZE_RESULT_SUCCESS;
	}

	for (auto &tracker : trackers) {
		uint64_t activeTime = 0;
		uint64_t timestamp = 0;

		ze_result_t result =
			engineGroup->getEngineActivityByType(engineType, tracker.engineIndex, &activeTime, &timestamp);

		if (result == ZE_RESULT_SUCCESS) {
			tracker.baseline.activeTime = activeTime;
			tracker.baseline.timestamp = timestamp;
			tracker.baseline.valid = (timestamp != 0);
		} else if (result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
			DBG("Engine type {} index {} not supported\n", engineType, tracker.engineIndex);
			tracker.baseline.valid = false;
		} else {
			tracker.baseline.valid = false;
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Populate JSON and metrics vectors with engine statistics
 *
 * This helper function processes a vector of engine trackers, computes summary statistics
 * for each engine instance, and populates both the JSON output structure and the metrics
 * detail vector. For each tracker, if valid samples exist, it adds avg/min/max/current
 * values to JSON under "engine_N" keys and formats the current value for the details vector.
 * Invalid or empty trackers result in "N/A" entries in the details vector.
 *
 * @param [in] trackers Vector of engine trackers with collected samples
 * @param [in] jsonKey JSON key name for this engine type (e.g., "compute_engines")
 * @param [out] deviceJson JSON object to populate with engine statistics
 * @param [out] detailsVector Vector to populate with formatted current values
 */
void cmdStats::populateEngineStats(const std::vector<EngineInstanceTracker> &trackers, const std::string &jsonKey,
								   nlohmann::ordered_json &deviceJson, std::vector<std::string> &detailsVector)
{
	TRACING();
	if (trackers.empty()) {
		return;
	}

	auto &engineJson = deviceJson["utilization"][jsonKey];
	for (const auto &tracker : trackers) {
		SummaryStats stats = computeSummaryStats(tracker.samples);
		if (stats.valid) {
			auto engineKey = std::string("engine_") + std::to_string(tracker.engineIndex);
			engineJson[engineKey]["avg"] = stats.avg;
			engineJson[engineKey]["min"] = stats.min;
			engineJson[engineKey]["max"] = stats.max;
			engineJson[engineKey]["current"] = stats.current;

			std::ostringstream oss;
			oss << std::fixed << std::setprecision(1) << stats.current;
			detailsVector.push_back(oss.str());
		} else {
			detailsVector.push_back("N/A");
		}
	}
}

namespace {

/** One device's stats, collected on its own thread by cmdStats::run(). */
struct DeviceStatsResult
{
	ze_result_t status{};
	nlohmann::ordered_json deviceJson;
};

/** Pointer to one of the DeviceMetrics per-tile sample series. */
using TileSeries = std::map<uint32_t, std::vector<double>> DeviceMetrics::*;

/** One engine class: where to read it from fdinfo, where to publish it. */
struct FdinfoUtilCategory
{
	std::optional<float> ProcUtil::*field;
	TileSeries series;
};

/** The four engine classes fdinfo can attribute, in display order. */
// clang-format off
inline constexpr auto FDINFO_UTIL_CATEGORIES = std::to_array<FdinfoUtilCategory>({
	{&ProcUtil::compute, &DeviceMetrics::computeUtilPerTile},
	{&ProcUtil::render,  &DeviceMetrics::renderUtilPerTile },
	{&ProcUtil::copy,    &DeviceMetrics::copyUtilPerTile   },
	{&ProcUtil::media,   &DeviceMetrics::mediaUtilPerTile  },
});
// clang-format on

/** One published per-process utilization field. */
struct ProcUtilField
{
	std::string_view jsonKey;
	std::string_view label;
	std::optional<float> ProcUtil::*field;
};

/** Single source of truth for the per-process fields, so JSON and text output cannot drift. */
// clang-format off
inline constexpr auto PROC_UTIL_FIELDS = std::to_array<ProcUtilField>({
	{"util_compute_pct", "compute",   &ProcUtil::compute },
	{"util_copy_pct",    "copy",      &ProcUtil::copy    },
	{"util_render_pct",  "render",    &ProcUtil::render  },
	{"util_media_pct",   "media",     &ProcUtil::media   },
	{"eu_active_pct",    "eu_active", &ProcUtil::euActive},
	{"eu_stall_pct",     "eu_stall",  &ProcUtil::euStall },
});
// clang-format on

} // namespace

/**
 * @brief Fill any per-tile utilization series Level Zero left empty with an fdinfo aggregate.
 *
 * fdinfo reports per-device, not per-tile, counters, so the result is a device-level
 * approximation filed under tile 0 rather than a real per-tile breakdown. Series are gated
 * individually because the L0 engine groups fail individually.
 *
 * @param utilMap    Per-process engine utilisation from fdinfo::delta(), self PID excluded.
 * @param measurable Engine classes fdinfo reported for the device in the same window.
 * @param metrics    Per-tile series filled in-place; untouched where L0 already reported.
 */
void cmdStats::applyFdinfoUtilFallback(const fdinfo::PidUtilMap &utilMap, const FdinfoEngineKeys &measurable,
									   DeviceMetrics &metrics)
{
	// Sum each category across every visible process. A category fdinfo measures on this
	// device starts at 0, so an idle one reads 0% as it does on the sysman path; one it
	// cannot measure stays nullopt and is left absent rather than published as a real 0%.
	std::array<std::optional<double>, FDINFO_UTIL_CATEGORIES.size()> sums{};
	fdinfo::EngineUtilMap idle;
	for (const auto &key : measurable) {
		idle.emplace(key, 0.0F);
	}
	const ProcUtil measured = fdinfo::toProcUtil(idle);
	for (size_t i = 0; i < FDINFO_UTIL_CATEGORIES.size(); ++i) {
		if ((measured.*FDINFO_UTIL_CATEGORIES[i].field).has_value()) {
			sums[i] = 0.0;
		}
	}
	for (const auto &engUtils : std::views::values(utilMap)) {
		const ProcUtil pu = fdinfo::toProcUtil(engUtils);
		for (size_t i = 0; i < FDINFO_UTIL_CATEGORIES.size(); ++i) {
			if (const auto pct = pu.*FDINFO_UTIL_CATEGORIES[i].field) {
				sums[i] = sums[i].value_or(0.0) + static_cast<double>(*pct);
			}
		}
	}

	const auto fill = [&metrics](TileSeries series, double value) {
		if ((metrics.*series).empty()) {
			(metrics.*series)[0].push_back(std::clamp(value, 0.0, 100.0));
		}
	};
	for (size_t i = 0; i < FDINFO_UTIL_CATEGORIES.size(); ++i) {
		if (sums[i]) {
			fill(FDINFO_UTIL_CATEGORIES[i].series, *sums[i]);
		}
	}

	// ALL: highest engine util across the categories that reported. Real sums are >= 0, so
	// the -1.0 projection for an absent category can never win.
	const auto busiest = std::ranges::max_element(sums, {}, [](const auto &s) { return s.value_or(-1.0); });
	if (busiest->has_value()) {
		fill(&DeviceMetrics::gpuUtilPerTile, **busiest);
	}
}

/**
 * @brief Build one ProcessUtilEntry per PID visible via fdinfo and/or Level Zero.
 *
 * fdinfo is the primary source because process::getState() reports
 * ZE_RESULT_ERROR_UNSUPPORTED_FEATURE on the sysman-only path (hal/core/process.cpp).
 * PIDs only Level Zero saw get disengaged util fields, which render as N/A.
 *
 * @param utilMap     Per-process engine utilisation from fdinfo::delta(), self PID excluded.
 * @param processList Level Zero process list, empty when unavailable/unsupported.
 * @param selfPid     Caller's own PID, excluded from @p processList.
 */
std::vector<ProcessUtilEntry> cmdStats::buildProcessUtilEntries(const fdinfo::PidUtilMap &utilMap,
																const std::vector<zes_process_state_t> &processList,
																uint32_t selfPid)
{
	const auto makeEntry = [](uint32_t pid, const ProcUtil &util) {
		ProcessUtilEntry entry;
		entry.pid = pid;
		entry.name = GETPROCESSNAME(pid);
		if (const size_t pos = entry.name.find('\0'); pos != std::string::npos) {
			entry.name.resize(pos);
		}
		if (const size_t pos = entry.name.rfind('/'); pos != std::string::npos) {
			entry.name = entry.name.substr(pos + 1);
		}
		entry.util = util;
		return entry;
	};

	std::vector<ProcessUtilEntry> entries;
	entries.reserve(utilMap.size() + processList.size());

	for (const auto &[pid, engUtils] : utilMap) {
		entries.push_back(makeEntry(pid, fdinfo::toProcUtil(engUtils)));
	}

	for (const auto &p : processList) {
		if (p.processId == selfPid || utilMap.contains(p.processId)) {
			continue;
		}
		entries.push_back(makeEntry(p.processId, ProcUtil{}));
	}

	return entries;
}

/**
 * @brief Collect per-process engine utilisation via fdinfo (no root required).
 *
 * Closes the window opened by @p fdBefore, then publishes both the device-level fallback
 * and the per-process entries.
 *
 * @param device   Device to sample.
 * @param fdBefore Snapshot taken before the sampling loop.
 * @param metrics  Utilization series and processUtils appended in-place.
 * @return         The per-process delta and the measurable engine classes, for
 *                 deriveEngineTrackersFromFdinfo().
 */
FdinfoUtilWindow cmdStats::collectProcessUtils(devInfo *device, const std::vector<fdinfo::ProcessSnapshot> &fdBefore,
											   DeviceMetrics &metrics)
{
	TRACING();
	const uint32_t selfPid = getCurrentProcessId();
	const auto fdAfter = fdinfo::capture(devPciAddr(*device));
	FdinfoUtilWindow window{.utilMap = fdinfo::delta(fdBefore, fdAfter), .measurable = {}};
	auto &utilMap = window.utilMap;
	// Every client's fdinfo lists each engine class the device has, busy or not, so the
	// classes in the whole window - this process's own context included - are the ones
	// fdinfo can measure here. Collected before the exclusion below for that reason.
	for (const auto &engUtils : std::views::values(utilMap)) {
		for (const auto &key : std::views::keys(engUtils)) {
			window.measurable.insert(key);
		}
	}
	// Before aggregating: fdinfo sees xpu-smi's own probe context, which would otherwise
	// leak this command's GPU activity into the fallback and every derived tracker.
	utilMap.erase(selfPid);

	applyFdinfoUtilFallback(utilMap, window.measurable, metrics);

	std::vector<zes_process_state_t> processList;
	auto *ps = device->dev->getProcess();
	if (ps == nullptr) {
		DBG("Process handler not available for process utilization.\n");
	} else if (ps->getState(device->zesDeviceHdl, &processList) != ZE_RESULT_SUCCESS) {
		DBG("Failed to get process list for process utilization.\n");
		processList.clear();
	}

	auto entries = buildProcessUtilEntries(utilMap, processList, selfPid);
	metrics.processUtils.insert(metrics.processUtils.end(), std::make_move_iterator(entries.begin()),
								std::make_move_iterator(entries.end()));

	return window;
}

/**
 * @brief Replace sample-less engine trackers with one aggregated fdinfo tracker.
 *
 * Only one tracker is produced: fdinfo::capture() normalises "ccs0"/"ccs1" to the category
 * key "ccs", so per-instance attribution is not recoverable. Gated on @c samples rather than
 * on @p trackers itself because L0 enumerates handles without CAP_PERFMON but
 * getEngineActivityByType() then fails silently — the very case this covers.
 *
 * @param utilMap    Per-process engine utilisation from fdinfo::delta().
 * @param measurable Engine classes fdinfo reported for the device in the same window.
 * @param trackers   Replaced in-place when it holds no readable sample.
 * @param engineKey  Normalised fdinfo engine key to sum, e.g. "ccs".
 */
void cmdStats::deriveEngineTrackersFromFdinfo(const fdinfo::PidUtilMap &utilMap, const FdinfoEngineKeys &measurable,
											  std::vector<EngineInstanceTracker> &trackers, std::string_view engineKey)
{
	if (std::ranges::any_of(trackers, [](const EngineInstanceTracker &t) { return !t.samples.empty(); })) {
		return;
	}
	trackers.clear();

	// A class fdinfo measures on this device starts at 0, so an idle one reads 0% as it does
	// on the sysman path rather than N/A.
	std::optional<double> total;
	if (measurable.contains(engineKey)) {
		total = 0.0;
	}
	for (const auto &engUtils : std::views::values(utilMap)) {
		if (const auto it = engUtils.find(std::string{engineKey}); it != engUtils.end()) {
			total = total.value_or(0.0) + static_cast<double>(it->second);
		}
	}
	if (!total) {
		return;
	}

	trackers.push_back({.engineIndex = 0, .baseline = {}, .samples = {std::clamp(*total, 0.0, 100.0)}});
}

/**
 * @brief Writes the voltage-regulator temperature stats of a device into its JSON.
 *
 * The tile-level fields temperature.vr_celsius.tile_N.{avg,min,max,current} keep their
 * historical meaning: the stats of the VOLTAGE_REGULATOR (maximum) sensor. Individual VR
 * sensors are added as temperature.vr_celsius.tile_N.sensor_M, M counting from 1 in sensor
 * order on the tile.
 *
 * @param [in]     metrics    Collected samples (vrTempPerTile, vrTempPerSensor, vrSensorTileIds)
 * @param [in,out] deviceJson JSON object of the device to add the fields to
 */
void cmdStats::addVrTemperatureJson(const DeviceMetrics &metrics, nlohmann::ordered_json &deviceJson)
{
	// Tile-level fields keep their historical meaning: stats of the VR max sensor.
	for (const auto &[tileId, samples] : metrics.vrTempPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			auto &tileTempJson = deviceJson["temperature"]["vr_celsius"][makeTileKey(tileId)];
			tileTempJson["avg"] = stats.avg;
			tileTempJson["min"] = stats.min;
			tileTempJson["max"] = stats.max;
			tileTempJson["current"] = stats.current;
		}
	}

	// Individual VR sensors, as tile_N.sensor_M (M counts from 1 in sensor order on the tile).
	std::map<uint32_t, std::vector<uint32_t>> vrSensorsByTile;
	for (const auto &[sensorIndex, tileId] : metrics.vrSensorTileIds) {
		vrSensorsByTile[tileId].push_back(sensorIndex); // std::map iteration: already sorted
	}
	for (const auto &[tileId, sensorIds] : vrSensorsByTile) {
		uint32_t sensorNumber = 0;
		for (uint32_t sensorIndex : sensorIds) {
			const auto samplesIt = metrics.vrTempPerSensor.find(sensorIndex);
			if (samplesIt == metrics.vrTempPerSensor.end()) {
				continue;
			}
			SummaryStats stats = computeSummaryStats(samplesIt->second);
			if (!stats.valid) {
				continue;
			}
			std::string sensorKey = xpum::compat::format("sensor_{}", ++sensorNumber);
			auto &sensorJson = deviceJson["temperature"]["vr_celsius"][makeTileKey(tileId)][sensorKey];
			sensorJson["avg"] = stats.avg;
			sensorJson["min"] = stats.min;
			sensorJson["max"] = stats.max;
			sensorJson["current"] = stats.current;
		}
	}
}

/**
 * @brief Read the configured GPU frequency range of each tile that has GPU frequency samples
 *
 * The range holds the limits within which the driver requests GPU clocks (set with
 * `config --frequencyrange`, or the driver default); the clock itself can be lower, e.g. when idle
 * or throttled. It is read once per run, from the same frequency domains the clock is sampled
 * from and keyed the same way (frequency::getFreqRangePerTile()), and kept only for the tiles in
 * @p gpuFrequencyPerTile, so every range sits next to the sampled clock of the same tile. A tile
 * without a readable range is left out and logged at debug level only: the range is context for
 * the sampled clock, so a missing one is no error.
 *
 * @param [in] frequencyHandler The HAL frequency instance; nullptr leaves @p ranges empty
 * @param [in] gpuFrequencyPerTile Map of tile_id -> GPU frequency samples; only the tile IDs are used
 * @param [out] ranges Map of tile_id -> range as Level Zero reported it; cleared first
 */
void cmdStats::collectGpuFrequencyRanges(frequency *frequencyHandler,
										 const std::map<uint32_t, std::vector<double>> &gpuFrequencyPerTile,
										 std::map<uint32_t, FrequencyRange> &ranges)
{
	TRACING();
	ranges.clear();
	if (frequencyHandler == nullptr) {
		DBG("Frequency handler not available.\n");
		return;
	}

	std::map<uint32_t, zes_freq_range_t> tileRanges;
	frequencyHandler->getFreqRangePerTile(ZES_FREQ_DOMAIN_GPU, tileRanges);
	for (const auto &[tileId, _] : gpuFrequencyPerTile) {
		const auto range = tileRanges.find(tileId);
		if (range == tileRanges.end()) {
			DBG("Tile {} GPU frequency range not available\n", tileId);
			continue;
		}
		ranges[tileId] = {.min = range->second.min, .max = range->second.max};
	}
}

/**
 * @brief Write the usable GPU frequency ranges into the stats JSON
 *
 * Adds `frequency.gpu_frequency_range_mhz.tile_<id>` with `min` and `max` in MHz for each tile
 * in @p ranges. A tile is left out, with the reason logged at debug level, when a bound is not a
 * finite number, the lower bound is negative or the upper bound is not positive: Level Zero
 * reports a bound that is not limited as a negative value, and printing it would show a limit
 * that is not there. A left-out tile gets no row in the table, which shows N/A only when no tile
 * is left.
 *
 * @param [in] ranges Map of tile_id -> configured range, as collectGpuFrequencyRanges() read it
 * @param [in,out] deviceJson Device statistics JSON object to add the ranges to
 */
void cmdStats::populateGpuFrequencyRangeJson(const std::map<uint32_t, FrequencyRange> &ranges,
											 nlohmann::ordered_json &deviceJson)
{
	TRACING();
	for (const auto &[tileId, range] : ranges) {
		if (!std::isfinite(range.min) || !std::isfinite(range.max) || range.min < 0.0 || range.max <= 0.0) {
			DBG("Tile {} GPU frequency range {:.0f}-{:.0f} MHz has no usable limit; not shown\n", tileId, range.min,
				range.max);
			continue;
		}
		auto &tileRangeJson = deviceJson["frequency"]["gpu_frequency_range_mhz"][makeTileKey(tileId)];
		tileRangeJson["min"] = range.min;
		tileRangeJson["max"] = range.max;
	}
}

/**
 * @brief Write the sampling window into the stats JSON
 *
 * Adds `sampling.samples`, the number of sampling rounds taken, and `sampling.interval_ms`, the
 * pause before each round. Most metrics get one value per round; memory and PCIe throughput are
 * taken between consecutive rounds and get one fewer. With two rounds 100 ms apart (the default),
 * a steady value and those throughputs show four equal values; the window makes that visible.
 *
 * @param [in] sampleCount Number of sampling rounds taken, after the minimum of two is applied
 * @param [in] sampleInterval Pause before each sampling round
 * @param [in,out] deviceJson Device statistics JSON object to add the window to
 */
void cmdStats::populateSamplingJson(size_t sampleCount, std::chrono::milliseconds sampleInterval,
									nlohmann::ordered_json &deviceJson)
{
	TRACING();
	deviceJson["sampling"]["samples"] = sampleCount;
	deviceJson["sampling"]["interval_ms"] = sampleInterval.count();
}

/**
 * @brief Collect device statistics (engine utilizations + static memory)
 *
 * This function orchestrates the complete statistics collection process for a single
 * device. After collection completes, it computes summary statistics (min/max/avg/current)
 * and populates both the DeviceMetrics structure and the JSON output object. This is the
 * main entry point for stats command data collection. The JSON also records the sampling
 * window and the configured GPU frequency range of each sampled tile, the context needed to
 * read those statistics.
 *
 * @param [in] device The device to collect statistics from
 * @param [in] sampleCount Number of samples to collect
 * @param [in] sampleInterval Interval between samples
 * @param [out] metrics Output structure to store collected metrics
 * @param [out] deviceJson Output JSON object to store device statistics
 * @param [in] collectRas Whether to collect RAS error counters (requires -r/--ras option)
 * @param [in] collectEuMetrics Whether to collect EU metrics (requires -e/--eu option)
 * @return ze_result_t ZE_RESULT_SUCCESS if collection successful
 */
ze_result_t cmdStats::collectDeviceStats(devInfo *device, size_t sampleCount, std::chrono::milliseconds sampleInterval,
										 DeviceMetrics &metrics, nlohmann::ordered_json &deviceJson, bool collectRas,
										 bool collectEuMetrics)
{
	TRACING();
	if (device == nullptr || device->dev == nullptr) {
		ERR("Invalid device reference.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto *dev = device->dev;
	metrics.deviceIndex = device->index;
	metrics.pciBdf = dev->getBDFStr();
	metrics.deviceType = dev->isIGPU() ? "integrated" : "discrete";

	deviceJson["device_index"] = metrics.deviceIndex;
	deviceJson["pci_bdf"] = metrics.pciBdf;
	deviceJson["device_type"] = metrics.deviceType;
	deviceJson["health_status"] = "N/A";
	zes_device_health_status_ext_t healthStatus = ZES_DEVICE_HEALTH_STATUS_EXT_OK;
	if (dev->getDeviceHealth(&healthStatus) == ZE_RESULT_SUCCESS) {
		deviceJson["health_status"] = healthStatusToString(healthStatus);
	}

	auto startTime = std::chrono::system_clock::now();
	metrics.startTimeIso = formatIso8601Timestamp(startTime);

	// Where the platform does not allow the sysman engine counters, the engine API is not
	// touched at all - enumerating engine groups would open them for the rest of the process -
	// and utilization comes from fdinfo instead. Every engine collector below treats a null
	// engine group as unavailable.
	const bool engineFromFdinfo = !sysmanEngineCountersAllowed();
	auto *engineGroup = engineFromFdinfo ? nullptr : reinterpret_cast<enginegroup *>(dev->getEngineGroup());
	auto *powerHandler = reinterpret_cast<::power *>(dev->getPower());
	auto *frequencyHandler = reinterpret_cast<::frequency *>(dev->getFrequency());
	auto *tempHandler = reinterpret_cast<::temperature *>(dev->getTemperature());
	auto *fanHandler = reinterpret_cast<::fan *>(dev->getFan());
	auto *memoryHandler = reinterpret_cast<::memory *>(dev->getMemory());
	auto *pciHandler = reinterpret_cast<::pci *>(dev->getPCI());

	std::vector<EngineInstanceTracker> computeEngines, renderEngines, decoderEngines, encoderEngines, copyEngines,
		mediaEmEngines;
	TilePowerSnapshot powerBaseline{};
	TilePowerSnapshot initialPowerBaseline{};
	TileMemoryBandwidthSnapshot memoryBaseline{};
	PcieBandwidthSnapshot pcieBaseline{};

	// fdinfo is device-wide, so it can stand in for the per-tile utilization figures only on a
	// device known to be single-tile; otherwise they are left unreported rather than misattributed.
	zes_device_properties_t devProps{};
	devProps.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	const ze_result_t propsResult = dev->zesGetDevProps(device->zesDeviceHdl, &devProps);
	if (propsResult != ZE_RESULT_SUCCESS) {
		DBG("Failed to get device properties: 0x{:X} ({})\n", propsResult, l0_error_to_string(propsResult));
	}
	const bool singleTile = propsResult == ZE_RESULT_SUCCESS && devProps.numSubdevices <= 1;
	const bool fdinfoUtil = engineFromFdinfo && singleTile;
	// Without the compute runtime's own client, an idle GPU would have no fdinfo at all.
	fdinfo::registerClient(devPciAddr(*device));
	std::vector<fdinfo::ProcessSnapshot> fdinfoBaseline;
	if (fdinfoUtil) {
		fdinfoBaseline = fdinfo::capture(devPciAddr(*device));
	}

	// Per-tile engine utilization baselines
	std::vector<EngineActivitySample> gpuUtilBaseline{};
	TileEngineSnapshot computeUtilBaseline{};
	TileEngineSnapshot renderUtilBaseline{};
	TileEngineSnapshot mediaUtilBaseline{};
	TileEngineSnapshot copyUtilBaseline{};

	if (powerHandler != nullptr) {
		std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileEnergy;
		ze_result_t result = powerHandler->getEnergyPerTile(tileEnergy);
		if (result == ZE_RESULT_SUCCESS && !tileEnergy.empty()) {
			for (const auto &[tileId, energyData] : tileEnergy) {
				powerBaseline.energy[tileId] = energyData.first;
				powerBaseline.timestamp[tileId] = energyData.second;
				initialPowerBaseline.energy[tileId] = energyData.first;
				initialPowerBaseline.timestamp[tileId] = energyData.second;
			}
			powerBaseline.valid = true;
			initialPowerBaseline.valid = true;
		}
	}

	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_COMPUTE_SINGLE, computeEngines);
	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_RENDER_SINGLE, renderEngines);
	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_DECODE_SINGLE, decoderEngines);
	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_ENCODE_SINGLE, encoderEngines);
	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_COPY_SINGLE, copyEngines);
	enumerateEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_ENHANCEMENT_SINGLE, mediaEmEngines);

	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_COMPUTE_SINGLE, computeEngines);
	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_RENDER_SINGLE, renderEngines);
	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_DECODE_SINGLE, decoderEngines);
	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_ENCODE_SINGLE, encoderEngines);
	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_COPY_SINGLE, copyEngines);
	captureEnginesByType(engineGroup, ZES_ENGINE_GROUP_MEDIA_ENHANCEMENT_SINGLE, mediaEmEngines);

	auto fdBefore = fdinfo::capture(devPciAddr(*device));

	const size_t actualSampleCount = std::max<size_t>(sampleCount, 2);
	for (size_t i = 0; i < actualSampleCount; ++i) {
		// The EU collector blocks for its own fixed window, so it runs across the interval sleep
		// rather than after it: a sample then costs max(interval, EU window), not both. It only
		// writes metrics.euMetrics, which nothing else in this loop touches.
		std::future<ze_result_t> euFut;
		if (collectEuMetrics) {
			euFut = std::async(std::launch::async, collectEuMetricsPerTile, dev->getMetric(), dev->getDeviceHandle(),
							   dev->getDriverHandle(), std::ref(metrics.euMetrics));
		}

		xpum::watchdog::sleepFor(sampleInterval);

		auto sampleEngineType = [&](zes_engine_group_t engineType, std::vector<EngineInstanceTracker> &trackers) {
			if (engineGroup == nullptr || trackers.empty()) {
				return;
			}

			for (auto &tracker : trackers) {
				uint64_t activeTime = 0;
				uint64_t timestamp = 0;

				ze_result_t result =
					engineGroup->getEngineActivityByType(engineType, tracker.engineIndex, &activeTime, &timestamp);

				if (result == ZE_RESULT_SUCCESS) {
					EngineSnapshot current;
					current.activeTime = activeTime;
					current.timestamp = timestamp;
					current.valid = (timestamp != 0);

					double util = computeUtilPercent(tracker.baseline, current);
					if (!std::isnan(util)) {
						tracker.samples.push_back(util);
					}
					tracker.baseline = current;
				}
			}
		};

		sampleEngineType(ZES_ENGINE_GROUP_COMPUTE_SINGLE, computeEngines);
		sampleEngineType(ZES_ENGINE_GROUP_RENDER_SINGLE, renderEngines);
		sampleEngineType(ZES_ENGINE_GROUP_MEDIA_DECODE_SINGLE, decoderEngines);
		sampleEngineType(ZES_ENGINE_GROUP_MEDIA_ENCODE_SINGLE, encoderEngines);
		sampleEngineType(ZES_ENGINE_GROUP_COPY_SINGLE, copyEngines);
		sampleEngineType(ZES_ENGINE_GROUP_MEDIA_ENHANCEMENT_SINGLE, mediaEmEngines);

		collectPowerMetricsPerTile(powerHandler, powerBaseline, metrics.gpuPowerPerTile);
		collectFrequencyMetricsPerTile(frequencyHandler, metrics.gpuFrequencyPerTile, metrics.mediaFrequencyPerTile,
									   metrics.memoryFrequencyPerTile, metrics.memoryVoltagePerTile);
		collectTemperatureMetricsPerTile(tempHandler, metrics.gpuCoreTempPerTile, metrics.memoryTempPerTile,
										 metrics.vrTempPerTile, metrics.vrTempPerSensor, metrics.vrSensorTileIds,
										 metrics.compositeTempPerTile);
		collectFanMetrics(fanHandler, metrics.fanSpeedPercentSamplesPerFan);
		collectMemoryMetricsPerTile(memoryHandler, dev->isIGPU(), memoryBaseline, metrics.memoryReadKBpsPerTile,
									metrics.memoryWriteKBpsPerTile, metrics.memoryBandwidthPercentPerTile,
									metrics.memoryUsedMiBPerTile, metrics.memoryUtilPercentPerTile);
		collectPcieMetrics(pciHandler, device->zesDeviceHdl, pcieBaseline, metrics.pcieReadKBpsSamples,
						   metrics.pcieWriteKBpsSamples);

		// Overall GPU utilization (busiest engine per tile) and per-engine-class aggregates
		collectGpuUtilPerTile(engineGroup, gpuUtilBaseline, metrics.gpuUtilPerTile);
		collectEngineUtilPerTile(engineGroup, ZES_ENGINE_GROUP_COMPUTE_ALL, computeUtilBaseline,
								 metrics.computeUtilPerTile);
		collectEngineUtilPerTile(engineGroup, ZES_ENGINE_GROUP_RENDER_ALL, renderUtilBaseline,
								 metrics.renderUtilPerTile);
		collectEngineUtilPerTile(engineGroup, ZES_ENGINE_GROUP_MEDIA_ALL, mediaUtilBaseline, metrics.mediaUtilPerTile);
		collectEngineUtilPerTile(engineGroup, ZES_ENGINE_GROUP_COPY_ALL, copyUtilBaseline, metrics.copyUtilPerTile);
		if (fdinfoUtil) {
			collectFdinfoUtil(device, fdinfoBaseline, metrics);
		}

		if (euFut.valid()) {
			// A failed collection is logged inside and leaves the EU rows empty, as before.
			metrics.euResult = euFut.get();
		}
	}

	collectGpuFrequencyRanges(frequencyHandler, metrics.gpuFrequencyPerTile, metrics.gpuFrequencyRangePerTile);

	// PCIe is supported but the timestamp didn't advance
	// across any sample window, so no delta samples were pushed. Write 0 to distinguish
	// from the N/A case (unsupported or handler unavailable)
	if (pcieBaseline.valid && metrics.pcieReadKBpsSamples.empty()) {
		metrics.pcieReadKBpsSamples.push_back(0.0);
	}
	if (pcieBaseline.valid && metrics.pcieWriteKBpsSamples.empty()) {
		metrics.pcieWriteKBpsSamples.push_back(0.0);
	}

	// Same for per-tile memory bandwidth: handler was present but timestamp didn't advance.
	if (memoryBaseline.valid) {
		for (const auto &[tileId, _] : memoryBaseline.readCounter) {
			if (metrics.memoryReadKBpsPerTile[tileId].empty()) {
				metrics.memoryReadKBpsPerTile[tileId].push_back(0.0);
			}
			if (metrics.memoryWriteKBpsPerTile[tileId].empty()) {
				metrics.memoryWriteKBpsPerTile[tileId].push_back(0.0);
			}
			if (metrics.memoryBandwidthPercentPerTile[tileId].empty()) {
				metrics.memoryBandwidthPercentPerTile[tileId].push_back(0.0);
			}
		}
	} else if (memoryHandler != nullptr && !dev->isIGPU()) {
		// Bandwidth counter query unsupported but usage query succeeded: show 0 for tiles
		// that have a memory module rather than N/A, which implies the handler is absent.
		// iGPUs don't implement memory bandwidth counters at all (confirmed unsupported),
		// so N/A is more accurate there than a fabricated 0.
		for (const auto &[tileId, _] : metrics.memoryUsedMiBPerTile) {
			if (metrics.memoryReadKBpsPerTile[tileId].empty()) {
				metrics.memoryReadKBpsPerTile[tileId].push_back(0.0);
			}
			if (metrics.memoryWriteKBpsPerTile[tileId].empty()) {
				metrics.memoryWriteKBpsPerTile[tileId].push_back(0.0);
			}
		}
	}

	const auto fdWindow = collectProcessUtils(device, fdBefore, metrics);
	deriveEngineTrackersFromFdinfo(fdWindow.utilMap, fdWindow.measurable, computeEngines, "ccs");
	deriveEngineTrackersFromFdinfo(fdWindow.utilMap, fdWindow.measurable, renderEngines, "rcs");
	deriveEngineTrackersFromFdinfo(fdWindow.utilMap, fdWindow.measurable, copyEngines, "bcs");
	deriveEngineTrackersFromFdinfo(fdWindow.utilMap, fdWindow.measurable, decoderEngines, "vcs");
	// fdinfo has no counter distinct from "vecs" for encode; attributing it here would
	// duplicate the enhancement figure below rather than report real encode activity, so
	// encoderEngines is left without an fdinfo fallback and reports N/A when L0 can't enumerate it.
	deriveEngineTrackersFromFdinfo(fdWindow.utilMap, fdWindow.measurable, mediaEmEngines, "vecs");

	auto endTime = std::chrono::system_clock::now();
	metrics.endTimeIso = formatIso8601Timestamp(endTime);
	metrics.elapsedSeconds = std::chrono::duration<double>(endTime - startTime).count();

	deviceJson["timestamps"]["start"] = metrics.startTimeIso;
	deviceJson["timestamps"]["end"] = metrics.endTimeIso;
	deviceJson["timestamps"]["elapsed_seconds"] = metrics.elapsedSeconds;
	populateSamplingJson(actualSampleCount, sampleInterval, deviceJson);

	populateEngineStats(computeEngines, "compute_engines", deviceJson, metrics.computeEngineDetails);
	populateEngineStats(renderEngines, "render_engines", deviceJson, metrics.renderEngineDetails);
	populateEngineStats(decoderEngines, "decoder_engines", deviceJson, metrics.decoderEngineDetails);
	populateEngineStats(encoderEngines, "encoder_engines", deviceJson, metrics.encoderEngineDetails);
	populateEngineStats(copyEngines, "copy_engines", deviceJson, metrics.copyEngineDetails);
	populateEngineStats(mediaEmEngines, "media_em_engines", deviceJson, metrics.mediaEmEngineDetails);

	auto populateSummaryStatsJson = [](auto &targetJson, const SummaryStats &stats) {
		targetJson["avg"] = stats.avg;
		targetJson["min"] = stats.min;
		targetJson["max"] = stats.max;
		targetJson["current"] = stats.current;
	};

	for (const auto &[tileId, samples] : metrics.gpuPowerPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tilePowerJson = deviceJson["power"]["gpu_power_w"][tileKey];
			tilePowerJson["avg"] = stats.avg;
			tilePowerJson["min"] = stats.min;
			tilePowerJson["max"] = stats.max;
			tilePowerJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.gpuFrequencyPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileFreqJson = deviceJson["frequency"]["gpu_frequency_mhz"][tileKey];
			tileFreqJson["avg"] = stats.avg;
			tileFreqJson["min"] = stats.min;
			tileFreqJson["max"] = stats.max;
			tileFreqJson["current"] = stats.current;
		}
	}
	populateGpuFrequencyRangeJson(metrics.gpuFrequencyRangePerTile, deviceJson);

	for (const auto &[tileId, samples] : metrics.mediaFrequencyPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileFreqJson = deviceJson["frequency"]["media_frequency_mhz"][tileKey];
			tileFreqJson["avg"] = stats.avg;
			tileFreqJson["min"] = stats.min;
			tileFreqJson["max"] = stats.max;
			tileFreqJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryFrequencyPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileFreqJson = deviceJson["frequency"]["memory_frequency_mhz"][tileKey];
			tileFreqJson["avg"] = stats.avg;
			tileFreqJson["min"] = stats.min;
			tileFreqJson["max"] = stats.max;
			tileFreqJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryVoltagePerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileVoltageJson = deviceJson["frequency"]["memory_voltage_v"][tileKey];
			tileVoltageJson["avg"] = stats.avg;
			tileVoltageJson["min"] = stats.min;
			tileVoltageJson["max"] = stats.max;
			tileVoltageJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.gpuCoreTempPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileTempJson = deviceJson["temperature"]["gpu_core_celsius"][tileKey];
			tileTempJson["avg"] = stats.avg;
			tileTempJson["min"] = stats.min;
			tileTempJson["max"] = stats.max;
			tileTempJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryTempPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileTempJson = deviceJson["temperature"]["memory_celsius"][tileKey];
			tileTempJson["avg"] = stats.avg;
			tileTempJson["min"] = stats.min;
			tileTempJson["max"] = stats.max;
			tileTempJson["current"] = stats.current;
		}
	}

	addVrTemperatureJson(metrics, deviceJson);

	for (const auto &[tileId, samples] : metrics.compositeTempPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileTempJson = deviceJson["temperature"]["composite_celsius"][tileKey];
			tileTempJson["avg"] = stats.avg;
			tileTempJson["min"] = stats.min;
			tileTempJson["max"] = stats.max;
			tileTempJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryReadKBpsPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileReadJson = deviceJson["memory"]["read_kbps"][tileKey];
			tileReadJson["avg"] = stats.avg;
			tileReadJson["min"] = stats.min;
			tileReadJson["max"] = stats.max;
			tileReadJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryWriteKBpsPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileWriteJson = deviceJson["memory"]["write_kbps"][tileKey];
			tileWriteJson["avg"] = stats.avg;
			tileWriteJson["min"] = stats.min;
			tileWriteJson["max"] = stats.max;
			tileWriteJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryBandwidthPercentPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileBandwidthJson = deviceJson["memory"]["bandwidth_percent"][tileKey];
			tileBandwidthJson["avg"] = stats.avg;
			tileBandwidthJson["min"] = stats.min;
			tileBandwidthJson["max"] = stats.max;
			tileBandwidthJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryUsedMiBPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileUsedJson = deviceJson["memory"]["used_mib"][tileKey];
			tileUsedJson["avg"] = stats.avg;
			tileUsedJson["min"] = stats.min;
			tileUsedJson["max"] = stats.max;
			tileUsedJson["current"] = stats.current;
		}
	}

	for (const auto &[tileId, samples] : metrics.memoryUtilPercentPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			auto &tileUtilJson = deviceJson["memory"]["util_percent"][tileKey];
			tileUtilJson["avg"] = stats.avg;
			tileUtilJson["min"] = stats.min;
			tileUtilJson["max"] = stats.max;
			tileUtilJson["current"] = stats.current;
		}
	}

	if (!metrics.pcieReadKBpsSamples.empty()) {
		SummaryStats stats = computeSummaryStats(metrics.pcieReadKBpsSamples);
		if (stats.valid) {
			auto &pciJson = deviceJson["pcie"]["read_kbps"];
			pciJson["avg"] = stats.avg;
			pciJson["min"] = stats.min;
			pciJson["max"] = stats.max;
			pciJson["current"] = stats.current;
		}
	}

	if (!metrics.pcieWriteKBpsSamples.empty()) {
		SummaryStats stats = computeSummaryStats(metrics.pcieWriteKBpsSamples);
		if (stats.valid) {
			auto &pciJson = deviceJson["pcie"]["write_kbps"];
			pciJson["avg"] = stats.avg;
			pciJson["min"] = stats.min;
			pciJson["max"] = stats.max;
			pciJson["current"] = stats.current;
		}
	}

	for (const auto &[fanId, samples] : metrics.fanSpeedPercentSamplesPerFan) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string fanKey = xpum::compat::format("fan_{}", fanId);
			populateSummaryStatsJson(deviceJson["fan"]["speed_percent"][fanKey], stats);
		}
	}

	for (const auto &[tileId, samples] : metrics.gpuUtilPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			deviceJson["utilization"]["gpu_percent"][tileKey] = stats.avg;
		}
	}

	for (const auto &[tileId, samples] : metrics.computeUtilPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			deviceJson["utilization"]["compute_percent"][tileKey] = stats.avg;
		}
	}

	for (const auto &[tileId, samples] : metrics.renderUtilPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			deviceJson["utilization"]["render_percent"][tileKey] = stats.avg;
		}
	}

	for (const auto &[tileId, samples] : metrics.mediaUtilPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			deviceJson["utilization"]["media_percent"][tileKey] = stats.avg;
		}
	}

	for (const auto &[tileId, samples] : metrics.copyUtilPerTile) {
		SummaryStats stats = computeSummaryStats(samples);
		if (stats.valid) {
			std::string tileKey = makeTileKey(tileId);
			deviceJson["utilization"]["copy_percent"][tileKey] = stats.avg;
		}
	}

	// A failure with a compute handle is most likely the kernel refusing the OA stream.
	if (collectEuMetrics && metrics.euResult != ZE_RESULT_SUCCESS &&
		metrics.euResult != ZE_RESULT_ERROR_UNINITIALIZED) {
		noteUnavailable(Unavailable::EuMetrics);
	}
	if (collectEuMetrics && withheldByZeInit(metrics.euResult)) {
		for (const char *key : {"eu_active_percent", "eu_stall_percent", "eu_idle_percent"}) {
			deviceJson["utilization"][key] = absentFor(metrics.euResult);
		}
	}
	if (metrics.euMetrics.valid) {
		for (const auto &[tileId, samples] : metrics.euMetrics.activePerTile) {
			SummaryStats stats = computeSummaryStats(samples);
			if (stats.valid) {
				std::string tileKey = makeTileKey(tileId);
				deviceJson["utilization"]["eu_active_percent"][tileKey] = stats.avg;
			}
		}

		for (const auto &[tileId, samples] : metrics.euMetrics.stallPerTile) {
			SummaryStats stats = computeSummaryStats(samples);
			if (stats.valid) {
				std::string tileKey = makeTileKey(tileId);
				deviceJson["utilization"]["eu_stall_percent"][tileKey] = stats.avg;
			}
		}

		for (const auto &[tileId, samples] : metrics.euMetrics.idlePerTile) {
			SummaryStats stats = computeSummaryStats(samples);
			if (stats.valid) {
				std::string tileKey = makeTileKey(tileId);
				deviceJson["utilization"]["eu_idle_percent"][tileKey] = stats.avg;
			}
		}
	}

	// Only the baseline energy counters are needed here. Power draw is deliberately not a
	// precondition: it divides by the counter's own timestamp delta, and a device that reports a
	// readable energy counter with a stalled (or zero) timestamp yields no power samples at all,
	// which must not suppress an energy figure that is perfectly computable from the counters.
	if (initialPowerBaseline.valid) {
		std::map<uint32_t, std::pair<uint64_t, uint64_t>> finalTileEnergy;
		zes_power_domain_t energyDomain = ZES_POWER_DOMAIN_UNKNOWN;
		if (powerHandler != nullptr &&
			powerHandler->getEnergyPerTile(finalTileEnergy, &energyDomain) == ZE_RESULT_SUCCESS) {
			double totalEnergyJ = 0.0;
			for (const auto &[tileId, energyData] : finalTileEnergy) {
				if (initialPowerBaseline.energy.count(tileId) > 0) {
					uint64_t deltaEnergy = energyData.first - initialPowerBaseline.energy[tileId];
					totalEnergyJ += static_cast<double>(deltaEnergy) / MICROJOULES_TO_JOULES;
				}
			}
			if (totalEnergyJ > 0.0) {
				metrics.energyConsumedJ = totalEnergyJ;
				metrics.energyValid = true;
				deviceJson["power"]["energy_consumed_j"] = metrics.energyConsumedJ;
				// Which domain this came from is enumeration-dependent, so record it and let the
				// printer name it rather than hard-coding a domain in the label.
				if (energyDomain != ZES_POWER_DOMAIN_UNKNOWN) {
					deviceJson["power"]["energy_domain"] = ::power::domainName(energyDomain);
				}
			}
		}
	}

	// Collect offline page count (count-only query, no page data needed)
	{
		uint32_t offlinePageCount = 0;
		ze_result_t pageResult = dev->getPageOffline()->getDeviceMemoryPageOfflineState(&offlinePageCount, nullptr);
		if (pageResult == ZE_RESULT_SUCCESS) {
			metrics.offlinePageCount = offlinePageCount;
			deviceJson["offline_page_count"] = offlinePageCount;
			DBG("Offline memory page count: {}\n", offlinePageCount);
		} else {
			DBG("Failed to get offline page count: 0x{:X} ({})\n", pageResult, l0_error_to_string(pageResult));
		}
	}

	if (!metrics.processUtils.empty()) {
		auto &procsJson = deviceJson["processes"];
		procsJson = nlohmann::ordered_json::array();
		for (const auto &pu : metrics.processUtils) {
			nlohmann::ordered_json procJson;
			procJson["pid"] = pu.pid;
			procJson["name"] = pu.name;
			for (const auto &f : PROC_UTIL_FIELDS) {
				const auto value = pu.util.*f.field;
				procJson[std::string{f.jsonKey}] =
					value ? nlohmann::ordered_json(*value) : nlohmann::ordered_json(nullptr);
			}
			procsJson.push_back(procJson);
		}
	}

	if (collectRas) {
		ze_result_t rasResult = collectRasCounters(device, metrics);
		if (rasResult == ZE_RESULT_SUCCESS && !metrics.rasCounters.empty()) {
			auto &rasJson = deviceJson["ras_errors"];
			for (const auto &[category, counter] : metrics.rasCounters) {
				if (counter.valid && counter.categoryName != nullptr) {
					auto &categoryJson = rasJson[counter.categoryName];
					categoryJson["correctable_total"] = counter.correctableTotal;
					categoryJson["uncorrectable_total"] = counter.uncorrectableTotal;
					categoryJson["total"] = counter.total;

					if (!counter.correctablePerTile.empty() || !counter.uncorrectablePerTile.empty()) {
						auto &tilesJson = categoryJson["tiles"];

						for (const auto &[tileId, count] : counter.correctablePerTile) {
							std::string tileKey = makeTileKey(tileId);
							tilesJson[tileKey]["correctable"] = count;
							tilesJson[tileKey]["total"] = count;
						}

						for (const auto &[tileId, count] : counter.uncorrectablePerTile) {
							std::string tileKey = makeTileKey(tileId);
							auto &tileData = tilesJson[tileKey];
							tileData["uncorrectable"] = count;
							tileData["total"] = tileData.value("total", 0) + count;
						}
					}
				}
			}
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Print statistics in text table format
 *
 * This function implements the Printer interface for rendering device statistics
 * as formatted text tables. It handles both single device and multiple device
 * scenarios - if the JSON object is an array, it iterates through each device
 * and prints a separate table for each one. For single device output, it directly
 * prints one table.
 *
 * @param [in] jsonObj JSON object containing device statistics to print
 */
void StatsTextPrinter::print(nlohmann::ordered_json *jsonObj)
{
	TRACING();
	if (jsonObj == nullptr)
		return;

	if (jsonObj->is_array()) {
		for (auto &deviceJson : *jsonObj) {
			printDeviceTable(deviceJson);
			PRINT("\n");
		}
	} else {
		printDeviceTable(*jsonObj);
	}
}

/**
 * @brief Print device statistics table using TableBuilder
 *
 * This function renders a complete statistics table for a single device
 * using the TableBuilder utility for consistent, formatted output.
 * The table uses a two-column key-value layout with section separators.
 *
 * @param [in] deviceJson JSON object containing single device statistics
 */
void StatsTextPrinter::printDeviceTable(const nlohmann::ordered_json &deviceJson)
{
	TRACING();
	TableBuilder table;
	table.setMaxCellWidth(120).enableWordWrap().addColumn("Metric", Align::Left).addColumn("Value", Align::Left);

	uint32_t deviceIndex = deviceJson.value("device_index", 0);
	std::string pciBdf = deviceJson.value("pci_bdf", "N/A");
	std::string deviceType = deviceJson.value("device_type", "N/A");

	std::string startTime = "N/A";
	std::string endTime = "N/A";
	double elapsedSeconds = 0.0;
	if (deviceJson.contains("timestamps")) {
		const auto &ts = deviceJson["timestamps"];
		startTime = ts.value("start", startTime);
		endTime = ts.value("end", endTime);
		elapsedSeconds = ts.value("elapsed_seconds", elapsedSeconds);
	}

	table.addRow("Device ID", std::to_string(deviceIndex));

	table.addRow("PCI BDF", pciBdf);
	table.addRow("Device Type", deviceType);

	table.addRow("Start Time", startTime);
	table.addRow("End Time", endTime);
	table.addRow("Elapsed Time (seconds)", xpum::compat::format("{:.2f}", elapsedSeconds));

	// The avg/min/max/current below come from these rounds: one value per round for most metrics,
	// one fewer for memory and PCIe throughput. With the default two, 100 ms apart, a steady value
	// and those throughputs show the same number four times.
	std::string sampling = "N/A";
	if (const auto *window = getNestedJson(deviceJson, {"sampling"}); window != nullptr && window->is_object()) {
		const auto samples = window->find("samples");
		const auto interval = window->find("interval_ms");
		if (samples != window->end() && samples->is_number_integer() && interval != window->end() &&
			interval->is_number_integer()) {
			sampling = xpum::compat::format("{} ({} ms interval)", samples->get<uint64_t>(), interval->get<int64_t>());
		}
	}
	table.addRow("Samples", sampling);
	table.addRow("Health Status", deviceJson.value("health_status", "N/A"));

	// The label names the domain the reading actually came from, because getEnergyPerTile() takes
	// whatever subdevice-scoped handles a multi-tile device exposes and otherwise the first of card,
	// package or GPU it enumerates — it is not guaranteed to be the card-domain counter behind
	// dump's energy.consumed. Where no single domain applies the label stays unqualified rather than
	// naming one it cannot promise.
	if (deviceJson.contains("power") && deviceJson["power"].contains("energy_consumed_j")) {
		std::string label = "Energy Consumed (J)";
		if (deviceJson["power"].contains("energy_domain")) {
			label = deviceJson["power"]["energy_domain"].get<std::string>() + " " + label;
		}
		double energyJ = deviceJson["power"]["energy_consumed_j"].get<double>();
		table.addRow(label, xpum::compat::format("{:.2f}", energyJ));
	} else {
		table.addRow("Energy Consumed (J)", "N/A");
	}

	addPerTileMetricRows(table, deviceJson, "GPU Utilization (%)", {"utilization", "gpu_percent"}, 0);
	addPerTileMetricRows(table, deviceJson, "Compute Engines Util (%)", {"utilization", "compute_percent"}, 0);
	addPerTileMetricRows(table, deviceJson, "Render Engines Util (%)", {"utilization", "render_percent"}, 0);
	addPerTileMetricRows(table, deviceJson, "Media Engines Util (%)", {"utilization", "media_percent"}, 0);
	addPerTileMetricRows(table, deviceJson, "Copy Engines Util (%)", {"utilization", "copy_percent"}, 0);

	if (deviceJson.contains("utilization") && deviceJson["utilization"].contains("eu_active_percent")) {
		addPerTileMetricRows(table, deviceJson, "EU Array Active (%)", {"utilization", "eu_active_percent"}, 2);
		addPerTileMetricRows(table, deviceJson, "EU Array Stall (%)", {"utilization", "eu_stall_percent"}, 2);
		addPerTileMetricRows(table, deviceJson, "EU Array Idle (%)", {"utilization", "eu_idle_percent"}, 2);
	}

	if (deviceJson.contains("ras_errors")) {

		addRasCounterRows(table, deviceJson);
	}

	addPerTileMetricRows(table, deviceJson, "GPU Power (W)", {"power", "gpu_power_w"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Frequency (MHz)", {"frequency", "gpu_frequency_mhz"}, 0);
	// The sampled min/max above are not the limits; the configured range follows so they are not mistaken for it.
	addPerTileRangeRows(table, deviceJson, "GPU Frequency Range (MHz)", {"frequency", "gpu_frequency_range_mhz"}, 0);

	addPerTileMetricRows(table, deviceJson, "Media Frequency (MHz)", {"frequency", "media_frequency_mhz"}, 0);

	addPerTileMetricRows(table, deviceJson, "Memory Frequency (MHz)", {"frequency", "memory_frequency_mhz"}, 0);

	addPerTileMetricRows(table, deviceJson, "Memory Voltage (V)", {"frequency", "memory_voltage_v"}, 3);

	addPerTileMetricRows(table, deviceJson, "GPU Core Temperature", {"temperature", "gpu_core_celsius"}, 0);
	table.addRow("(Degrees Celsius)", "");

	addPerTileMetricRows(table, deviceJson, "GPU Memory Temperature", {"temperature", "memory_celsius"}, 0);
	table.addRow("(Degrees Celsius)", "");

	addPerTileSensorMetricRows(table, deviceJson, "GPU VR Temperature", {"temperature", "vr_celsius"}, 0);
	table.addRow("(Degrees Celsius)", "");

	addPerTileMetricRows(table, deviceJson, "GPU Composite Temperature", {"temperature", "composite_celsius"}, 0);
	table.addRow("(Degrees Celsius)", "");

	addPerFanMetricRows(table, deviceJson, "Fan Speed (%)", {"fan", "speed_percent"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Memory Read (kB/s)", {"memory", "read_kbps"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Memory Write (kB/s)", {"memory", "write_kbps"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Memory Bandwidth (%)", {"memory", "bandwidth_percent"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Memory Used (MiB)", {"memory", "used_mib"}, 0);

	addPerTileMetricRows(table, deviceJson, "GPU Memory Util (%)", {"memory", "util_percent"}, 0);

	if (deviceJson.contains("offline_page_count")) {
		uint32_t offlineCount = deviceJson["offline_page_count"].get<uint32_t>();
		table.addRow("Offline Memory Pages", std::to_string(offlineCount));
	}

	addProcessUtilRows(table, deviceJson);

	addMetricRow(table, deviceJson, "PCIe Read (kB/s)", {"pcie", "read_kbps"});

	addMetricRow(table, deviceJson, "PCIe Write (kB/s)", {"pcie", "write_kbps"});

	addEngineInstanceRows(table, deviceJson, "Compute Engine Util (%)", {"utilization", "compute_engines"});

	addEngineInstanceRows(table, deviceJson, "Render Engine Util (%)", {"utilization", "render_engines"});

	addEngineInstanceRows(table, deviceJson, "Decoder Engine Util (%)", {"utilization", "decoder_engines"});

	addEngineInstanceRows(table, deviceJson, "Encoder Engine Util (%)", {"utilization", "encoder_engines"});

	addEngineInstanceRows(table, deviceJson, "Copy Engine Util (%)", {"utilization", "copy_engines"});

	addEngineInstanceRows(table, deviceJson, "Media EM Engine Util (%)", {"utilization", "media_em_engines"});

	PRINT("{}", table.toString().c_str());
}

/**
 * @brief Add per-tile metric rows to the table
 *
 * This function extracts per-tile metric data from JSON and adds rows to
 * the table. For multi-tile devices, the first tile's row shows the label
 * while subsequent tiles show an empty label for visual grouping.
 * Handles both scalar values (avg only) and full stat objects (avg/min/max/current).
 *
 * @param [in,out] table TableBuilder to add rows to
 * @param [in] json JSON object containing device statistics
 * @param [in] label The label for the metric
 * @param [in] path Vector of keys representing the path to the metric data
 * @param [in] precision Decimal places for formatting (default: 0)
 */
void StatsTextPrinter::addPerTileMetricRows(TableBuilder &table, const nlohmann::ordered_json &json,
											const std::string &label, const std::vector<std::string> &path,
											int precision)
{
	const nlohmann::ordered_json *metricPtr = getNestedJson(json, path);
	if (metricPtr == nullptr) {
		table.addRow(label, "N/A");
		return;
	}

	const auto &metric = *metricPtr;
	// An absent value, e.g. absent(NEEDS_ZEINIT).
	if (metric.is_string()) {
		table.addRow(label, forText(metric.get_ref<const std::string &>()));
		return;
	}
	if (!metric.is_object() || metric.empty()) {
		table.addRow(label, "N/A");
		return;
	}

	std::vector<uint32_t> tileIds;
	const std::string tilePrefix = "tile_";
	for (auto it = metric.begin(); it != metric.end(); ++it) {
		const std::string &key = it.key();
		if (key.find(tilePrefix) == 0) {
			try {
				uint32_t tileId = static_cast<uint32_t>(std::stoi(key.substr(tilePrefix.length())));
				tileIds.push_back(tileId);
			} catch (...) {
				continue;
			}
		}
	}

	if (tileIds.empty()) {
		table.addRow(label, "N/A");
		return;
	}

	std::sort(tileIds.begin(), tileIds.end());

	bool firstTile = true;
	for (uint32_t tileId : tileIds) {
		std::string tileKey = tilePrefix + std::to_string(tileId);
		const auto &tileMetric = metric[tileKey];

		std::ostringstream oss;
		oss << std::fixed << std::setprecision(precision);

		// Handle scalar value (avg only) vs object (full stats)
		if (tileMetric.is_number()) {
			oss << "Tile " << tileId << ": " << tileMetric.get<double>();
		} else if (tileMetric.is_object()) {
			double avg = tileMetric.value("avg", 0.0);
			double min = tileMetric.value("min", 0.0);
			double max = tileMetric.value("max", 0.0);
			double current = tileMetric.value("current", 0.0);
			oss << "Tile " << tileId << ": avg: " << avg << ", min: " << min << ", max: " << max
				<< ", current: " << current;
		} else {
			continue;
		}

		if (firstTile) {
			table.addRow(label, oss.str());
			firstTile = false;
		} else {
			table.addRow("", oss.str());
		}
	}
}

/**
 * @brief Add per-tile rows, each followed by the rows of the tile's individual sensors.
 *
 * The metric JSON is organized as tile_N.{avg,min,max,current} for the tile-level value
 * and tile_N.sensor_M.{avg,min,max,current} for the individual sensors on that tile.
 */
void StatsTextPrinter::addPerTileSensorMetricRows(TableBuilder &table, const nlohmann::ordered_json &json,
												  const std::string &label, const std::vector<std::string> &path,
												  int precision)
{
	const nlohmann::ordered_json *metricPtr = getNestedJson(json, path);
	if (metricPtr == nullptr || !metricPtr->is_object() || metricPtr->empty()) {
		table.addRow(label, "N/A");
		return;
	}

	// Parses "<prefix><number>" keys of an object into sorted (number, key) pairs.
	auto numberedKeys = [](const nlohmann::ordered_json &obj, const std::string &prefix) {
		std::vector<std::pair<uint32_t, std::string>> keys;
		for (auto it = obj.begin(); it != obj.end(); ++it) {
			if (it.key().rfind(prefix, 0) != 0 || !it.value().is_object()) {
				continue;
			}
			try {
				keys.emplace_back(static_cast<uint32_t>(std::stoul(it.key().substr(prefix.size()))), it.key());
			} catch (...) {
				continue;
			}
		}
		std::sort(keys.begin(), keys.end());
		return keys;
	};

	auto formatStats = [precision](const std::string &name, const nlohmann::ordered_json &stats) {
		std::ostringstream oss;
		oss << std::fixed << std::setprecision(precision) << name << ": avg: " << stats.value("avg", 0.0)
			<< ", min: " << stats.value("min", 0.0) << ", max: " << stats.value("max", 0.0)
			<< ", current: " << stats.value("current", 0.0);
		return oss.str();
	};

	bool firstRow = true;
	auto addRow = [&](const std::string &value) {
		table.addRow(firstRow ? label : "", value);
		firstRow = false;
	};

	for (const auto &[tileId, tileKey] : numberedKeys(*metricPtr, "tile_")) {
		const auto &tileMetric = (*metricPtr)[tileKey];
		const std::string tileName = "Tile " + std::to_string(tileId);
		if (tileMetric.contains("avg")) {
			addRow(formatStats(tileName, tileMetric));
		}
		for (const auto &[sensorNumber, sensorKey] : numberedKeys(tileMetric, "sensor_")) {
			addRow(formatStats(tileName + " Sensor " + std::to_string(sensorNumber), tileMetric[sensorKey]));
		}
	}

	if (firstRow) {
		table.addRow(label, "N/A");
	}
}

/**
 * @brief Add per-tile range rows to the table
 *
 * Adds one "Tile <id>: <min> - <max>" row per tile_<id> object that holds a numeric min and
 * max, in tile order; as in addPerTileMetricRows(), only the first row carries the label. A
 * single N/A row is added instead when the path is missing or holds no such tile entry.
 *
 * @param [in,out] table TableBuilder to add rows to
 * @param [in] json JSON object containing device statistics
 * @param [in] label The label for the metric
 * @param [in] path Vector of keys representing the path to the per-tile range objects
 * @param [in] precision Decimal places for formatting (default: 0)
 */
void StatsTextPrinter::addPerTileRangeRows(TableBuilder &table, const nlohmann::ordered_json &json,
										   const std::string &label, const std::vector<std::string> &path,
										   int precision)
{
	using TileEntry = std::pair<uint32_t, const nlohmann::ordered_json *>;
	std::vector<TileEntry> tiles;
	if (const nlohmann::ordered_json *metric = getNestedJson(json, path); metric != nullptr && metric->is_object()) {
		constexpr std::string_view tilePrefix = "tile_";
		for (auto it = metric->begin(); it != metric->end(); ++it) {
			const std::string_view key = it.key();
			if (!key.starts_with(tilePrefix)) {
				continue;
			}
			const std::string_view digits = key.substr(tilePrefix.size());
			const char *digitsEnd = std::to_address(digits.end());
			uint32_t tileId = 0;
			const auto [parsedEnd, ec] = std::from_chars(digits.data(), digitsEnd, tileId);
			if (ec == std::errc{} && parsedEnd == digitsEnd) {
				tiles.emplace_back(tileId, &it.value());
			}
		}
	}
	std::ranges::sort(tiles, {}, &TileEntry::first);

	bool firstTile = true;
	for (const auto &[tileId, range] : tiles) {
		if (!range->is_object()) {
			continue;
		}
		const auto minIt = range->find("min");
		const auto maxIt = range->find("max");
		if (minIt == range->end() || maxIt == range->end() || !minIt->is_number() || !maxIt->is_number()) {
			continue;
		}

		std::ostringstream oss;
		oss << std::fixed << std::setprecision(precision);
		oss << "Tile " << tileId << ": " << minIt->get<double>() << " - " << maxIt->get<double>();

		if (firstTile) {
			table.addRow(label, oss.str());
			firstTile = false;
		} else {
			table.addRow("", oss.str());
		}
	}

	if (firstTile) {
		table.addRow(label, "N/A");
	}
}

/**
 * @brief Add per-fan metric rows to the table.
 *
 * Expects JSON keys in the form fan_<id>, each with avg/min/max/current fields.
 *
 * @param [in,out] table TableBuilder to add rows to.
 * @param [in] json JSON object containing device statistics.
 * @param [in] label Row label for the metric.
 * @param [in] path Nested JSON path to the metric object.
 * @param [in] precision Decimal places for formatting values.
 */
void StatsTextPrinter::addPerFanMetricRows(TableBuilder &table, const nlohmann::ordered_json &json,
										   const std::string &label, const std::vector<std::string> &path,
										   int precision)
{
	const nlohmann::ordered_json *metricPtr = getNestedJson(json, path);
	if (metricPtr == nullptr) {
		table.addRow(label, "N/A");
		return;
	}

	const auto &metric = *metricPtr;
	if (!metric.is_object() || metric.empty()) {
		table.addRow(label, "N/A");
		return;
	}

	std::vector<uint32_t> fanIds;
	const std::string fanPrefix = "fan_";
	for (auto it = metric.begin(); it != metric.end(); ++it) {
		const std::string &key = it.key();
		if (key.find(fanPrefix) == 0) {
			try {
				uint32_t fanId = static_cast<uint32_t>(std::stoi(key.substr(fanPrefix.length())));
				fanIds.push_back(fanId);
			} catch (...) {
				continue;
			}
		}
	}

	if (fanIds.empty()) {
		table.addRow(label, "N/A");
		return;
	}

	std::sort(fanIds.begin(), fanIds.end());

	bool firstFan = true;
	for (uint32_t fanId : fanIds) {
		std::string fanKey = fanPrefix + std::to_string(fanId);
		const auto &fanMetric = metric[fanKey];
		double value = 0.0;
		if (fanMetric.is_object()) {
			value = fanMetric.value("current", 0.0);
		} else if (fanMetric.is_number()) {
			value = fanMetric.get<double>();
		} else {
			continue;
		}

		std::ostringstream oss;
		oss << std::fixed << std::setprecision(precision);
		oss << "Fan " << fanId << ": " << value << "%";

		if (firstFan) {
			table.addRow(label, oss.str());
			firstFan = false;
		} else {
			table.addRow("", oss.str());
		}
	}

	if (firstFan) {
		table.addRow(label, "N/A");
	}
}

/**
 * @brief Add a single metric row with summary statistics to the table
 *
 * This function extracts a metric's summary statistics (avg, min, max, current)
 * from the JSON data and adds a single row to the table showing all four values.
 * If the metric is missing or not a valid object, it adds "N/A" instead.
 *
 * @param [in,out] table TableBuilder to add the row to
 * @param [in] deviceJson JSON object containing device statistics
 * @param [in] label The label for the metric row
 * @param [in] path Vector of keys representing the path to the metric data
 */
void StatsTextPrinter::addMetricRow(TableBuilder &table, const nlohmann::ordered_json &deviceJson,
									const std::string &label, const std::vector<std::string> &path)
{
	TRACING();
	const nlohmann::ordered_json *metricPtr = getNestedJson(deviceJson, path);
	if (metricPtr == nullptr) {
		table.addRow(label, "N/A");
		return;
	}

	const auto &metric = *metricPtr;
	if (!metric.is_object()) {
		table.addRow(label, "N/A");
		return;
	}

	double avg = metric.value("avg", 0.0);
	double min = metric.value("min", 0.0);
	double max = metric.value("max", 0.0);
	double current = metric.value("current", 0.0);

	std::ostringstream oss;
	oss << std::fixed << std::setprecision(2);
	oss << "avg: " << avg << ", min: " << min << ", max: " << max << ", current: " << current;
	table.addRow(label, oss.str());
}

/**
 * @brief Add engine instance utilization rows to the table
 *
 * This function displays utilization data for multiple engine instances of a given
 * type. It extracts engine data from JSON (keyed as "engine_0", "engine_1", etc.),
 * formats the current utilization value for each instance, and concatenates them
 * into a comma-separated list like "Engine 0: 45.2, Engine 1: 67.8".
 *
 * @param [in,out] table TableBuilder to add the row to
 * @param [in] deviceJson JSON object containing device statistics
 * @param [in] label The label for the engine instances row
 * @param [in] path Vector of keys representing the path to the engine data
 */
void StatsTextPrinter::addEngineInstanceRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson,
											 const std::string &label, const std::vector<std::string> &path)
{
	TRACING();
	const nlohmann::ordered_json *enginesPtr = getNestedJson(deviceJson, path);
	if (enginesPtr == nullptr) {
		table.addRow(label, "N/A");
		return;
	}

	const auto &enginesJson = *enginesPtr;
	if (!enginesJson.is_object() || enginesJson.empty()) {
		table.addRow(label, "N/A");
		return;
	}

	std::ostringstream oss;
	bool first = true;
	const std::string enginePrefix = "engine_";

	for (auto it = enginesJson.begin(); it != enginesJson.end(); ++it) {
		const std::string &engineKey = it.key();
		const auto &engineMetric = it.value();

		if (!engineMetric.is_object()) {
			continue;
		}

		// Extract engine index from key (e.g., "engine_0" -> 0)
		if (engineKey.find(enginePrefix) == 0) {
			std::string indexStr = engineKey.substr(enginePrefix.length());
			uint32_t engineIndex = 0;
			try {
				engineIndex = static_cast<uint32_t>(std::stoi(indexStr));
			} catch (...) {
				continue;
			}

			if (!first) {
				oss << ", ";
			}
			first = false;

			double current = engineMetric.value("current", 0.0);
			oss << "Engine " << engineIndex << ": " << std::fixed << std::setprecision(1) << current;
		}
	}

	if (first) {
		table.addRow(label, "N/A");
	} else {
		table.addRow(label, oss.str());
	}
}

/**
 * @brief Add RAS error counter rows to the table
 *
 * This function adds RAS (Reliability, Availability, Serviceability) error
 * counter rows to the table. For each error category, it shows tile-level
 * counts and total counts in the format: "Tile 0: value, total: value"
 *
 * @param [in,out] table TableBuilder to add rows to
 * @param [in] deviceJson JSON object containing device statistics with RAS data
 */
void StatsTextPrinter::addRasCounterRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson)
{
	TRACING();
	if (!deviceJson.contains("ras_errors")) {
		return;
	}

	auto &rasJson = deviceJson["ras_errors"];

	// Each experimental RAS category is shown split into correctable and
	// uncorrectable rows, matching the categories and counts reported by
	// zello_sysman.
	auto addRasCategory = [&](const std::string &jsonKey, const std::string &errorType = "") {
		std::string displayName = jsonKey;
		if (errorType == "correctable") {
			displayName += " Correctable";
		} else if (errorType == "uncorrectable") {
			displayName += " Uncorrectable";
		}

		if (!rasJson.contains(jsonKey)) {
			table.addRow(displayName, "Tile 0: N/A, total: N/A");
			return;
		}

		auto &categoryJson = rasJson[jsonKey];
		std::ostringstream oss;

		uint64_t totalValue = 0;

		if (errorType == "correctable") {
			totalValue = categoryJson.value("correctable_total", 0);
		} else if (errorType == "uncorrectable") {
			totalValue = categoryJson.value("uncorrectable_total", 0);
		} else {
			totalValue = categoryJson.value("total", 0);
		}

		if (categoryJson.contains("tiles") && categoryJson["tiles"].is_object()) {
			auto &tilesJson = categoryJson["tiles"];
			bool first = true;

			std::vector<uint32_t> tileIds;
			for (auto it = tilesJson.begin(); it != tilesJson.end(); ++it) {
				const std::string &tileKey = it.key();
				if (tileKey.find("tile_") == 0) {
					try {
						uint32_t tileId = static_cast<uint32_t>(std::stoul(tileKey.substr(5)));
						tileIds.push_back(tileId);
					} catch (...) {
						continue;
					}
				}
			}
			std::sort(tileIds.begin(), tileIds.end());

			for (uint32_t tileId : tileIds) {
				std::string tileKey = makeTileKey(tileId);
				auto &tileData = tilesJson[tileKey];

				uint64_t tileValue = 0;
				if (errorType == "correctable") {
					tileValue = tileData.value("correctable", 0);
				} else if (errorType == "uncorrectable") {
					tileValue = tileData.value("uncorrectable", 0);
				} else {
					tileValue = tileData.value("total", 0);
				}

				if (!first) {
					oss << ", ";
				}
				first = false;
				oss << "Tile " << tileId << ": " << tileValue;
			}

			if (!first) {
				oss << ", total: " << totalValue;
			} else {
				oss << "Tile 0: N/A, total: " << totalValue;
			}
		} else {
			oss << "Tile 0: " << totalValue << ", total: " << totalValue;
		}

		table.addRow(displayName, oss.str());
	};

	for (const auto &categoryInfo : RAS_CATEGORIES) {
		if (!rasJson.contains(categoryInfo.name)) {
			continue;
		}
		addRasCategory(categoryInfo.name, "correctable");
		addRasCategory(categoryInfo.name, "uncorrectable");
	}
}

void StatsTextPrinter::addProcessUtilRows(TableBuilder &table, const nlohmann::ordered_json &deviceJson)
{
	TRACING();
	if (!deviceJson.contains("processes") || deviceJson["processes"].empty()) {
		return;
	}

	bool firstRow = true;
	for (const auto &proc : deviceJson["processes"]) {
		std::string utils;
		for (const auto &[jsonKey, label, field] : PROC_UTIL_FIELDS) {
			const std::string key{jsonKey};
			if (!proc.contains(key) || proc[key].is_null()) {
				continue;
			}
			if (!utils.empty()) {
				utils += ", ";
			}
			utils += xpum::compat::format("{}: {:.1f}", label, proc[key].get<float>());
		}

		// Label only the first row so consecutive PIDs read as one block in the table.
		table.addRow(firstRow ? "Process Util (%)" : "",
					 xpum::compat::format("PID {} ({}): {}", proc.value("pid", 0U), proc.value("name", std::string{}),
										  utils.empty() ? std::string{"N/A"} : utils));
		firstRow = false;
	}
}

static std::unordered_map<statsCmdType, statsCmdStruct> statsCmds = {
	{statsCmdType::STATS_HELP, {}},
	{statsCmdType::STATS_JSON, {}},
	{statsCmdType::STATS_DEVICE, {}},
	{statsCmdType::STATS_EU, {.func = &cmdStats::eu, .driver = DriverMode::NoEngines}},
	{statsCmdType::STATS_RAS, {.func = &cmdStats::ras}},
	{statsCmdType::STATS_SAMPLES, {}},
	{statsCmdType::STATS_INTERVAL, {}},
	{statsCmdType::STATS_LIST_OFFLINE_PAGES, {}},
};

/**
 * @brief Adds help commands to the provided help list.
 *
 * @param helpList A pointer to a list of help commands.
 */
void cmdStats::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.push_back(helpCmd(TITLE, "List the GPU statistics"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Usage: %s stats [Options]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId] -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress] -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId] -e", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress] -e", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId] -e -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress] -e -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId] -r", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress] -r", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [deviceId] -r -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s stats -d [pciBdfAddress] -r -j", progName.c_str()));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Options:"));
	helpList.push_back(helpCmd(HEADING, "-h,--help                   Print this help message and exit"));
	helpList.push_back(helpCmd(HEADING, "-j,--json                   Print result in JSON format"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(HEADING, "--device,--id               The device ID or PCI BDF address to query"));
	helpList.push_back(helpCmd(HEADING, "-e,--eu                     Show EU metrics"));
	helpList.push_back(helpCmd(HEADING, "-r,--ras                    Show RAS error metrics"));
	helpList.push_back(
		helpCmd(HEADING, "--list-offline-pages        List offline memory pages (exclusive, no other stats)"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(
		helpCmd(HEADING, "--samples                   Number of samples to collect (minimum 1, default: 2)"));
	helpList.push_back(
		helpCmd(HEADING, "--interval                  Sampling interval in milliseconds (default: 100)"));

	printHelp(helpList, helpType);
	helpList.clear();
}

/**
 * @brief Retrieves and displays execution unit (EU) statistics for the device
 *
 * This function collects and presents statistics related to execution units,
 * which are the core compute elements in Intel GPUs. EU statistics include
 * utilization, stall rates, and execution efficiency metrics.
 *
 * @param d Pointer to device information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful operation
 */
ze_result_t cmdStats::eu(UNUSED devInfo *d)
{
	TRACING();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Retrieves and displays Reliability, Availability, and Serviceability (RAS) statistics
 *
 * This function collects RAS-related statistics including error counts,
 * correctable/uncorrectable error rates, and other reliability metrics
 * that help assess the health and stability of the GPU device.
 *
 * @param d Pointer to device information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful operation
 */
ze_result_t cmdStats::ras(UNUSED devInfo *d)
{
	TRACING();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Lists offline memory pages for a device
 *
 * This function queries the full list of offline memory pages from the HAL
 * and populates a JSON object with the page addresses and sizes.
 *
 * @param [in] device Pointer to device information structure
 * @param [out] deviceJson JSON object to populate with offline page data
 * @return ze_result_t ZE_RESULT_SUCCESS on successful operation
 */
ze_result_t cmdStats::listOfflinePages(devInfo *device, nlohmann::ordered_json &deviceJson)
{
	TRACING();
	if (device == nullptr || device->dev == nullptr) {
		ERR("Invalid device reference.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto *dev = device->dev;
	deviceJson["device_index"] = device->index;
	deviceJson["pci_bdf"] = dev->getBDFStr();

	uint32_t count = 0;
	std::vector<memPageOfflineInfo> pages;
	ze_result_t result = dev->getPageOffline()->getDeviceMemoryPageOfflineState(&count, &pages);
	if (result != ZE_RESULT_SUCCESS) {
		// Reporting is the caller's job: it distinguishes "unsupported" (a capability
		// answer, summarised once) from a genuine fault, and annotates deviceJson for
		// JSON consumers. device_index / pci_bdf above are already set for that use.
		return result;
	}

	deviceJson["offline_page_count"] = count;
	auto &pagesJson = deviceJson["offline_pages"];
	pagesJson = nlohmann::ordered_json::array();
	for (const auto &page : pages) {
		nlohmann::ordered_json pageJson;
		pageJson["address"] = xpum::compat::format("0x{:016X}", page.pageAddress);
		pageJson["size"] = page.pageSize;
		pagesJson.push_back(pageJson);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Annotate a device entry whose offline-page query failed
 *
 * Adds the failure to @p deviceJson instead of dropping the device, so JSON output
 * covers every requested device and a consumer can tell "reporting unavailable" apart
 * from "zero offline pages" — the two are indistinguishable if the entry is omitted.
 *
 * "supported" is added only when pageOfflineUnavailable() holds: a genuine fault
 * (lost device, bad argument) says nothing about whether the feature exists, and
 * claiming otherwise would mislead.
 *
 * @param [in] result Non-success status returned for this device
 * @param [in,out] deviceJson Device entry to annotate; device_index / pci_bdf are
 *                            already present from listOfflinePages()
 */
void cmdStats::annotateOfflinePagesFailure(ze_result_t result, nlohmann::ordered_json &deviceJson)
{
	if (result == ZE_RESULT_SUCCESS) {
		return;
	}
	if (pageOfflineUnavailable(result)) {
		deviceJson["supported"] = false;
	}
	deviceJson["error"] = l0_error_to_string(result);
	deviceJson["error_code"] = xpum::compat::format("0x{:X}", result);
}

/**
 * @brief Fold per-device offline-page results into an exit status and one notice
 *
 * An unavailable capability (see pageOfflineUnavailable()) is a statement about the
 * device, kernel or driver rather than a per-device fault, so it is summarised once for
 * the whole command instead of once per device.
 *
 * @param [in] deviceResults Status for each queried device, in query order
 * @return OfflinePagesOutcome exit status plus the notice to emit (empty if none)
 */
OfflinePagesOutcome cmdStats::summarizeOfflinePages(const std::vector<ze_result_t> &deviceResults)
{
	OfflinePagesOutcome outcome;

	const auto failed = [](ze_result_t result) { return result != ZE_RESULT_SUCCESS; };
	if (const auto failure = std::ranges::find_if(deviceResults, failed); failure != deviceResults.end()) {
		outcome.exitResult = *failure;
	}

	const auto firstUnavailable = std::ranges::find_if(deviceResults, pageOfflineUnavailable);
	if (firstUnavailable == deviceResults.end()) {
		return outcome;
	}

	const auto unavailableCount = static_cast<size_t>(std::ranges::count_if(deviceResults, pageOfflineUnavailable));
	if (unavailableCount == deviceResults.size()) {
		// Every device agreed, so report the capability once and include the status code
		// so the outcome stays diagnosable without enabling debug logging. Devices on one
		// host share a driver and kernel, so the first device's code stands for all of them.
		outcome.summaryMessage =
			xpum::compat::format("Offline memory page reporting is not supported on this device or driver: "
								 "0x{:X} ({}).\n",
								 *firstUnavailable, l0_error_to_string(*firstUnavailable));
	} else {
		outcome.summaryMessage =
			xpum::compat::format("Offline memory page reporting is not supported on {} of {} selected devices.\n",
								 unavailableCount, deviceResults.size());
	}

	return outcome;
}

/**
 * @brief Query and report offline memory pages for every selected device
 *
 * Drives the exclusive --list-offline-pages path: queries each device, annotates
 * failures for JSON consumers, prints per-device tables in text mode, and folds the
 * per-device statuses into a single notice plus an exit status.
 *
 * @param [in] deviceList Devices selected on the command line
 * @param [in] printer Printer used to render output
 * @param [in] jsonMode True when -j was given, so output is one JSON document
 * @return ze_result_t ZE_RESULT_SUCCESS only when every device succeeded
 */
ze_result_t cmdStats::runListOfflinePages(std::vector<devInfo> &deviceList, Printer *printer, bool jsonMode)
{
	const bool collectMultiple = (deviceList.size() > 1);
	nlohmann::ordered_json outputJson;
	if (jsonMode && collectMultiple) {
		outputJson = nlohmann::ordered_json::array();
	}

	std::vector<ze_result_t> deviceResults;
	deviceResults.reserve(deviceList.size());

	for (auto &device : deviceList) {
		nlohmann::ordered_json deviceJson;
		const ze_result_t result = listOfflinePages(&device, deviceJson);
		deviceResults.push_back(result);

		if (result != ZE_RESULT_SUCCESS) {
			annotateOfflinePagesFailure(result, deviceJson);
			// An unavailable capability is summarised once after the loop; anything else is a
			// real fault and is worth naming the device it happened on.
			if (!pageOfflineUnavailable(result)) {
				ERR("Failed to list offline pages for device {}: 0x{:X} ({})\n", device.index, result,
					l0_error_to_string(result));
			}
		}

		if (jsonMode) {
			if (collectMultiple) {
				outputJson.push_back(deviceJson);
			} else {
				outputJson = deviceJson;
			}
		} else if (result == ZE_RESULT_SUCCESS) {
			printer->print(&deviceJson);
		}
	}

	const OfflinePagesOutcome outcome = summarizeOfflinePages(deviceResults);
	if (!outcome.summaryMessage.empty()) {
		ERR("{}", outcome.summaryMessage.c_str());
	}

	if (jsonMode) {
		printer->print(&outputJson);
	}
	return outcome.exitResult;
}

/**
 * @brief Print offline memory pages table for a single device
 *
 * This function renders a formatted table listing all offline memory pages
 * for a single device. It prints a header line showing the device index,
 * PCI BDF address, and total offline page count. If pages are present,
 * a two-column table (Address, Size) is printed using TableBuilder.
 * If no offline pages exist, a message indicating none were found is printed.
 *
 * @param [in] deviceJson JSON object containing device index, PCI BDF,
 *                        offline_page_count, and offline_pages array
 */
void OfflinePagesTextPrinter::printOfflinePagesTable(const nlohmann::ordered_json &deviceJson)
{
	uint32_t deviceIndex = deviceJson.value("device_index", 0);
	std::string pciBdf = deviceJson.value("pci_bdf", "N/A");
	uint32_t count = deviceJson.value("offline_page_count", 0);

	PRINT("Device {} ({}) - Offline Memory Pages: {}\n\n", deviceIndex, pciBdf.c_str(), count);

	if (count == 0 || !deviceJson.contains("offline_pages") || deviceJson["offline_pages"].empty()) {
		PRINT("No offline memory pages found.\n");
		return;
	}

	TableBuilder table;
	table.addColumn("Address", 20, Align::Left).addColumn("Size (bytes)", 20, Align::Left);
	for (const auto &page : deviceJson["offline_pages"]) {
		table.addRow(page.value("address", "N/A"), std::to_string(page.value("size", static_cast<uint32_t>(0))));
	}
	PRINT("{}", table.toString().c_str());
}

/**
 * @brief Print offline memory pages in text format
 *
 * Implements the Printer interface for rendering offline memory page data as
 * formatted text tables. Handles both single-device and multi-device output:
 * if the JSON object is an array, it iterates through each device entry and
 * prints a separate table for each one; otherwise it prints a single table.
 *
 * @param [in] jsonObj JSON object or array containing offline page data to print
 */
void OfflinePagesTextPrinter::print(nlohmann::ordered_json *jsonObj)
{
	TRACING();
	if (jsonObj == nullptr)
		return;

	if (jsonObj->is_array()) {
		for (auto &deviceJson : *jsonObj) {
			printOfflinePagesTable(deviceJson);
			PRINT("\n");
		}
	} else {
		printOfflinePagesTable(*jsonObj);
	}
}

namespace {

using StatsCmdMap = std::unordered_map<statsCmdType, statsCmdStruct>;

/// Clears @p cmds and declares stats' options on @p sub, bound into it. run() and needs() share it.
void declareOptions(CLI::App &sub, StatsCmdMap &cmds)
{
	for (auto &[k, v] : cmds) {
		v.enabled = false;
		v.val.clear();
	}
	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", cmds[STATS_JSON].enabled, "Print result in JSON format");
	sub.add_option("-d,--device,--id", cmds[STATS_DEVICE].val,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1)")
		->each([&cmds](const std::string &) { cmds[STATS_DEVICE].enabled = true; });
	sub.add_flag("-e,--eu", cmds[STATS_EU].enabled, "Show EU statistics");
	sub.add_flag("-r,--ras", cmds[STATS_RAS].enabled, "Show RAS error statistics");
	sub.add_option("--samples", cmds[STATS_SAMPLES].val, "Number of samples to collect (minimum 1, default: 2)")
		->each([&cmds](const std::string &) { cmds[STATS_SAMPLES].enabled = true; });
	sub.add_option("--interval", cmds[STATS_INTERVAL].val, "Sampling interval in milliseconds")
		->each([&cmds](const std::string &) { cmds[STATS_INTERVAL].enabled = true; });
	sub.add_flag("--list-offline-pages", cmds[STATS_LIST_OFFLINE_PAGES].enabled,
				 "List offline memory pages (exclusive; cannot be combined with other stats options)");
}

} // namespace

/**
 * @brief stats is sysman-only unless --eu asks for the EU metrics, which need the compute runtime.
 *
 * --eu is attempted whatever the privileges look like; a notice follows when it yields nothing.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  @p cmdArgs does not parse; run() reports why.
 * @retval planFromOptions()             Otherwise: --eu needs Full (see statsCmds).
 */
CommandPlan cmdStats::needs(std::span<char *const> cmdArgs) const
{
	StatsCmdMap parsed = statsCmds;
	CLI::App sub;
	declareOptions(sub, parsed);
	if (!parsesCleanly(sub, cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	return planFromOptions(parsed);
}

/**
 * @brief Executes the stats run.
 *
 * @return int Returns 0 on success.
 */
int cmdStats::run(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;
	ze_result_t result;

	CLI::App sub{"Show GPU statistics", "stats"};
	declareOptions(sub, statsCmds);

	try {
		sub.parse(args->argc - 1, args->argv + 1);
	} catch (const CLI::CallForHelp &) {
		help();
		return ZE_RESULT_SUCCESS;
	} catch (const CLI::ParseError &e) {
		ERR("{}", e.what());
		ERR("Run with --help for more information.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (statsCmds[STATS_LIST_OFFLINE_PAGES].enabled) {
		static const std::pair<statsCmdType, const char *> conflictingOpts[] = {
			{STATS_SAMPLES, "--samples"},
			{STATS_INTERVAL, "--interval"},
			{STATS_EU, "--eu"},
			{STATS_RAS, "--ras"},
		};
		for (const auto &[cmdType, optName] : conflictingOpts) {
			if (statsCmds[cmdType].enabled) {
				ERR("{} cannot be used with --list-offline-pages.\n", optName);
				return ZE_RESULT_ERROR_INVALID_ARGUMENT;
			}
		}
	}

	result = args->sm.findDevice(statsCmds[STATS_DEVICE].val.c_str(), &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'.\n", statsCmds[STATS_DEVICE].val.c_str());
		return result;
	}

	if (deviceList.empty()) {
		ERR("No devices found.\n");
		return ZE_RESULT_ERROR_DEVICE_LOST;
	}

	size_t sampleCount = DEFAULT_SAMPLE_COUNT;
	if (statsCmds[STATS_SAMPLES].enabled && !statsCmds[STATS_SAMPLES].val.empty()) {
		try {
			size_t parsed = static_cast<size_t>(std::stoull(statsCmds[STATS_SAMPLES].val));
			// --samples is the number of user-requested readings; the documented
			// minimum is 1. Delta-based metrics need two raw readings to form one
			// utilization/bandwidth value, but that is an internal detail handled
			// by clamping to >=2 in collectDeviceStats() (see actualSampleCount).
			// Rejecting --samples 1 here would break the single-shot stats
			// workflow that the api_stats_* validation tests rely on.
			if (parsed < 1) {
				ERR("Sample count must be at least 1.\n");
				return ZE_RESULT_ERROR_INVALID_ARGUMENT;
			}
			sampleCount = parsed;
		} catch (const std::exception &) {
			ERR("Invalid samples value: '{}'. Must be a positive integer.\n", statsCmds[STATS_SAMPLES].val.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	std::chrono::milliseconds sampleInterval = DEFAULT_SAMPLE_INTERVAL;
	if (statsCmds[STATS_INTERVAL].enabled && !statsCmds[STATS_INTERVAL].val.empty()) {
		try {
			long long parsed = std::stoll(statsCmds[STATS_INTERVAL].val);
			if (parsed < 1) {
				ERR("Interval must be at least 1 millisecond.\n");
				return ZE_RESULT_ERROR_INVALID_ARGUMENT;
			}
			sampleInterval = std::chrono::milliseconds{parsed};
		} catch (const std::exception &) {
			ERR("Invalid interval value: '{}'. Must be a positive integer (milliseconds).\n",
				statsCmds[STATS_INTERVAL].val.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	std::unique_ptr<Printer> printer;
	if (statsCmds[STATS_JSON].enabled) {
		printer = std::make_unique<JsonPrinter>();
	} else if (statsCmds[STATS_LIST_OFFLINE_PAGES].enabled) {
		printer = std::make_unique<OfflinePagesTextPrinter>();
	} else {
		printer = std::make_unique<StatsTextPrinter>();
	}

	nlohmann::ordered_json outputJson;
	bool collectMultiple = (deviceList.size() > 1);

	if (collectMultiple && statsCmds[STATS_JSON].enabled) {
		outputJson = nlohmann::ordered_json::array();
	}

	if (statsCmds[STATS_LIST_OFFLINE_PAGES].enabled) {
		return runListOfflinePages(deviceList, printer.get(), statsCmds[STATS_JSON].enabled);
	}

	// Each device samples over its own window; running them concurrently makes the command take
	// one device's sampling time instead of the sum. Results are printed in device order.
	const bool collectRas = statsCmds[STATS_RAS].enabled;
	const bool collectEu = statsCmds[STATS_EU].enabled;
	std::vector<std::future<DeviceStatsResult>> deviceFutures;
	deviceFutures.reserve(deviceList.size());
	for (auto &device : deviceList) {
		deviceFutures.push_back(std::async(
			std::launch::async, [&device, sampleCount, sampleInterval, collectRas, collectEu]() -> DeviceStatsResult {
				DeviceMetrics metrics;
				DeviceStatsResult out;
				out.status = collectDeviceStats(&device, sampleCount, sampleInterval, metrics, out.deviceJson,
												collectRas, collectEu);
				return out;
			}));
	}

	for (std::size_t i = 0; i < deviceList.size(); ++i) {
		auto [status, deviceJson] = deviceFutures[i].get();
		if (status != ZE_RESULT_SUCCESS) {
			ERR("Failed to collect stats for device {}.\n", deviceList[i].index);
			continue;
		}

		if (statsCmds[STATS_JSON].enabled) {
			if (collectMultiple) {
				outputJson.push_back(deviceJson);
			} else {
				outputJson = deviceJson;
			}
		} else {
			printer->print(&deviceJson);
		}
	}

	if (statsCmds[STATS_JSON].enabled) {
		printer->print(&outputJson);
	}

	return ZE_RESULT_SUCCESS;
}
