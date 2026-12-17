/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_config.h"
#include "absent.h"
#include "printer.h"
#include "debug.h"
#include <CLI/CLI.hpp>
#include "table_builder.h"
#include "bdf.h"
#include <assert.h>
#include <ecc.h>
#include <fabric.h>
#include <fan.h>
#include <osvf.h>
#include <ras.h>
#include <vf.h>
#include <charconv>
#include "utility/compat/format.h"
#include "utility/text.h"
#include "utility/units/units.h"
#include "utility/watchdog/watchdog.h"
#include <frequency.h>
#include <nlohmann/json.hpp>
#include <power.h>
#include <scheduler.h>
#include <standby.h>
#include <stdexcept>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cinttypes>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>

// Sysman limits are int32_t milliwatts: a whole number of watts fits, truncated.
constexpr int mwToW(int32_t mw)
{
	return static_cast<int>(xpum::units::powerCast<xpum::units::Watts>(xpum::units::Milliwatts{mw}).count());
}

// Fan curve input limits
constexpr uint32_t FAN_CURVE_TEMP_MIN_C = 0;
constexpr uint32_t FAN_CURVE_TEMP_MAX_C = 150;
constexpr int32_t FAN_CURVE_RPM_MIN = 0;
constexpr int32_t FAN_CURVE_RPM_MAX = 20000;

// Scheduler time limits in microseconds
constexpr uint64_t SCHEDULER_TIME_MIN = 5000;
constexpr uint64_t SCHEDULER_TIME_MAX = 100000000;

namespace {

/** @brief A value that `--set-health-status` accepts, and the health status it sets. */
struct SettableHealthStatus
{
	std::string_view name;				   /**< Value as the help text lists it. */
	zes_device_health_status_ext_t status; /**< Health status passed to the driver. */
};

/**
 * @brief The values `--set-health-status` accepts, in help-text order.
 *
 * The Level Zero enum also has a failed state, but the Xe kernel driver documents only ok, warning and critical for
 * its gpu_health file and rejects "failed".
 */
constexpr std::array<SettableHealthStatus, 3> SETTABLE_HEALTH_STATUSES{{
	{"ok", ZES_DEVICE_HEALTH_STATUS_EXT_OK},
	{"warning", ZES_DEVICE_HEALTH_STATUS_EXT_WARNING},
	{"critical", ZES_DEVICE_HEALTH_STATUS_EXT_CRITICAL},
}};

/**
 * @brief Lists the values `--set-health-status` accepts.
 *
 * @param[in] separator Text to put between two values, e.g. "|" or ", ".
 * @return The names in SETTABLE_HEALTH_STATUSES, in order, e.g. "ok|warning|critical".
 */
std::string settableHealthStatusList(std::string_view separator)
{
	std::string list;
	for (const SettableHealthStatus &entry : SETTABLE_HEALTH_STATUSES) {
		if (!list.empty()) {
			list += separator;
		}
		list += entry.name;
	}
	return list;
}

/**
 * @brief Reports a value that `--set-health-status` does not accept.
 *
 * @param[in] value The value that was given.
 * @return ZE_RESULT_ERROR_INVALID_ARGUMENT, for the caller to return.
 */
ze_result_t rejectHealthStatus(std::string_view value)
{
	ERR("Invalid health status '{}'. Valid values are: {}.\n", value, settableHealthStatusList(", "));
	return ZE_RESULT_ERROR_INVALID_ARGUMENT;
}

} // namespace

static std::unordered_map<configCmdType, configCmdStruct> configCmds = {
	{configCmdType::CONFIGHELP, {}},
	{configCmdType::CONFIGJSON, {}},
	{configCmdType::CONFIGDEVICE, {}},
	{configCmdType::TILE, {}},
	{configCmdType::SET_HEALTH_STATUS, {.func = &cmdConfig::setHealthStatus}},
	{configCmdType::FREQUENCYRANGE, {.func = &cmdConfig::setFrequencyRange, .canRunOnIGPU = true}},
	{configCmdType::FREQUENCYLOCK, {.func = &cmdConfig::setFrequencyLock, .canRunOnIGPU = true}},
	{configCmdType::RESETFREQUENCYRANGE, {.func = &cmdConfig::resetFrequencyRange, .canRunOnIGPU = true}},
	{configCmdType::POWERLIMIT, {.func = &cmdConfig::setPowerLimit}},
	{configCmdType::STANDBYMODE, {.func = &cmdConfig::setStandby}},
	{configCmdType::SCHEDULERMODE, {.func = &cmdConfig::setScheduler, .canRunOnIGPU = true}},
	{configCmdType::MEMORYECC, {.func = &cmdConfig::setMemoryEcc}},
	{configCmdType::PCIEDOWNGRADE, {.func = &cmdConfig::setPCIeGenUpdate}},
	{configCmdType::RESET, {.func = &cmdConfig::resetDevice}},
	{configCmdType::CLEARRAS, {.func = &cmdConfig::clearRasErrors}},
	{configCmdType::FANSPEED, {.func = &cmdConfig::setFanSpeed}},
	{configCmdType::FANCURVE, {.func = &cmdConfig::setFanCurve}},
	{configCmdType::FANCURVERPM, {.func = &cmdConfig::setFanCurveRpm}},
	{configCmdType::FANID, {}},
	{configCmdType::COLDRESET, {.func = &cmdConfig::coldResetDevice, .required = Privilege::Admin}},
	{configCmdType::IGNORE_GPU_USER_PROCESSES, {}},
	{configCmdType::FORCE_RESET_GPUS, {}},
	{configCmdType::POWERTYPE, {}},
};

static bool parseUint32NoThrow(const std::string &input, uint32_t &value);

/**
 * @brief Joins a vector of integers into a comma-separated string.
 *
 * @param[in] values Vector of integer values.
 * @return std::string Comma-separated list.
 */
static std::string joinUint32(const std::vector<uint32_t> &values)
{
	if (values.empty()) {
		return "";
	}
	std::ostringstream oss;
	for (size_t i = 0; i < values.size(); ++i) {
		oss << values[i];
		if (i + 1 < values.size()) {
			oss << ", ";
		}
	}
	return oss.str();
}

/**
 * @brief Joins frequency values into a rounded, deduplicated list.
 *
 * @param[in] values Frequency values in MHz.
 * @return std::string Comma-separated list of rounded frequencies.
 */
static std::string joinRoundedClocks(const std::vector<double> &values)
{
	if (values.empty()) {
		return "";
	}
	std::vector<uint32_t> rounded;
	rounded.reserve(values.size());
	for (double v : values) {
		if (v < 0) {
			continue;
		}
		rounded.push_back(static_cast<uint32_t>(std::llround(v)));
	}
	std::sort(rounded.begin(), rounded.end());
	rounded.erase(std::unique(rounded.begin(), rounded.end()), rounded.end());
	return joinUint32(rounded);
}

/**
 * @brief Gets available GPU frequency options and range for a tile.
 *
 * @param[in] d Device information.
 * @param[in] tileId Tile identifier.
 * @param[out] options Comma-separated frequency list.
 * @param[out] minFreq Minimum frequency in MHz.
 * @param[out] maxFreq Maximum frequency in MHz.
 */
static void getGpuFrequencyOptions(devInfo *d, uint32_t tileId, std::string &options, uint32_t &minFreq,
								   uint32_t &maxFreq)
{
	options.clear();
	minFreq = 0;
	maxFreq = 0;

	frequency *fq = d->dev->getFrequency();
	if (fq == nullptr) {
		return;
	}

	std::vector<double> clocks;
	ze_result_t result = fq->getFreqAvailableClocks(tileId, clocks);
	if (result != ZE_RESULT_SUCCESS || clocks.empty()) {
		return;
	}

	options = joinRoundedClocks(clocks);

	double minVal = *std::min_element(clocks.begin(), clocks.end());
	double maxVal = *std::max_element(clocks.begin(), clocks.end());

	// Read the configured frequency range (not the hardware capability range)
	double configuredMin = 0;
	double configuredMax = 0;
	result = fq->getFreqRangeForTile(tileId, configuredMin, configuredMax);
	if (result == ZE_RESULT_SUCCESS) {
		minFreq =
			static_cast<uint32_t>(std::llround((std::fpclassify(configuredMin) != FP_ZERO) ? configuredMin : minVal));
		maxFreq =
			static_cast<uint32_t>(std::llround((std::fpclassify(configuredMax) != FP_ZERO) ? configuredMax : maxVal));
	} else {
		// Fallback to available clocks range only if configured range could not be read
		minFreq = static_cast<uint32_t>(std::llround(minVal));
		maxFreq = static_cast<uint32_t>(std::llround(maxVal));
	}

	if (minFreq > maxFreq) {
		std::swap(minFreq, maxFreq);
	}
}

/**
 * @brief Maps a tile id to a subdevice id if supported.
 *
 * @param[in] d Device information.
 * @param[in] tileId Tile identifier.
 * @return uint32_t Subdevice identifier (or tileId if mapping unavailable).
 */
static uint32_t mapTileToSubdevice(devInfo *d, uint32_t tileId)
{
	zes_device_properties_t props = {};
	props.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &props) == ZE_RESULT_SUCCESS) {
		if (props.numSubdevices == 0) {
			return tileId;
		}
	}
	zes_subdevice_exp_properties_t subdeviceProps = {};
	ze_result_t result = d->dev->getSubdeviceProperties(tileId, subdeviceProps);
	if (result == ZE_RESULT_SUCCESS) {
		return subdeviceProps.subdeviceId;
	}
	return tileId;
}

/**
 * @brief Gets scheduler mode and parameters for a tile.
 *
 * @param[in] d Device information.
 * @param[in] tileId Tile identifier.
 * @param[out] mode Scheduler mode string.
 * @param[out] interval Timeslice/timeout interval in microseconds.
 * @param[out] yieldTimeout Timeslice yield timeout in microseconds.
 */
static void getSchedulerInfo(devInfo *d, uint32_t tileId, std::string &mode, uint64_t &interval, uint64_t &yieldTimeout)
{
	mode.clear();
	interval = 0;
	yieldTimeout = 0;

	scheduler *sched = d->dev->getScheduler();
	if (sched == nullptr) {
		return;
	}

	uint32_t schedCount = sched->getSchedulerCount();
	zes_sched_handle_t *schedHandles = sched->getSchedulerHandles();
	if (schedCount == 0 || schedHandles == nullptr) {
		return;
	}

	uint32_t targetSubdeviceId = mapTileToSubdevice(d, tileId);
	zes_sched_handle_t selected = nullptr;

	for (uint32_t i = 0; i < schedCount; ++i) {
		zes_sched_properties_t props = {};
		if (sched->getProperties(schedHandles[i], &props) != ZE_RESULT_SUCCESS) {
			continue;
		}
		if (props.onSubdevice) {
			if (props.subdeviceId == targetSubdeviceId) {
				selected = schedHandles[i];
				break;
			}
		} else if (tileId == 0) {
			selected = schedHandles[i];
			break;
		}
	}

	if (selected == nullptr) {
		return;
	}

	zes_sched_mode_t schedMode = {};
	if (sched->getCurrentMode(selected, &schedMode) != ZE_RESULT_SUCCESS) {
		return;
	}

	if (schedMode == ZES_SCHED_MODE_TIMEOUT) {
		mode = "timeout";
		zes_sched_timeout_properties_t timeoutProps = {};
		if (sched->getTimeoutModeProperties(selected, false, &timeoutProps) == ZE_RESULT_SUCCESS) {
			interval = timeoutProps.watchdogTimeout;
		}
	} else if (schedMode == ZES_SCHED_MODE_TIMESLICE) {
		mode = "timeslice";
		zes_sched_timeslice_properties_t timesliceProps = {};
		if (sched->getTimesliceProperties(selected, false, &timesliceProps) == ZE_RESULT_SUCCESS) {
			interval = timesliceProps.interval;
			yieldTimeout = timesliceProps.yieldTimeout;
		}
	} else if (schedMode == ZES_SCHED_MODE_EXCLUSIVE) {
		mode = "exclusive";
	} else {
		mode = "unknown";
	}
}

/**
 * @brief Converts ECC state enum to user-friendly text.
 *
 * @param[in] state ECC state value.
 * @return std::string "enabled", "disabled", or "N/A".
 */
static std::string eccStateToString(zes_device_ecc_state_t state)
{
	if (state == ZES_DEVICE_ECC_STATE_ENABLED) {
		return "enabled";
	}

	if (state == ZES_DEVICE_ECC_STATE_DISABLED) {
		return "disabled";
	}

	return "N/A";
}

/**
 * @brief Gets current and pending memory ECC states for a device.
 *
 * A pending state is only reported when Sysman reads the ECC state and says ECC can be changed on the device. When
 * the state comes from the ECC flag of the core device properties instead, only the current state is known.
 *
 * @param[in] d Device information.
 * @param[out] current Current ECC state string: "enabled" or "disabled", or an absent value (see absent.h) when
 *                     unknown.
 * @param[out] pending Pending ECC state string: "enabled" or "disabled"; "N/A" when ECC cannot be changed or only
 *                     the ECC flag is known; the same absent value as @p current when the state is unknown.
 */
static void getMemoryEccStates(devInfo *d, std::string &current, std::string &pending)
{
	current = "N/A";
	pending = "N/A";

	ecc *eccInst = d->dev->getECC();
	if (eccInst != nullptr) {
		zes_device_ecc_properties_t state = {};
		if (eccInst->getState(d->zesDeviceHdl, &state) == ZE_RESULT_SUCCESS) {
			current = eccStateToString(state.currentState);
			// No change can be pending on a device that does not let ECC be changed.
			if (eccInst->configurable(d->zesDeviceHdl)) {
				pending = eccStateToString(state.pendingState);
			}
			return;
		}
	}

	// The property flag is the fallback; only the compute runtime sets it.
	auto zeDevProp = ze_device_properties_t{};
	const ze_result_t flagResult = d->dev->getComputeDevProps(d->deviceHdl, &zeDevProp);
	if (flagResult != ZE_RESULT_SUCCESS) {
		current = absentFor(flagResult);
		pending = current;
		return;
	}
	// The flag tells only whether ECC is on, not whether a change is pending.
	current = (zeDevProp.flags & ZE_DEVICE_PROPERTY_FLAG_ECC) ? "enabled" : "disabled";
}

/**
 * @brief Gets standby mode for a tile.
 *
 * @param[in] d Device information.
 * @param[in] tileId Tile identifier.
 * @return std::string Standby mode string.
 */
static std::string getStandbyMode(devInfo *d, uint32_t tileId)
{
	standby *sb = d->dev->getStandby();
	if (sb == nullptr) {
		return "";
	}

	uint32_t standbyCount = sb->getStandbyCount();
	zes_standby_handle_t *standbyHandles = sb->getStandbyHandles();
	if (standbyCount == 0 || standbyHandles == nullptr) {
		return "";
	}

	uint32_t targetSubdeviceId = mapTileToSubdevice(d, tileId);
	zes_standby_handle_t selected = nullptr;

	for (uint32_t i = 0; i < standbyCount; ++i) {
		zes_standby_properties_t props = {};
		if (sb->getProperties(standbyHandles[i], &props) != ZE_RESULT_SUCCESS) {
			continue;
		}
		if (props.onSubdevice) {
			if (props.subdeviceId == targetSubdeviceId) {
				selected = standbyHandles[i];
				break;
			}
		} else if (tileId == 0) {
			selected = standbyHandles[i];
			break;
		}
	}

	if (selected == nullptr) {
		return "";
	}

	zes_standby_promo_mode_t mode = {};
	if (sb->getMode(selected, &mode) != ZE_RESULT_SUCCESS) {
		return "";
	}

	if (mode == ZES_STANDBY_PROMO_MODE_DEFAULT) {
		return "default";
	}
	if (mode == ZES_STANDBY_PROMO_MODE_NEVER) {
		return "never";
	}
	return "";
}

/**
 * @brief Sets a configuration command option value and enabled state.
 *
 * @param[in] type Configuration option key.
 * @param[in] val Option value string.
 * @param[in] enabled Whether the option is enabled.
 */
void cmdConfig::setConfigOption(configCmdType type, std::string val, bool enabled)
{
	configCmds[type].val = std::move(val);
	configCmds[type].enabled = enabled;
}

/**
 * @brief Builds JSON string for device configuration output.
 *
 * @param[in] d Device information.
 * @param[in] indent Base indentation size.
 * @return std::string JSON-formatted configuration.
 */
std::string cmdConfig::buildDeviceConfigJson(devInfo *d, size_t indent)
{
	std::string eccCurrent;
	std::string eccPending;
	getMemoryEccStates(d, eccCurrent, eccPending);

	int plPackageSustain = 0;
	int plPackageBurst = 0;
	int plPackagePeak = 0;
	int plCardSustain = 0;
	int plCardBurst = 0;
	int plCardPeak = 0;
	std::string powerValidRange;
	power *pwr = d->dev->getPower();
	if (pwr != nullptr) {
		std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> domainLimits;
		pwr->getDomainLimits(domainLimits);

		auto getLimitW = [&](zes_power_domain_t domain, zes_power_level_t level) -> int {
			auto domainIt = domainLimits.find(domain);
			if (domainIt == domainLimits.end()) {
				return 0;
			}
			auto levelIt = domainIt->second.find(level);
			if (levelIt == domainIt->second.end()) {
				return 0;
			}
			return mwToW(levelIt->second);
		};

		plCardSustain = getLimitW(ZES_POWER_DOMAIN_CARD, ZES_POWER_LEVEL_SUSTAINED);
		plCardBurst = getLimitW(ZES_POWER_DOMAIN_CARD, ZES_POWER_LEVEL_BURST);
		plCardPeak = getLimitW(ZES_POWER_DOMAIN_CARD, ZES_POWER_LEVEL_PEAK);
		plPackageSustain = getLimitW(ZES_POWER_DOMAIN_PACKAGE, ZES_POWER_LEVEL_SUSTAINED);
		plPackageBurst = getLimitW(ZES_POWER_DOMAIN_PACKAGE, ZES_POWER_LEVEL_BURST);
		plPackagePeak = getLimitW(ZES_POWER_DOMAIN_PACKAGE, ZES_POWER_LEVEL_PEAK);

		pwr->getMaxPowerLimit(powerValidRange);
	}

	uint32_t tileCount = 0;
	zes_device_properties_t props = {};
	props.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &props) == ZE_RESULT_SUCCESS) {
		tileCount = props.numSubdevices;
	}
	if (tileCount == 0) {
		tileCount = 1;
	}

	nlohmann::ordered_json deviceJson;
	deviceJson["device_id"] = d->index;
	deviceJson["memory_ecc_current_state"] = forData(eccCurrent);
	deviceJson["memory_ecc_pending_state"] = forData(eccPending);
	deviceJson["pl_card_sustain"] = plCardSustain;
	deviceJson["pl_card_burst"] = plCardBurst;
	deviceJson["pl_card_peak"] = plCardPeak;
	deviceJson["pl_package_sustain"] = plPackageSustain;
	deviceJson["pl_package_burst"] = plPackageBurst;
	deviceJson["pl_package_peak"] = plPackagePeak;
	deviceJson["power_valid_range"] = powerValidRange;

	// Fan config — per-fan index
	{
		auto *fanHandler = reinterpret_cast<::fan *>(d->dev->getFan());
		nlohmann::ordered_json fansArray = nlohmann::ordered_json::array();
		if (fanHandler != nullptr) {
			uint32_t fanCount = 0;
			if (fanHandler->getFanCount(fanCount) == ZE_RESULT_SUCCESS) {
				for (uint32_t fanId = 0; fanId < fanCount; ++fanId) {
					nlohmann::ordered_json fanEntry;
					fanEntry["id"] = fanId;
					zes_fan_config_t fanCfg = {};
					if (fanHandler->getConfig(fanCfg, static_cast<int32_t>(fanId)) == ZE_RESULT_SUCCESS) {
						if (fanCfg.mode == ZES_FAN_SPEED_MODE_DEFAULT) {
							fanEntry["mode"] = "default";
						} else if (fanCfg.mode == ZES_FAN_SPEED_MODE_FIXED) {
							fanEntry["mode"] = "fixed";
							fanEntry["fixed_speed"] = fanCfg.speedFixed.speed;
							fanEntry["fixed_speed_units"] =
								(fanCfg.speedFixed.units == ZES_FAN_SPEED_UNITS_PERCENT) ? "percent" : "rpm";
						} else if (fanCfg.mode == ZES_FAN_SPEED_MODE_TABLE) {
							fanEntry["mode"] = "table";
						} else {
							fanEntry["mode"] = "N/A";
						}
					} else {
						fanEntry["mode"] = "N/A";
					}
					int32_t speedPct = -1;
					if (fanHandler->getSpeedPercentById(fanId, speedPct) == ZE_RESULT_SUCCESS && speedPct >= 0) {
						fanEntry["speed_percent"] = speedPct;
					}
					fansArray.push_back(fanEntry);
				}
			}
		}
		deviceJson["fans"] = fansArray;
	}

	nlohmann::ordered_json tileConfigArray = nlohmann::ordered_json::array();

	for (uint32_t tileId = 0; tileId < tileCount; ++tileId) {
		std::string tileIdStr = std::to_string(d->index) + "/" + std::to_string(tileId);

		std::string freqOptions;
		uint32_t minFreq = 0;
		uint32_t maxFreq = 0;
		getGpuFrequencyOptions(d, tileId, freqOptions, minFreq, maxFreq);

		// Hardware GT frequency limits: derived from the already-fetched freqOptions
		// (sorted comma-separated list), avoiding a redundant getFreqAvailableClocks call.
		uint32_t hwMinFreq = 0;
		uint32_t hwMaxFreq = 0;
		if (!freqOptions.empty()) {
			// First token = hw min, last token = hw max (list is sorted)
			size_t firstComma = freqOptions.find(',');
			std::string firstTok = freqOptions.substr(0, firstComma);
			firstTok.erase(std::remove(firstTok.begin(), firstTok.end(), ' '), firstTok.end());
			parseUint32NoThrow(firstTok, hwMinFreq);

			size_t lastComma = freqOptions.rfind(',');
			std::string lastTok = (lastComma != std::string::npos) ? freqOptions.substr(lastComma + 1) : freqOptions;
			lastTok.erase(std::remove(lastTok.begin(), lastTok.end(), ' '), lastTok.end());
			parseUint32NoThrow(lastTok, hwMaxFreq);
		}

		std::string schedulerMode;
		uint64_t schedInterval = 0;
		uint64_t schedYieldTimeout = 0;
		getSchedulerInfo(d, tileId, schedulerMode, schedInterval, schedYieldTimeout);

		std::string standbyMode = getStandbyMode(d, tileId);

		nlohmann::ordered_json tileJson;
		tileJson["compute_engine"] = "compute";
		tileJson["gpu_frequency_valid_options"] = freqOptions;
		tileJson["gpu_hw_min_freq_limit"] = hwMinFreq;
		tileJson["gpu_hw_max_freq_limit"] = hwMaxFreq;
		tileJson["max_frequency"] = maxFreq;
		tileJson["media_engine"] = "media";
		tileJson["min_frequency"] = minFreq;
		tileJson["scheduler_mode"] = schedulerMode;
		uint64_t outInterval = (schedulerMode == "timeslice") ? schedInterval : 0;
		uint64_t outYieldTimeout = (schedulerMode == "timeslice") ? schedYieldTimeout : 0;
		tileJson["scheduler_timeslice_interval"] = outInterval;
		tileJson["scheduler_timeslice_yield_timeout"] = outYieldTimeout;
		tileJson["standby_mode"] = standbyMode;
		tileJson["standby_mode_valid_options"] = "default, never";
		tileJson["tile_id"] = tileIdStr;

		tileConfigArray.push_back(tileJson);
	}

	deviceJson["tile_config_data"] = tileConfigArray;

	std::string jsonOut = jsonText(deviceJson, 4);
	if (indent == 0) {
		return jsonOut;
	}

	std::string indentStr(indent, ' ');
	std::ostringstream out;
	std::istringstream in(jsonOut);
	std::string line;
	while (std::getline(in, line)) {
		out << indentStr << line;
		if (!in.eof()) {
			out << "\n";
		}
	}
	return out.str();
}

/**
 * @brief Splits a string into tokens based on a delimiter.
 *
 * @param[in] str The string to split.
 * @param[in] delimiter The character to use as delimiter.
 *
 * @return std::vector<std::string> Vector containing the split tokens.
 */
static std::vector<std::string> split(const std::string &str, char delimiter)
{
	std::vector<std::string> tokens;
	std::stringstream ss(str);
	std::string token;
	while (std::getline(ss, token, delimiter)) {
		tokens.push_back(token);
	}
	return tokens;
}

/**
 * @brief Parses an unsigned integer from a string without throwing exceptions.
 *
 * @param[in] input String to parse.
 * @param[out] value Parsed uint32_t value.
 * @return true if parsing succeeds and consumes the full string; false otherwise.
 */
static bool parseUint32NoThrow(const std::string &input, uint32_t &value)
{
	auto result = std::from_chars(input.data(), input.data() + input.size(), value);
	return result.ec == std::errc() && result.ptr == input.data() + input.size();
}

/**
 * @brief Parses optional fan ID selection from command options.
 *
 * Supports -1 (all fans) or 0..N-1 (single fan).
 *
 * @param[out] fanId Parsed fan target ID.
 * @return ze_result_t ZE_RESULT_SUCCESS on success.
 */
ze_result_t cmdConfig::getSelectedFanId(int32_t &fanId)
{
	fanId = -1;
	if (!configCmds[configCmdType::FANID].enabled) {
		return ZE_RESULT_SUCCESS;
	}

	const std::string &fanIdStr = configCmds[configCmdType::FANID].val;
	if (fanIdStr.empty()) {
		ERR("Error: --fanid cannot be empty. Use -1 for all fans, or 0..N-1 for a single fan.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	try {
		size_t pos = 0;
		long long parsed = std::stoll(fanIdStr, &pos);
		if (pos != fanIdStr.size() || parsed < -1 || parsed > std::numeric_limits<int32_t>::max()) {
			ERR("Error: invalid --fanid '{}'. Use -1 for all fans, or 0..N-1 for a single fan.\n", fanIdStr.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		fanId = static_cast<int32_t>(parsed);
		return ZE_RESULT_SUCCESS;
	} catch (const std::exception &) {
		ERR("Error: invalid --fanid '{}'. Use -1 for all fans, or 0..N-1 for a single fan.\n", fanIdStr.c_str());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
}

/**
 * @brief Builds the config help text and prints it.
 *
 * @param[in] helpType SHORT_HELP prints the one-line summary; FULL_HELP prints the usage and options.
 */
void cmdConfig::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.push_back(helpCmd(TITLE, "Get and change the GPU settings"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Usage: %s config [Options]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] --set-health-status %s", progName.c_str(),
							   settableHealthStatusList("|").c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s config --device [deviceId] [--tile tileId] --frequencyrange [minFrequency,maxFrequency]",
				progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] [--tile tileId] --frequencylock [frequency]",
							   progName.c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s config --device [deviceId] [--tile tileId] --resetfrequencyrange", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] --standby [standbyMode]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] [--tile tileId] --scheduler [schedulerMode]",
							   progName.c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s config --device [deviceId] --memoryecc [0|1] 0:disable; 1:enable", progName.c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s config --device [deviceId] --pciedowngrade [0|1] 0:disable; 1:enable", progName.c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s config --device [deviceId] [--fanid <id|-1>] --fanspeed [value] 0-100(percent);default",
				progName.c_str()));
	helpList.push_back(helpCmd(
		HEADING,
		"%s config --device [deviceId] [--fanid <id|-1>] --fancurve [curve] temp:speed pairs, e.g. 40:25,60:50,80:90",
		progName.c_str()));
	helpList.push_back(helpCmd(
		HEADING,
		"%s config --device [deviceId] [--fanid <id|-1>] --fancurve-rpm [curve] temp:rpm pairs, e.g. 40:1200,70:2800",
		progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] --reset", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [pciBdfAddress] --coldreset", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s config --device [deviceId] --clear-ras-errors", progName.c_str()));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Options:"));
	helpList.push_back(helpCmd(HEADING, "-h,--help                   Print this help message and exit"));
	helpList.push_back(helpCmd(HEADING, "-j,--json                   Print result in JSON format"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(HEADING, "--device,--id               The device ID or PCI BDF address to query"));
	helpList.push_back(helpCmd(HEADING, "--set-health-status         Set device health status (%s)",
							   settableHealthStatusList("|").c_str()));
	helpList.push_back(helpCmd(HEADING, "-t,--tile                   The tile ID"));
	helpList.push_back(helpCmd(
		HEADING,
		"--frequencyrange            Set GT min and max frequency (MHz). Applies to all tiles when -t is omitted"));
	helpList.push_back(helpCmd(
		SUB_HEADING, "Must be within the hardware-allowed range; overclocking beyond hardware max is not permitted"));
	helpList.push_back(
		helpCmd(HEADING, "--frequencylock             Lock GT frequency to a single value (MHz); sets min == max"));
	helpList.push_back(helpCmd(
		SUB_HEADING,
		"Useful for pinning performance (e.g. for GEOPM workload control). Applies to all tiles when -t omitted"));
	helpList.push_back(helpCmd(HEADING, "--resetfrequencyrange       Reset the core frequency range to the hardware "
										"default. Applies to all tiles when -t "
										"is omitted. Cannot be combined with --frequencyrange."));
	helpList.push_back(helpCmd(
		HEADING, "--standby                   Standby mode (device-level). Valid options: \"default\"; \"never\""));
	helpList.push_back(helpCmd(
		HEADING,
		"--scheduler                 Scheduler mode. Applies to all tiles when -t is omitted. "
		"Value options: \"timeout\",timeoutValue (us); \"timeslice\",interval (us),yieldtimeout (us);\"exclusive\""));
	helpList.push_back(helpCmd(SUB_HEADING, "The valid range of all time values (us) is from 5000 to 100,000,000."));
	helpList.push_back(helpCmd(HEADING, "--reset                     Reset device by SBR (Secondary Bus Reset)"));
	helpList.push_back(helpCmd(SUB_HEADING, "For Intel(R) Max Series GPU, when SR-IOV is enabled, please add "
											"\"pci=realloc=off\" into Linux kernel command line parameters"));
	helpList.push_back(
		helpCmd(SUB_HEADING,
				"When SR-IOV is disabled, please add \"pci=realloc=on\" into Linux kernel command line parameters"));
	helpList.push_back(helpCmd(HEADING, "--coldreset                 Cold reset device via PCIe slot power cycle"));
	helpList.push_back(helpCmd(SUB_HEADING, "Device must be addressed by PCI BDF (e.g. 0000:4d:00.0), not by device "
											"ID. The PCIe slot must support power control. Aborts if processes are "
											"using the GPU or if other devices share the PCIe slot; override these "
											"two checks with the flags below."));
	helpList.push_back(
		helpCmd(HEADING, "--ignore-gpu-user-processes Proceed with --coldreset even if processes have the GPU open."));
	helpList.push_back(
		helpCmd(HEADING, "--force-reset-gpus          Proceed with --coldreset even if other PCI devices share"));
	helpList.push_back(helpCmd(SUB_HEADING, "the PCIe slot. All devices on the slot will be reset together."));
	helpList.push_back(helpCmd(HEADING, "--clear-ras-errors          Clear all RAS error counters for the device"));
	helpList.push_back(
		helpCmd(HEADING, "--memoryecc                 Enable/disable memory ECC setting. 0:disable; 1:enable"));
	helpList.push_back(helpCmd(HEADING, "--powerlimit                Device-level power limit"));
	helpList.push_back(helpCmd(
		HEADING,
		"--powertype                 Device-level power limit type. Valid options: \"sustain\"; \"peak\"; \"burst\""));
	helpList.push_back(
		helpCmd(HEADING, "--pciedowngrade             Enable/disable PCIe downgrade setting. 0:disable; 1:enable"));
	helpList.push_back(helpCmd(HEADING, "--fanid                     Fan target: -1 (all fans, default) or 0..N-1"));
	helpList.push_back(helpCmd(HEADING, "--fanspeed                  Set fan speed percentage: 0-100; default (auto)"));
	helpList.push_back(helpCmd(
		SUB_HEADING, "Examples: --fanspeed 50   --fanspeed 50%%   --fanspeed default   --fanid 1 --fanspeed 50"));
	helpList.emplace_back(HEADING, "--fancurve                  Set fan curve in percent: temp:speed,temp:speed,...");
	helpList.emplace_back(SUB_HEADING, "Examples: --fancurve 40:25,60:50,80:90   --fancurve 40:25%%,60:50%%,80:90%%");
	helpList.emplace_back(HEADING, "--fancurve-rpm              Set fan curve in RPM: temp:rpm,temp:rpm,...");
	helpList.emplace_back(SUB_HEADING,
						  "Examples: --fancurve-rpm 40:1200,70:2800   --fancurve-rpm 40:1200rpm,70:2800rpm");

	printHelp(helpList, helpType);
	helpList.clear();
}

/**
 * @brief Displays the current device configuration including power, ECC, and tile-level settings.
 *
 * This function queries and displays comprehensive device configuration information including:
 * - Power limits (sustained, burst, peak, instantaneous)
 * - Memory ECC state (current and pending)
 * - Tile-level configurations (frequency, standby, scheduler)
 *
 * @param[in] d Device information structure containing device handle and properties.
 */
void cmdConfig::displayDeviceConfig(devInfo *d)
{
	TRACING();

	TableBuilder table;
	table.addColumn("Device Type", 11);
	table.addColumn("Device ID/Tile ID", 17);
	table.addColumn("Configuration", 62);

	// Power configuration - using getDomainLimits() via HAL
	std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> domainLimits;
	power *pwr = d->dev->getPower();
	if (pwr != nullptr) {
		pwr->getDomainLimits(domainLimits);
	}

	// Display power limits by domain (fixed order: card, package)
	auto addPowerDomain = [&](bool showDeviceId, const char *domainStr,
							  const std::map<zes_power_level_t, int32_t> *limits) {
		std::string domainLabel = " Power domain " + std::string(domainStr) + ":";
		if (showDeviceId) {
			table.addRow("GPU", std::to_string(d->index), domainLabel);
		} else {
			table.addRow("", "", domainLabel);
		}

		auto getLimitStr = [&](zes_power_level_t level) -> std::string {
			if (limits != nullptr) {
				auto it = limits->find(level);
				if (it != limits->end()) {
					return std::to_string(mwToW(it->second));
				}
			}
			return "N/A";
		};

		table.addRow("", "", "  sustain(w): " + getLimitStr(ZES_POWER_LEVEL_SUSTAINED));
		table.addRow("", "", "  burst(w): " + getLimitStr(ZES_POWER_LEVEL_BURST));
		table.addRow("", "", "  peak(w): " + getLimitStr(ZES_POWER_LEVEL_PEAK));
	};

	const std::map<zes_power_level_t, int32_t> *cardLimits = nullptr;
	const std::map<zes_power_level_t, int32_t> *packageLimits = nullptr;
	auto cardIt = domainLimits.find(ZES_POWER_DOMAIN_CARD);
	if (cardIt != domainLimits.end()) {
		cardLimits = &cardIt->second;
	}
	auto packageIt = domainLimits.find(ZES_POWER_DOMAIN_PACKAGE);
	if (packageIt != domainLimits.end()) {
		packageLimits = &packageIt->second;
	}

	addPowerDomain(true, "card", cardLimits);
	addPowerDomain(false, "package", packageLimits);

	// Memory ECC configuration (avoid logging errors on unsupported devices)
	table.addRow("", "", "");
	table.addRow("", "", " Memory ECC:");
	std::string eccCurrent;
	std::string eccPending;
	getMemoryEccStates(d, eccCurrent, eccPending);
	table.addRow("", "", "  Current: " + forText(eccCurrent));
	table.addRow("", "", "  Pending: " + forText(eccPending));

	// PCIe Gen4 Downgrade (if available - this may not be available on all platforms)
	// TODO: Check if there's a sysman API for this
	table.addRow("", "", "");
	table.addRow("", "", " PCIe Gen4 Downgrade:");
	table.addRow("", "", "  Current: N/A");

	// Fan configuration (device-level)
	table.addRow("", "", "");
	table.addRow("", "", " Fan (Mode / Speed %):");
	auto *fanHandler = reinterpret_cast<::fan *>(d->dev->getFan());
	if (fanHandler == nullptr) {
		table.addRow("", "", "  Current: N/A");
	} else {
		uint32_t fanCount = 0;
		ze_result_t fanCountResult = fanHandler->getFanCount(fanCount);
		if (fanCountResult != ZE_RESULT_SUCCESS || fanCount == 0) {
			table.addRow("", "", "  Current: N/A");
		} else {
			for (uint32_t fanId = 0; fanId < fanCount; ++fanId) {
				std::string modeText = "N/A";
				zes_fan_config_t fanCfg = {};
				ze_result_t fanResult = fanHandler->getConfig(fanCfg, static_cast<int32_t>(fanId));
				if (fanResult == ZE_RESULT_SUCCESS) {
					if (fanCfg.mode == ZES_FAN_SPEED_MODE_DEFAULT) {
						modeText = "Default";
					} else if (fanCfg.mode == ZES_FAN_SPEED_MODE_FIXED) {
						modeText = "Fixed";
					} else if (fanCfg.mode == ZES_FAN_SPEED_MODE_TABLE) {
						modeText = "Table";
					}
				}

				int32_t speedPct = -1;
				ze_result_t speedResult = fanHandler->getSpeedPercentById(fanId, speedPct);
				if (speedResult == ZE_RESULT_SUCCESS && speedPct >= 0) {
					table.addRow("", "", xpum::compat::format("  Fan {}: {} / {}%", fanId, modeText, speedPct));
				} else {
					table.addRow("", "", xpum::compat::format("  Fan {}: {} / N/A", fanId, modeText));
				}
			}
		}
	}

	table.addSeparator();

	// Display tile-level configuration
	uint32_t tileCount = 0;
	zes_device_properties_t devProps = {};
	devProps.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &devProps) == ZE_RESULT_SUCCESS) {
		tileCount = devProps.numSubdevices;
	}

	// If no subdevices, show device-level config
	if (tileCount == 0) {
		tileCount = 1;
	}

	for (uint32_t tileId = 0; tileId < tileCount; tileId++) {
		std::string tileIdStr = xpum::compat::format("{}/{}", d->index, tileId);

		// GPU Frequency
		frequency *fq = d->dev->getFrequency();
		if (fq != nullptr) {
			std::vector<double> clocks;
			double minFreq = 0, maxFreq = 0;

			// Try to get frequency range and available clocks for this tile via HAL
			bool gotClocks = false;
			ze_result_t result = fq->getFreqAvailableClocks(tileId, clocks);
			if (result == ZE_RESULT_SUCCESS && !clocks.empty()) {
				gotClocks = true;
			}

			// Hardware GT frequency limits: min/max of the available discrete clock list
			if (gotClocks) {
				double hwMinFreq = *std::min_element(clocks.begin(), clocks.end());
				double hwMaxFreq = *std::max_element(clocks.begin(), clocks.end());
				table.addRow("GPU", tileIdStr, xpum::compat::format(" GPU HW Min Freq Limit (MHz): {:.0f}", hwMinFreq));
				table.addRow("", "", xpum::compat::format(" GPU HW Max Freq Limit (MHz): {:.0f}", hwMaxFreq));
			}

			// Get current configured range via HAL
			fq->getFreqRangeForTile(tileId, minFreq, maxFreq);

			if (minFreq > 0 || maxFreq > 0) {
				// Use empty labels — continues same tile block started by the HW-limit rows above
				// (or opens the tile block if HW limits were unavailable)
				std::string typeLabel = gotClocks ? "" : "GPU";
				std::string tileLabel = gotClocks ? "" : tileIdStr;
				table.addRow(typeLabel, tileLabel, xpum::compat::format(" GPU Min Frequency (MHz): {:.0f}", minFreq));
				table.addRow("", "", xpum::compat::format(" GPU Max Frequency (MHz): {:.0f}", maxFreq));
			} else {
				std::string typeLabel = gotClocks ? "" : "GPU";
				std::string tileLabel = gotClocks ? "" : tileIdStr;
				table.addRow(typeLabel, tileLabel, " GPU Min Frequency (MHz): N/A");
				table.addRow("", "", " GPU Max Frequency (MHz): N/A");
			}

			// Display valid options
			const int firstLineBreakWidth = 43;
			const int firstContinuationBreakWidth = 55;
			const int nextLineBreakWidth = 52;
			if (gotClocks && !clocks.empty()) {
				bool firstLine = true;
				int continuationLineIndex = 0;
				std::string currentLine;

				for (size_t i = 0; i < clocks.size(); i++) {
					std::string token = std::to_string(static_cast<int>(clocks[i]));
					std::string toAdd = currentLine.empty() ? token : ", " + token;
					int maxWidth =
						firstLine ? firstLineBreakWidth
								  : (continuationLineIndex == 0 ? firstContinuationBreakWidth : nextLineBreakWidth);
					if (static_cast<int>(currentLine.length() + toAdd.length()) > maxWidth) {
						std::string lineOut = currentLine;
						if (!lineOut.empty() && i < clocks.size()) {
							lineOut += ",";
						}
						if (firstLine) {
							table.addRow("", "", "  Valid Options: " + lineOut);
						} else {
							table.addRow("", "", "    " + lineOut);
						}
						if (firstLine) {
							firstLine = false;
						} else {
							continuationLineIndex++;
						}
						currentLine = token;
					} else {
						currentLine += toAdd;
					}
				}

				if (!currentLine.empty()) {
					if (firstLine) {
						table.addRow("", "", "  Valid Options: " + currentLine);
					} else {
						table.addRow("", "", "    " + currentLine);
					}
				}
			} else {
				table.addRow("", "", "  Valid Options: N/A");
			}
		}

		table.addRow("", "", "");

		// Standby Mode
		standby *sb = d->dev->getStandby();
		if (sb != nullptr) {
			std::string standbyModeStr = getStandbyMode(d, tileId);
			if (!standbyModeStr.empty()) {
				table.addRow("", "", xpum::compat::format(" Standby Mode: {}", standbyModeStr));
			} else {
				table.addRow("", "", " Standby Mode: N/A");
			}
		}
		table.addRow("", "", "  Valid Options: default, never");

		table.addRow("", "", "");

		// Scheduler Mode
		scheduler *sched = d->dev->getScheduler();
		if (sched != nullptr) {
			uint32_t schedCount = sched->getSchedulerCount();
			zes_sched_handle_t *schedHandles = sched->getSchedulerHandles();
			if (schedCount > 0 && schedHandles != nullptr) {
				for (uint32_t i = 0; i < schedCount; i++) {
					zes_sched_properties_t schedProps = {};
					if (sched->getProperties(schedHandles[i], &schedProps) == ZE_RESULT_SUCCESS) {
						if (!schedProps.onSubdevice || schedProps.subdeviceId == tileId) {
							zes_sched_mode_t mode = {};
							if (sched->getCurrentMode(schedHandles[i], &mode) == ZE_RESULT_SUCCESS) {
								const char *modeStr = "unknown";
								switch (mode) {
								case ZES_SCHED_MODE_TIMEOUT:
									modeStr = "timeout";
									break;
								case ZES_SCHED_MODE_TIMESLICE:
									modeStr = "timeslice";
									break;
								case ZES_SCHED_MODE_EXCLUSIVE:
									modeStr = "exclusive";
									break;
								case ZES_SCHED_MODE_COMPUTE_UNIT_DEBUG:
									modeStr = "debug";
									break;
								default:
									modeStr = "unknown";
									break;
								}
								table.addRow("", "", xpum::compat::format(" Scheduler Mode: {}", modeStr));

								// Get mode-specific properties
								if (mode == ZES_SCHED_MODE_TIMEOUT) {
									zes_sched_timeout_properties_t timeoutProps = {};
									if (sched->getTimeoutModeProperties(schedHandles[i], false, &timeoutProps) ==
										ZE_RESULT_SUCCESS) {
										table.addRow(
											"", "",
											xpum::compat::format("  Timeout (us): {}", timeoutProps.watchdogTimeout));
									} else {
										table.addRow("", "", "  Timeout (us): N/A");
									}
								} else if (mode == ZES_SCHED_MODE_TIMESLICE) {
									zes_sched_timeslice_properties_t timesliceProps = {};
									if (sched->getTimesliceProperties(schedHandles[i], false, &timesliceProps) ==
										ZE_RESULT_SUCCESS) {
										table.addRow("", "", "  Timeout (us): N/A");
										table.addRow(
											"", "",
											xpum::compat::format("  Interval (us): {}", timesliceProps.interval));
										table.addRow("", "",
													 xpum::compat::format("  Yield Timeout (us): {}",
																		  timesliceProps.yieldTimeout));
									} else {
										table.addRow("", "", "  Timeout (us): N/A");
										table.addRow("", "", "  Interval (us): N/A");
										table.addRow("", "", "  Yield Timeout (us): N/A");
									}
								} else {
									table.addRow("", "", "  Timeout (us): N/A");
								}
							}
							break;
						}
					}
				}
			}
		}

		table.addRow("", "", "");

		if (tileId < tileCount - 1) {
			table.addSeparator();
		}
	}

	PRINT("{}", table.toString().c_str());
}

ze_result_t cmdConfig::setFrequencyRange(devInfo *d)
{
	TRACING();

	int32_t tileId = -1;
	if (configCmds[configCmdType::TILE].enabled) {
		uint32_t parsedTileId = 0;
		if (!parseUint32NoThrow(configCmds[configCmdType::TILE].val, parsedTileId)) {
			ERR("Error: Invalid tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		tileId = static_cast<int32_t>(parsedTileId);
	}

	std::string rangeStr = configCmds[configCmdType::FREQUENCYRANGE].val;
	size_t commaPos = rangeStr.find(',');

	if (commaPos == std::string::npos) {
		ERR("Invalid frequency range format. Expected format: minFrequency,maxFrequency\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::string minFreqStr = rangeStr.substr(0, commaPos);
	std::string maxFreqStr = rangeStr.substr(commaPos + 1);

	// Validate numeric values
	char *endPtr = nullptr;
	double minFreq = std::strtod(minFreqStr.c_str(), &endPtr);
	if (endPtr == minFreqStr.c_str() || *endPtr != '\0') {
		ERR("Invalid minimum frequency value.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	endPtr = nullptr;
	double maxFreq = std::strtod(maxFreqStr.c_str(), &endPtr);
	if (endPtr == maxFreqStr.c_str() || *endPtr != '\0') {
		ERR("Invalid maximum frequency value.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (minFreq < 0 || maxFreq < 0 || minFreq > maxFreq) {
		ERR("Invalid frequency range values. Min frequency must be less than or equal to max frequency"
			" and both must be non-negative.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	frequency *fq = d->dev->getFrequency();
	if (fq == nullptr) {
		ERR("Error: Frequency pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// Validate requested range against hardware-supported frequency options
	uint32_t tileCount = 0;
	zes_device_properties_t devProps = {};
	devProps.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &devProps) == ZE_RESULT_SUCCESS) {
		tileCount = devProps.numSubdevices;
	}
	if (tileCount == 0) {
		tileCount = 1;
	}

	auto isSupported = [](double v, const std::vector<uint32_t> &opts) {
		auto iv = static_cast<uint32_t>(std::llround(v));
		return std::fabs(v - static_cast<double>(iv)) < 0.0001 && std::find(opts.begin(), opts.end(), iv) != opts.end();
	};

	uint32_t startTile = (tileId >= 0) ? static_cast<uint32_t>(tileId) : 0;
	uint32_t endTile = (tileId >= 0) ? (startTile + 1) : tileCount;
	for (uint32_t t = startTile; t < endTile; ++t) {
		std::string validOptions;
		uint32_t unusedMin = 0;
		uint32_t unusedMax = 0;
		getGpuFrequencyOptions(d, t, validOptions, unusedMin, unusedMax);
		if (validOptions.empty()) {
			continue;
		}

		std::vector<uint32_t> hwOpts;
		for (auto tok : split(validOptions, ',')) {
			tok.erase(std::remove(tok.begin(), tok.end(), ' '), tok.end());
			char *end = nullptr;
			unsigned long val = std::strtoul(tok.c_str(), &end, 10);
			if (end == tok.c_str() || *end != '\0') {
				hwOpts.clear();
				break;
			}
			hwOpts.push_back(static_cast<uint32_t>(val));
		}
		if (hwOpts.empty()) {
			continue;
		}
		std::sort(hwOpts.begin(), hwOpts.end());
		uint32_t hwMin = hwOpts.front();
		uint32_t hwMax = hwOpts.back();

		if (minFreq < hwMin || maxFreq > hwMax || !isSupported(minFreq, hwOpts) || !isSupported(maxFreq, hwOpts)) {
			ERR("Invalid frequency range for tile {}: {:.0f}-{:.0f} MHz.\n", t, minFreq, maxFreq);
			ERR("Valid min frequency: {} MHz, valid max frequency: {} MHz\n", hwMin, hwMax);
			ERR("Valid options: {}\n", validOptions);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	ze_result_t result = fq->setFrequencyRange(minFreq, maxFreq, tileId);

	if (result == ZE_RESULT_SUCCESS) {
		if (tileId < 0) {
			PRINT("Succeeded in changing the core frequency range on GPU {} (all tiles) to {:.0f}-{:.0f} MHz.\n",
				  d->index, minFreq, maxFreq);
		} else {
			PRINT("Succeeded in changing the core frequency range on GPU {} tile {} to {:.0f}-{:.0f} MHz.\n", d->index,
				  tileId, minFreq, maxFreq);
		}
	}

	return result;
}

/**
 * @brief Maps a `--set-health-status` value to the Sysman device health status.
 *
 * Accepts the values in SETTABLE_HEALTH_STATUSES (ok, warning and critical), in any letter case.
 *
 * @param[in] status Value given to `--set-health-status`.
 * @return The matching health status, or std::nullopt if @p status is not one of those values.
 */
std::optional<zes_device_health_status_ext_t> parseHealthStatus(std::string_view status)
{
	const auto match = std::ranges::find_if(SETTABLE_HEALTH_STATUSES, [status](const SettableHealthStatus &entry) {
		return xpum::text::iequal(entry.name, status);
	});
	if (match == SETTABLE_HEALTH_STATUSES.end()) {
		return std::nullopt;
	}
	return match->status;
}

/**
 * @brief Prints why setting the health status of a GPU failed.
 *
 * @param[in] gpu    Index of the GPU, as shown to the user.
 * @param[in] result What device::setDeviceHealth() returned; anything but ZE_RESULT_SUCCESS.
 */
void reportHealthStatusFailure(uint32_t gpu, ze_result_t result)
{
	switch (result) {
	case ZE_RESULT_ERROR_UNINITIALIZED:
		ERR("Unable to set health status on GPU {} because the device management driver is not initialized. "
			"Restart xpu-smi after the driver is ready.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_DEVICE_LOST:
		ERR("Unable to set health status on GPU {} because the device was lost or reset. Wait for it to "
			"re-enumerate, then retry.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY:
		ERR("Unable to set health status on GPU {} because the host is out of memory. Free system memory and retry.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_OUT_OF_DEVICE_MEMORY:
		ERR("Unable to set health status on GPU {} because the device has insufficient resources. Retry after "
			"reducing GPU workload.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_UNSUPPORTED_FEATURE:
		ERR("Setting health status is not supported on GPU {} by the installed Level Zero loader or GPU driver. "
			"Update them or use a supported device.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_NOT_AVAILABLE:
		// Sysman returns this when the kernel driver has no gpu_health file for the device.
		ERR("Setting health status is not supported on GPU {}: the device or its kernel driver has no GPU health "
			"indicator.\n",
			gpu);
		break;
	case ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS:
		ERR("Insufficient permissions to set health status on GPU {}. Root privileges are required.\n", gpu);
		break;
	case ZE_RESULT_ERROR_UNKNOWN:
		// The value itself is valid by now, so this is the device or its firmware refusing the request.
		ERR("Setting health status failed on GPU {}: the driver reported an unknown error. The device or its "
			"firmware may not support it; check the GPU firmware version and the driver log. 0x{:X} ({})\n",
			gpu, result, l0_error_to_string(result));
		break;
	default:
		ERR("Failed to set health status on GPU {}. 0x{:X} ({})\n", gpu, result, l0_error_to_string(result));
		break;
	}
}

/**
 * @brief Sets the device health status via the standard Sysman device health API.
 *
 * Parses the requested status string (ok, warning or critical) with parseHealthStatus(), invokes
 * zesDeviceSetHealthStatusExt, and prints the outcome. run() already rejects any other value before a device is
 * looked up; the check here keeps the setter safe when it is called on its own.
 *
 * @param[in] d Pointer to device information structure containing device handles.
 * @return ZE_RESULT_SUCCESS on success, or an argument or driver error otherwise.
 */
ze_result_t cmdConfig::setHealthStatus(devInfo *d)
{
	TRACING();

	const std::string &statusStr = configCmds[configCmdType::SET_HEALTH_STATUS].val;
	const std::optional<zes_device_health_status_ext_t> targetStatus = parseHealthStatus(statusStr);
	if (!targetStatus.has_value()) {
		return rejectHealthStatus(statusStr);
	}

	ze_result_t result = d->dev->setDeviceHealth(*targetStatus);
	if (result == ZE_RESULT_SUCCESS) {
		const auto chosen = std::ranges::find(SETTABLE_HEALTH_STATUSES, *targetStatus, &SettableHealthStatus::status);
		PRINT("Succeeded in setting the health status to {} on GPU {}\n", chosen->name, d->index);
		return result;
	}

	reportHealthStatusFailure(d->index, result);
	return result;
}

/**
 * @brief Locks the GT frequency to a single target value.
 *
 * Sets both the minimum and maximum GT frequency to the requested value, pinning the
 * hardware to that operating point.  The frequency must be one of the discrete clock
 * steps reported by the driver for the device; overclocking beyond the hardware
 * maximum is rejected.
 *
 * @param d Device information structure.
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setFrequencyLock(devInfo *d)
{
	TRACING();

	int32_t tileId = -1;
	if (configCmds[configCmdType::TILE].enabled) {
		uint32_t parsedTileId = 0;
		if (!parseUint32NoThrow(configCmds[configCmdType::TILE].val, parsedTileId)) {
			ERR("Error: Invalid tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		tileId = static_cast<int32_t>(parsedTileId);
	}

	const std::string &freqStr = configCmds[configCmdType::FREQUENCYLOCK].val;
	char *endPtr = nullptr;
	double freq = std::strtod(freqStr.c_str(), &endPtr);
	if (endPtr == freqStr.c_str() || *endPtr != '\0') {
		ERR("Invalid frequency value for --frequencylock.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (freq < 0) {
		ERR("Frequency value must be non-negative.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	frequency *fq = d->dev->getFrequency();
	if (fq == nullptr) {
		ERR("Error: Frequency pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// Determine which tiles to validate
	uint32_t tileCount = 0;
	zes_device_properties_t devProps = {};
	devProps.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d->dev->zesGetDevProps(d->zesDeviceHdl, &devProps) == ZE_RESULT_SUCCESS) {
		tileCount = devProps.numSubdevices;
	}
	if (tileCount == 0) {
		tileCount = 1;
	}

	auto isSupported = [](double v, const std::vector<uint32_t> &opts) {
		auto iv = static_cast<uint32_t>(std::llround(v));
		return std::fabs(v - static_cast<double>(iv)) < 0.0001 && std::find(opts.begin(), opts.end(), iv) != opts.end();
	};

	uint32_t startTile = (tileId >= 0) ? static_cast<uint32_t>(tileId) : 0;
	uint32_t endTile = (tileId >= 0) ? (startTile + 1) : tileCount;

	if (tileId >= 0 && startTile >= tileCount) {
		ERR("Error: Invalid tile ID {}. Valid range: 0-{}.\n", tileId, tileCount - 1);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	for (uint32_t t = startTile; t < endTile; ++t) {
		std::string validOptions;
		uint32_t unusedMin = 0;
		uint32_t unusedMax = 0;
		getGpuFrequencyOptions(d, t, validOptions, unusedMin, unusedMax);
		if (validOptions.empty()) {
			ERR("Error: Unable to query supported GT frequency options for tile {}.\n", t);
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}

		std::vector<uint32_t> hwOpts;
		for (auto tok : split(validOptions, ',')) {
			tok.erase(std::remove(tok.begin(), tok.end(), ' '), tok.end());
			char *end = nullptr;
			unsigned long val = std::strtoul(tok.c_str(), &end, 10);
			if (end == tok.c_str() || *end != '\0') {
				hwOpts.clear();
				break;
			}
			hwOpts.push_back(static_cast<uint32_t>(val));
		}
		if (hwOpts.empty()) {
			continue;
		}
		std::sort(hwOpts.begin(), hwOpts.end());
		uint32_t hwMin = hwOpts.front();
		uint32_t hwMax = hwOpts.back();

		if (freq < hwMin || freq > hwMax || !isSupported(freq, hwOpts)) {
			ERR("Invalid lock frequency for tile {}: {:.0f} MHz.\n", t, freq);
			ERR("Valid min frequency: {} MHz, valid max frequency: {} MHz\n", hwMin, hwMax);
			ERR("Valid options: {}\n", validOptions);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	ze_result_t result = fq->setFrequencyRange(freq, freq, tileId);

	if (result == ZE_RESULT_SUCCESS) {
		if (tileId < 0) {
			PRINT("Succeeded in locking the GT frequency on GPU {} (all tiles) to {:.0f} MHz.\n", d->index, freq);
		} else {
			PRINT("Succeeded in locking the GT frequency on GPU {} tile {} to {:.0f} MHz.\n", d->index, tileId, freq);
		}
	}

	return result;
}

/**
 * @brief Resets the core frequency range to the hardware default.
 *
 * The default range comes from zesFrequencyGetProperties(), which reports the minimum
 * hardware clock and the maximum non-overclock clock for each GPU frequency domain.
 * Applies to the tile given by -t, or to all tiles when -t is omitted.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::resetFrequencyRange(devInfo *d)
{
	TRACING();

	int32_t tileId = -1;
	if (configCmds[configCmdType::TILE].enabled) {
		uint32_t parsedTileId = 0;
		if (!parseUint32NoThrow(configCmds[configCmdType::TILE].val, parsedTileId)) {
			ERR("Error: Invalid tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		tileId = static_cast<int32_t>(parsedTileId);
	}

	frequency *fq = d->dev->getFrequency();
	if (fq == nullptr) {
		ERR("Error: Frequency pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ze_result_t result = fq->resetFrequencyRange(tileId);

	if (result == ZE_RESULT_SUCCESS) {
		if (tileId < 0) {
			PRINT("Succeeded in resetting the core frequency range on GPU {} (all tiles) to the default.\n", d->index);
		} else {
			PRINT("Succeeded in resetting the core frequency range on GPU {} tile {} to the default.\n", d->index,
				  tileId);
		}
	}

	return result;
}

/**
 * @brief Sets the power limit for the device.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setPowerLimit(devInfo *d)
{
	TRACING();

	// Parse the power limit from the option string - may include type
	std::string powerLimitStr = configCmds[configCmdType::POWERLIMIT].val;
	int powerLimit = 0;
	if (powerLimitStr.empty() || !std::all_of(powerLimitStr.begin(), powerLimitStr.end(), ::isdigit)) {
		ERR("Invalid power limit value. Power limit must be a non-negative integer.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	uint32_t parsedPowerLimit = 0;
	if (!parseUint32NoThrow(powerLimitStr, parsedPowerLimit) ||
		parsedPowerLimit > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
		ERR("Invalid power limit value. Power limit must be a non-negative integer.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	powerLimit = static_cast<int>(parsedPowerLimit);

	power *pwr = d->dev->getPower();
	if (pwr == nullptr) {
		ERR("Error: Power pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// Sysman takes the limit as int32_t milliwatts; a larger request would wrap to a small one.
	const xpum::units::Milliwatts requested = xpum::units::Watts{powerLimit};
	constexpr xpum::units::Milliwatts sysmanMax{std::numeric_limits<int32_t>::max()};
	if (requested > sysmanMax) {
		ERR("Invalid power limit value. Power limit must be at most {} W.\n",
			xpum::units::powerCast<xpum::units::Watts>(sysmanMax).count());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	const auto limitMw = static_cast<uint32_t>(requested.count());

	// Determine power type if specified
	std::string powerType = configCmds[configCmdType::POWERTYPE].val;
	auto levelToText = [](zes_power_level_t level) -> const char * {
		switch (level) {
		case ZES_POWER_LEVEL_SUSTAINED:
			return "sustain";
		case ZES_POWER_LEVEL_BURST:
			return "burst";
		case ZES_POWER_LEVEL_PEAK:
			return "peak";
		default:
			return "unknown";
		}
	};

	zes_power_level_t targetLevel = ZES_POWER_LEVEL_SUSTAINED;
	if (!powerType.empty()) {
		if (powerType == "sustain") {
			targetLevel = ZES_POWER_LEVEL_SUSTAINED;
		} else if (powerType == "burst") {
			targetLevel = ZES_POWER_LEVEL_BURST;
		} else if (powerType == "peak") {
			targetLevel = ZES_POWER_LEVEL_PEAK;
		} else {
			ERR("Invalid power type. Valid options: sustain, burst, peak\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	// Query available power domains and levels
	std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> domainLimits;
	pwr->getDomainLimits(domainLimits);

	if (domainLimits.empty()) {
		ERR("Error: No power domains available on device.\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	if (powerType.empty()) {
		// Auto-select available level: prefer sustained, then burst, then peak
		const std::array<zes_power_level_t, 3> preferredLevels = {
			ZES_POWER_LEVEL_SUSTAINED,
			ZES_POWER_LEVEL_BURST,
			ZES_POWER_LEVEL_PEAK,
		};

		targetLevel = ZES_POWER_LEVEL_SUSTAINED;
		bool levelFound = false;

		for (const auto level : preferredLevels) {
			// Check if this level exists in any domain
			for (const auto &[domain, levels] : domainLimits) {
				if (levels.find(level) != levels.end()) {
					targetLevel = level;
					levelFound = true;
					break;
				}
			}
			if (levelFound) {
				break;
			}
		}

		if (!levelFound) {
			ERR("Error: No supported power level found on device.\n");
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}
	}

	// Call setLimitsExt with tile ID -1 (device-level)
	ze_result_t result = pwr->setLimitsExt(-1, targetLevel, limitMw);

	if (result == ZE_RESULT_SUCCESS) {
		// Verify the value was actually set by reading it back immediately
		std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> readbackLimits;
		pwr->getDomainLimits(readbackLimits);
		for (const auto &[domain, levels] : readbackLimits) {
			auto it = levels.find(targetLevel);
			if (it != levels.end()) {
				int readbackW = mwToW(it->second);
				if (readbackW != powerLimit) {
					PRINT("Requested {}W is {} than this GPU {} for {} level which is {}W.\n", powerLimit,
						  readbackW < powerLimit ? "larger" : "smaller", readbackW < powerLimit ? "maximum" : "minimum",
						  levelToText(targetLevel), readbackW);
					powerLimit = readbackW;
				}
				break;
			}
		}

		PRINT("Succeeded in setting the {} power limit to {} W on GPU {}\n", levelToText(targetLevel), powerLimit,
			  d->index);
	}

	return result;
}

/**
 * @brief Sets the standby mode for the device.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setStandby(devInfo *d)
{
	TRACING();

	// Set standby mode. Valid options are default or never
	std::string standbyMode = configCmds[configCmdType::STANDBYMODE].val;
	if (standbyMode != "default" && standbyMode != "never") {
		ERR("Invalid standby mode. Valid options are default and never.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Set the standby mode using the device class
	standby *stby = d->dev->getStandby();
	if (stby == nullptr) {
		ERR("Error: Standby pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ze_result_t result =
		stby->setMode(standbyMode == "default" ? ZES_STANDBY_PROMO_MODE_DEFAULT : ZES_STANDBY_PROMO_MODE_NEVER);

	if (result == ZE_RESULT_SUCCESS) {
		if (configCmds[configCmdType::TILE].enabled) {
			PRINT("Succeeded in changing the standby mode on GPU {} tile {} to {}.\n", d->index,
				  configCmds[configCmdType::TILE].val.c_str(), standbyMode.c_str());
		} else {
			PRINT("Succeeded in changing the standby mode on GPU {} to {}.\n", d->index, standbyMode.c_str());
		}
	}

	return result;
}

/**
 * @brief Sets the scheduler mode for the device.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setScheduler(devInfo *d)
{
	TRACING();

	// Determine target tile(s): specific tile if -t given, all tiles otherwise
	bool singleTile = configCmds[configCmdType::TILE].enabled;
	uint32_t specificTileId = 0;
	if (singleTile) {
		if (!parseUint32NoThrow(configCmds[configCmdType::TILE].val, specificTileId)) {
			ERR("Error: Invalid tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	std::string schedulerMode = configCmds[configCmdType::SCHEDULERMODE].val;
	std::vector<std::string> parts = split(schedulerMode, ',');

	if (parts.empty()) {
		ERR("Invalid scheduler mode format.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::string mode = parts[0];
	std::transform(mode.begin(), mode.end(), mode.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	// Validate mode and parameters before applying
	uint64_t timeoutValue = 0;
	uint64_t interval = 0;
	uint64_t yieldTimeout = 0;

	if (mode == "timeout") {
		if (parts.size() != 2) {
			ERR("Invalid timeout format. Expected: timeout,value\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		const std::string &timeoutStr = parts[1];
		if (timeoutStr.empty() || !std::all_of(timeoutStr.begin(), timeoutStr.end(), ::isdigit)) {
			ERR("Error parsing timeout value: invalid numeric format\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		timeoutValue = std::stoull(timeoutStr);
		if (timeoutValue < SCHEDULER_TIME_MIN || timeoutValue > SCHEDULER_TIME_MAX) {
			ERR("Timeout value must be between {} and {} us\n", SCHEDULER_TIME_MIN, SCHEDULER_TIME_MAX);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	} else if (mode == "timeslice") {
		if (parts.size() != 3) {
			ERR("Invalid timeslice format. Expected: timeslice,interval,yieldTimeout\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		const std::string &intervalStr = parts[1];
		const std::string &yieldStr = parts[2];
		if (intervalStr.empty() || !std::all_of(intervalStr.begin(), intervalStr.end(), ::isdigit)) {
			ERR("Error parsing timeslice values: invalid interval format\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (yieldStr.empty() || !std::all_of(yieldStr.begin(), yieldStr.end(), ::isdigit)) {
			ERR("Error parsing timeslice values: invalid yield timeout format\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		interval = std::stoull(intervalStr);
		yieldTimeout = std::stoull(yieldStr);
		if (interval < SCHEDULER_TIME_MIN || interval > SCHEDULER_TIME_MAX || yieldTimeout < SCHEDULER_TIME_MIN ||
			yieldTimeout > SCHEDULER_TIME_MAX) {
			ERR("Time values must be between {} and {} us\n", SCHEDULER_TIME_MIN, SCHEDULER_TIME_MAX);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	} else if (mode == "exclusive") {
		if (parts.size() != 1) {
			ERR("Invalid exclusive format. Expected: exclusive\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	} else {
		ERR("Invalid scheduler mode. Valid options: timeout, timeslice, exclusive\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	ze_result_t result = ZE_RESULT_ERROR_UNKNOWN;

	if (!singleTile) {
		// All tiles: use scheduler HAL which iterates all scheduler controllers in one pass
		scheduler *sched = d->dev->getScheduler();
		if (sched == nullptr) {
			ERR("Error: Scheduler pointer not found.\n");
			return ZE_RESULT_ERROR_UNKNOWN;
		}
		if (mode == "timeout") {
			result = sched->setTimeoutMode(timeoutValue);
		} else if (mode == "timeslice") {
			result = sched->setTimesliceMode(interval, yieldTimeout);
		} else {
			result = sched->setExclusiveMode();
		}
		if (result == ZE_RESULT_SUCCESS) {
			PRINT("Succeeded in changing the scheduler mode on GPU {} (all tiles) to {}\n", d->index, mode.c_str());
		}
	} else {
		// Single tile: use frequency HAL which targets a specific subdevice's scheduler
		frequency *fq = d->dev->getFrequency();
		if (fq == nullptr) {
			ERR("Error: Frequency pointer not found.\n");
			return ZE_RESULT_ERROR_UNKNOWN;
		}
		if (mode == "timeout") {
			result = fq->setSchedulerTimeoutMode(specificTileId, timeoutValue);
		} else if (mode == "timeslice") {
			result = fq->setSchedulerTimesliceMode(specificTileId, interval, yieldTimeout);
		} else {
			result = fq->setSchedulerExclusiveMode(specificTileId);
		}
		if (result == ZE_RESULT_SUCCESS) {
			PRINT("Succeeded in changing the scheduler mode on GPU {} tile {} to {}\n", d->index, specificTileId,
				  mode.c_str());
		}
	}

	return result;
}

/**
 * @brief Decides the outcome of a memory ECC change that Sysman refused as unsupported.
 *
 * Sysman refuses the change when the device has no ECC, when the device does not let ECC be changed (for example
 * when ECC is always on), and when the change itself fails. The ECC state the device reports, and whether Sysman
 * says ECC is available and can be changed, tell these apart. A request for the state ECC is already in succeeds only
 * if Sysman does not say ECC can be changed and no other state is pending; any other request fails. A device for which
 * Sysman does not say ECC is available counts as having ECC disabled.
 *
 * @param[in] d      Device information.
 * @param[in] enable true for a request to enable ECC, false for a request to disable it.
 *
 * @retval ZE_RESULT_SUCCESS                        ECC cannot be changed, no other state is pending, and ECC
 *                                                  already has the requested state; or the device has no ECC and
 *                                                  the request was to disable it.
 * @retval ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS The ECC state cannot be read without root privileges.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE      ECC cannot be put into the requested state: the device has no
 *                                                  ECC, ECC cannot be changed, the change itself failed, another
 *                                                  state is pending, or the ECC state cannot be read.
 */
static ze_result_t resolveRefusedMemoryEccChange(devInfo *d, bool enable)
{
	ecc *eccHal = d->dev->getECC();
	zes_device_ecc_properties_t state = {};
	state.stype = ZES_STRUCTURE_TYPE_DEVICE_ECC_PROPERTIES;
	const ze_result_t stateResult = eccHal->getState(d->zesDeviceHdl, &state);
	if (stateResult == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		ERR("Insufficient permissions to change memory ECC on GPU {}. Root privileges are required.\n", d->index);
		return stateResult;
	}
	// The state read can also be unsupported on a device that has ECC; ECC counts as absent only if Sysman does not say
	// it is available.
	if (stateResult == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE && !eccHal->available(d->zesDeviceHdl)) {
		// No ECC on this device: disabling it is a no-op, enabling it cannot succeed.
		if (!enable) {
			PRINT("Memory ECC is already disabled on GPU {} (ECC not supported).\n", d->index);
			return ZE_RESULT_SUCCESS;
		}
		ERR("Memory ECC configuration is not supported on GPU {}.\n", d->index);
		return stateResult;
	}
	const auto isKnown = [](zes_device_ecc_state_t eccState) {
		return eccState == ZES_DEVICE_ECC_STATE_ENABLED || eccState == ZES_DEVICE_ECC_STATE_DISABLED;
	};
	// If ECC can be changed, the change itself failed. If another state is pending, an earlier change still applies.
	// Either way the current state does not tell what the device will do.
	const bool fixed = stateResult == ZE_RESULT_SUCCESS && isKnown(state.currentState) &&
					   (!isKnown(state.pendingState) || state.pendingState == state.currentState) &&
					   !eccHal->configurable(d->zesDeviceHdl);
	if (!fixed) {
		ERR("Memory ECC configuration is not supported on GPU {}.\n", d->index);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	const std::string current = eccStateToString(state.currentState);
	if ((state.currentState == ZES_DEVICE_ECC_STATE_ENABLED) == enable) {
		PRINT("Memory ECC is already {} on GPU {} (it cannot be changed on this device).\n", current, d->index);
		return ZE_RESULT_SUCCESS;
	}
	ERR("Memory ECC configuration is not supported on GPU {}: memory ECC is {} and cannot be changed on this device.\n",
		d->index, current);
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/**
 * @brief Sets the memory ECC configuration for the device.
 *
 * When Sysman refuses the change as unsupported, the outcome depends on the ECC state the device reports; see
 * resolveRefusedMemoryEccChange().
 *
 * @param[in] d Device information structure.
 *
 * @retval ZE_RESULT_SUCCESS                        The change was accepted, or the device already has the requested
 *                                                  ECC state.
 * @retval ZE_RESULT_ERROR_INVALID_ARGUMENT         The --memoryecc value is not 0 or 1.
 * @retval ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS Root privileges are required to change the ECC state.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE      The device cannot be put into the requested ECC state; see
 *                                                  resolveRefusedMemoryEccChange().
 * @retval ZE_RESULT_ERROR_UNKNOWN                  The device has no ECC handler, or Sysman did not take the
 *                                                  requested state.
 * @retval Other                                    Error returned by Sysman while setting the ECC state.
 */
ze_result_t cmdConfig::setMemoryEcc(devInfo *d)
{
	TRACING();
	// Set memory ECC. Valid options are 0:disable; 1:enable
	int memoryEcc = 0;
	try {
		size_t pos = 0;
		memoryEcc = stoi(configCmds[configCmdType::MEMORYECC].val, &pos);
		// Reject trailing garbage (e.g. "0,1") that stoi would otherwise ignore.
		if (pos != configCmds[configCmdType::MEMORYECC].val.size()) {
			throw std::invalid_argument("trailing characters");
		}
	} catch (const std::exception &) {
		ERR("Invalid memory ECC value. Valid options are 0:disable; 1:enable\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (memoryEcc != 0 && memoryEcc != 1) {
		ERR("Invalid memory ECC value. Valid options are 0:disable; 1:enable\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	// Set the memory ECC using the device class
	ecc *e = d->dev->getECC();
	if (e == nullptr) {
		ERR("Error: ECC pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	ecc_state_t state = {};
	ze_result_t result = e->setState(d->zesDeviceHdl, memoryEcc, &state);
	if (result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
		// The device has no ECC or does not let ECC be changed, or the change itself failed.
		return resolveRefusedMemoryEccChange(d, memoryEcc == 1);
	}
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to set memory ECC state: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	zes_device_ecc_state_t requestedState =
		(memoryEcc == 1) ? ZES_DEVICE_ECC_STATE_ENABLED : ZES_DEVICE_ECC_STATE_DISABLED;

	if (state.currentState == requestedState) {
		PRINT("Memory ECC is already {} on GPU {} \n", (memoryEcc == 1 ? "enabled" : "disabled"), d->index);
	} else if (state.pendingState == requestedState) {
		PRINT("Successfully {} ECC memory setting on GPU {} \n", (memoryEcc == 1 ? "enabled" : "disabled"), d->index);
		PRINT("Please perform {} for the change to take effect.\n",
			  e->printEccPendingAction(state.pendingAction).c_str());
	} else {
		ERR("Failed to {} ECC memory setting on GPU {}\n", (memoryEcc == 1 ? "enable" : "disable"), d->index);
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Converts a PCIe downgrade pending action enumeration to a human-readable string.
 *
 * This function translates the zes_device_action_t enumeration value into a descriptive
 * string that indicates what action is required for PCIe downgrade changes to take effect.
 *
 * @param[in] action The device action enumeration value to convert.
 * @return std::string A human-readable string describing the required action:
 *         - "none" for ZES_DEVICE_ACTION_NONE (no action required)
 *         - "warm card reset" for ZES_DEVICE_ACTION_WARM_CARD_RESET
 *         - "cold card reset" for ZES_DEVICE_ACTION_COLD_CARD_RESET
 *         - "cold system reboot" for ZES_DEVICE_ACTION_COLD_SYSTEM_REBOOT
 *         - "none" for any unrecognized action value
 */
std::string pciDownGradePendingActionToString(zes_device_action_t action)
{
	switch (action) {
	case ZES_DEVICE_ACTION_NONE:
		return "none";
	case ZES_DEVICE_ACTION_WARM_CARD_RESET:
		return "warm card reset";
	case ZES_DEVICE_ACTION_COLD_CARD_RESET:
		return "cold card reset";
	case ZES_DEVICE_ACTION_COLD_SYSTEM_REBOOT:
		return "cold system reboot";
	default:
		break;
	}

	return "none";
}

/**
 * @brief Sets the PCIe generation downgrade configuration for the device.
 *
 * This function enables or disables PCIe link speed downgrade on the specified device.
 * It first checks if the feature is supported and verifies the current state before
 * attempting to change it. The operation may require a device reset or system reboot
 * to take effect, which will be indicated in the output message.
 *
 * @param[in] d Device information structure containing device handle and properties.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setPCIeGenUpdate(devInfo *d)
{
	TRACING();
	// Set PCIe downgrade. Valid options are 0:disable; 1:enable
	int pcieDowngrade = 0;
	try {
		pcieDowngrade = stoi(configCmds[configCmdType::PCIEDOWNGRADE].val);
	} catch (const std::exception &) {
		// stoi throws on non-numeric / empty input; reject it cleanly instead
		// of letting the exception abort the process.
		ERR("Invalid PCIe downgrade value. Valid options are 0:disable; 1:enable\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	if (pcieDowngrade != 0 && pcieDowngrade != 1) {
		ERR("Invalid PCIe downgrade value. Valid options are 0:disable; 1:enable\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Check the PCIe downgrade status using the device class
	bool enabled = (pcieDowngrade == 1);
	PciDowngradeState state = {};
	ze_result_t result = d->dev->getPCI()->getPciDowngradeState(d->zesDeviceHdl, state);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to set PCIe downgrade state: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	if (!state.downgradeSupported) {
		PRINT("PCIe downgrade feature is not supported.\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	if (state.downgradeEnabled && enabled) {
		PRINT("PCIe downgrade is already enabled.\n");
		return ZE_RESULT_SUCCESS;
	} else if (!state.downgradeEnabled && !enabled) {
		PRINT("PCIe downgrade is already disabled.\n");
		return ZE_RESULT_SUCCESS;
	}

	// Set the PCIe downgrade using the device class
	state = {};
	result = d->dev->getPCI()->setPciDowngradeState(d->zesDeviceHdl, enabled, state);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to set PCIe downgrade state: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	PRINT("PCIe downgrade {} successfully. please complete {} for change to take effect\n",
		  (enabled ? "enabled" : "disabled"), pciDownGradePendingActionToString(state.pendingAction).c_str());

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Resets the device.
 *
 * Removes any active SR-IOV Virtual Functions before performing the Secondary
 * Bus Reset (SBR).  Issuing an SBR while VFs are still active causes the
 * Linux kernel to hang or crash (SSH "Broken pipe"), because the kernel cannot
 * safely tear down the live VF mappings during the bus reset.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::resetDevice(devInfo *d)
{
	TRACING();

	// Name the GPU by BDF: a device ID depends on how the devices are numbered, and the BDF
	// shows which GPU is actually reset.
	pci *pciHandle = d->dev->getPCI();
	const std::string bdf = pciHandle->getBDFStr();
	PRINT("It may take one minute to reset GPU {}. Please wait ...\n", bdf);

	// Remove active VFs before the SBR to prevent a host crash/hang.
	// If the device does not support SR-IOV, listVFs() returns an error and
	// we skip VF removal entirely.
	vf *vfHandle = d->dev->getVF();
	DeviceSriovInfo deviceInfo = {};
	deviceInfo.bdfAddress = bdf;
	deviceInfo.drmPath = d->dev->getDrmDevPath();

	// listVFs() always places the PF at index 0 followed by VF1..n (see linListVFs).
	// So size() > 1 means at least one VF is active, and size() - 1 is the VF count.
	std::vector<DeviceSriovInfo> vfList;
	if (vfHandle->listVFs(&deviceInfo, vfList) == ZE_RESULT_SUCCESS && vfList.size() > 1) {
		DBG("Removing {} active VF(s) on GPU {} before reset\n", vfList.size() - 1, bdf);
		ze_result_t removeResult = vfHandle->removeVFs(&deviceInfo);
		if (removeResult != ZE_RESULT_SUCCESS) {
			ERR("Failed to remove VFs before reset on GPU {}: 0x{:X} ({})\n", bdf, removeResult,
				l0_error_to_string(removeResult));
			return removeResult;
		}
	}

	// Not suspended earlier: VF removal is plain sysfs writes, safe to abort and worth reporting if
	// it hangs. An SBR takes about a minute with no progress to report, and exiting between assert
	// and deassert leaves the root port in reset and the GPU off the bus.
	const auto resetting = xpum::watchdog::suspend("GPU reset");
	ze_result_t result = d->dev->resetDevice(d->zesDeviceHdl);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to reset GPU {}: 0x{:X} ({})\n", bdf, result, l0_error_to_string(result));
		return result;
	}

	PRINT("Succeed to reset the GPU {}\n", bdf);
	std::_Exit(0);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Clears all RAS error counters for the device.
 *
 * @param [in] d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::clearRasErrors(devInfo *d)
{
	TRACING();

	ras *rasHandler = d->dev->getRAS();

	ze_result_t result = rasHandler->clearErrors();
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to clear RAS error counters on GPU {}: 0x{:X} ({})\n", d->index, result,
			l0_error_to_string(result));
		return result;
	}

	PRINT("Successfully cleared RAS error counters on GPU {}\n", d->index);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Sets the fan speed for the device.
 *
 * Supports percentage mode:
 * - "50%" or "50" - sets fixed speed to 50 percent
 * - "default" - resets to automatic/default mode
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setFanSpeed(devInfo *d)
{
	TRACING();
	int32_t fanId = -1;
	ze_result_t parseFanResult = getSelectedFanId(fanId);
	if (parseFanResult != ZE_RESULT_SUCCESS) {
		return parseFanResult;
	}
	std::string fanTarget = (fanId == -1) ? "ALL" : std::to_string(fanId);

	auto *fanHandler = reinterpret_cast<::fan *>(d->dev->getFan());
	if (fanHandler == nullptr) {
		ERR("Error: Device GPU {} does not have fan support.\n", d->index);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	std::string fanSpeedStr = configCmds[configCmdType::FANSPEED].val;
	std::transform(fanSpeedStr.begin(), fanSpeedStr.end(), fanSpeedStr.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	ze_result_t result = ZE_RESULT_SUCCESS;

	// Handle "default" mode - reset to automatic
	if (fanSpeedStr == "default") {
		result = fanHandler->setDefaultMode(fanId);
		if (result == ZE_RESULT_SUCCESS) {
			PRINT("Succeeded in setting fan {} to default (automatic) mode on GPU {}\n", fanTarget.c_str(), d->index);
		} else {
			ERR("Failed to set fan {} to default mode on GPU {}: 0x{:X} ({})\n", fanTarget.c_str(), d->index, result,
				l0_error_to_string(result));
		}
		return result;
	}

	// Parse fan speed value - can be:
	// - "50%" -> percentage
	// - "50" -> percentage
	std::string numericStr = fanSpeedStr;

	// Check for percentage suffix
	if (fanSpeedStr.length() > 0 && fanSpeedStr.back() == '%') {
		numericStr = fanSpeedStr.substr(0, fanSpeedStr.length() - 1);
	}

	// Validate that remaining string is numeric and parseable
	uint32_t speedRaw = 0;
	if (numericStr.empty() || !std::all_of(numericStr.begin(), numericStr.end(), ::isdigit) ||
		!parseUint32NoThrow(numericStr, speedRaw)) {
		ERR("Error: Invalid fan speed format: '{}'. Valid formats are:\n", fanSpeedStr.c_str());
		ERR("  - NN to set percentage (0-100)\n");
		ERR("  - NN% to set percentage (0-100)\n");
		ERR("  - default to reset to automatic mode\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	int32_t speedValue = static_cast<int32_t>(speedRaw);
	if (speedValue < 0 || speedValue > 100) {
		ERR("Error: Fan speed percentage must be between 0 and 100, got: {}\n", speedValue);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	result = fanHandler->setFixedSpeedPercent(speedValue, fanId);
	if (result == ZE_RESULT_SUCCESS) {
		PRINT("Succeeded in setting fan {} speed to {}% on GPU {}\n", fanTarget.c_str(), speedValue, d->index);
	} else {
		ERR("Failed to set fan {} speed to {}% on GPU {}: 0x{:X} ({})\n", fanTarget.c_str(), speedValue, d->index,
			result, l0_error_to_string(result));
	}

	return result;
}

/**
 * @brief Sets the fan curve in percent for the device.
 *
 * Expects one or more "temp:speed" points where speed is percent (0..100),
 * optionally with '%' suffix, and temperatures are strictly increasing.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setFanCurve(devInfo *d)
{
	TRACING();
	int32_t fanId = -1;
	ze_result_t parseFanResult = getSelectedFanId(fanId);
	if (parseFanResult != ZE_RESULT_SUCCESS) {
		return parseFanResult;
	}
	std::string fanTarget = (fanId == -1) ? "ALL" : std::to_string(fanId);

	auto *fanHandler = reinterpret_cast<::fan *>(d->dev->getFan());
	if (fanHandler == nullptr) {
		ERR("Error: Device GPU {} does not have fan support.\n", d->index);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	std::string curve = configCmds[configCmdType::FANCURVE].val;
	if (curve.empty()) {
		ERR("Error: fancurve value cannot be empty.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto points = split(curve, ',');
	if (points.empty()) {
		ERR("Error: invalid fancurve format. Expected temp:speed,temp:speed,...\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::vector<std::pair<uint32_t, int32_t>> table;
	table.reserve(points.size());
	uint32_t previousTemp = 0;
	bool first = true;

	for (const auto &entry : points) {
		size_t colonPos = entry.find(':');
		if (colonPos == std::string::npos || colonPos == 0 || colonPos + 1 >= entry.size()) {
			ERR("Error: invalid fancurve point '{}'. Expected temp:speed\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		std::string tempStr = entry.substr(0, colonPos);
		std::string speedStr = entry.substr(colonPos + 1);

		if (tempStr.empty() || !std::all_of(tempStr.begin(), tempStr.end(), ::isdigit)) {
			ERR("Error: invalid temperature '{}' in fancurve.\n", tempStr.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		if (!speedStr.empty() && speedStr.back() == '%') {
			speedStr = speedStr.substr(0, speedStr.size() - 1);
		} else if (speedStr.size() >= 3 && speedStr.substr(speedStr.size() - 3) == "rpm") {
			ERR("Error: --fancurve supports percent points only. Use --fancurve-rpm for RPM points.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		if (speedStr.empty() || !std::all_of(speedStr.begin(), speedStr.end(), ::isdigit)) {
			ERR("Error: invalid fan speed value in fancurve point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		uint32_t temp = 0;
		if (!parseUint32NoThrow(tempStr, temp)) {
			ERR("Error: invalid numeric value in fancurve point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (temp < FAN_CURVE_TEMP_MIN_C || temp > FAN_CURVE_TEMP_MAX_C) {
			ERR("Error: fancurve temperature must be in range {}..{} C.\n", FAN_CURVE_TEMP_MIN_C, FAN_CURVE_TEMP_MAX_C);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		uint32_t speedRaw = 0;
		if (!parseUint32NoThrow(speedStr, speedRaw)) {
			ERR("Error: invalid numeric value in fancurve point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (speedRaw > 100) {
			ERR("Error: fancurve percent speed must be in range 0..100.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		int32_t speed = static_cast<int32_t>(speedRaw);
		if (!first && temp <= previousTemp) {
			ERR("Error: fancurve temperatures must be strictly increasing.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		table.emplace_back(temp, speed);
		previousTemp = temp;
		first = false;
	}

	ze_result_t result = fanHandler->setSpeedTableMode(table, ZES_FAN_SPEED_UNITS_PERCENT, fanId);
	if (result == ZE_RESULT_SUCCESS) {
		PRINT("Succeeded in setting fan {} curve on GPU {} with {} points (percent)\n", fanTarget.c_str(), d->index,
			  table.size());
	} else {
		ERR("Failed to set fan {} curve on GPU {}: 0x{:X} ({})\n", fanTarget.c_str(), d->index, result,
			l0_error_to_string(result));
	}

	return result;
}

/**
 * @brief Sets the fan curve in RPM for the device.
 *
 * Expects one or more "temp:rpm" points where rpm is non-negative,
 * optionally with "rpm" suffix, and temperatures are strictly increasing.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation.
 */
ze_result_t cmdConfig::setFanCurveRpm(devInfo *d)
{
	TRACING();
	int32_t fanId = -1;
	ze_result_t parseFanResult = getSelectedFanId(fanId);
	if (parseFanResult != ZE_RESULT_SUCCESS) {
		return parseFanResult;
	}
	std::string fanTarget = (fanId == -1) ? "ALL" : std::to_string(fanId);

	auto *fanHandler = reinterpret_cast<::fan *>(d->dev->getFan());
	if (fanHandler == nullptr) {
		ERR("Error: Device GPU {} does not have fan support.\n", d->index);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	std::string curve = configCmds[configCmdType::FANCURVERPM].val;
	if (curve.empty()) {
		ERR("Error: fancurve-rpm value cannot be empty.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	auto points = split(curve, ',');
	if (points.empty()) {
		ERR("Error: invalid fancurve-rpm format. Expected temp:rpm,temp:rpm,...\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::vector<std::pair<uint32_t, int32_t>> table;
	table.reserve(points.size());
	uint32_t previousTemp = 0;
	bool first = true;

	for (const auto &entry : points) {
		size_t colonPos = entry.find(':');
		if (colonPos == std::string::npos || colonPos == 0 || colonPos + 1 >= entry.size()) {
			ERR("Error: invalid fancurve-rpm point '{}'. Expected temp:rpm\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		std::string tempStr = entry.substr(0, colonPos);
		std::string speedStr = entry.substr(colonPos + 1);

		if (tempStr.empty() || !std::all_of(tempStr.begin(), tempStr.end(), ::isdigit)) {
			ERR("Error: invalid temperature '{}' in fancurve-rpm.\n", tempStr.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		if (!speedStr.empty() && speedStr.back() == '%') {
			ERR("Error: --fancurve-rpm supports RPM points only. Use --fancurve for percent points.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (speedStr.size() >= 3 && speedStr.substr(speedStr.size() - 3) == "rpm") {
			speedStr = speedStr.substr(0, speedStr.size() - 3);
		}

		if (speedStr.empty() || !std::all_of(speedStr.begin(), speedStr.end(), ::isdigit)) {
			ERR("Error: invalid RPM value in fancurve-rpm point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		uint32_t temp = 0;
		if (!parseUint32NoThrow(tempStr, temp)) {
			ERR("Error: invalid numeric value in fancurve-rpm point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (temp < FAN_CURVE_TEMP_MIN_C || temp > FAN_CURVE_TEMP_MAX_C) {
			ERR("Error: fancurve-rpm temperature must be in range {}..{} C.\n", FAN_CURVE_TEMP_MIN_C,
				FAN_CURVE_TEMP_MAX_C);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		uint32_t speedRaw = 0;
		if (!parseUint32NoThrow(speedStr, speedRaw)) {
			ERR("Error: invalid numeric value in fancurve-rpm point '{}'.\n", entry.c_str());
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (speedRaw < static_cast<uint32_t>(FAN_CURVE_RPM_MIN) ||
			speedRaw > static_cast<uint32_t>(FAN_CURVE_RPM_MAX)) {
			ERR("Error: fancurve-rpm speed must be in range {}..{} RPM.\n", FAN_CURVE_RPM_MIN, FAN_CURVE_RPM_MAX);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		int32_t speed = static_cast<int32_t>(speedRaw);
		if (!first && temp <= previousTemp) {
			ERR("Error: fancurve-rpm temperatures must be strictly increasing.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		table.emplace_back(temp, speed);
		previousTemp = temp;
		first = false;
	}

	ze_result_t result = fanHandler->setSpeedTableMode(table, ZES_FAN_SPEED_UNITS_RPM, fanId);
	if (result == ZE_RESULT_SUCCESS) {
		PRINT("Succeeded in setting fan {} curve on GPU {} with {} points (rpm)\n", fanTarget.c_str(), d->index,
			  table.size());
	} else {
		ERR("Failed to set fan {} curve on GPU {}: 0x{:X} ({})\n", fanTarget.c_str(), d->index, result,
			l0_error_to_string(result));
	}

	return result;
}

/**
 * @brief Checks whether --coldreset may go ahead on a GPU, and says why not when it may not.
 *
 * The GPU's PCIe slot must be one that xpu-smi can power-cycle. No override changes that, so it
 * is checked first, and the overrides of the checks after it are not suggested. Then the reset
 * aborts if processes are using the GPU (override with --ignore-gpu-user-processes) or if other
 * PCI devices share the slot (override with --force-reset-gpus). Both overrides are read from
 * the command's options.
 *
 * @param[in] d       The GPU: its index, as shown to the user, and its device, for the PCI BDF.
 * @param[in] lookups Where the state of the system comes from; tests pass fakes.
 * @retval ZE_RESULT_SUCCESS                    The cold reset may go ahead.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  The GPU's slot cannot be power-cycled.
 * @retval ZE_RESULT_ERROR_UNKNOWN              The slot's capabilities could not be read.
 * @retval ZE_RESULT_ERROR_HANDLE_OBJECT_IN_USE Processes have the GPU open.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE        Other PCI devices share the GPU's slot.
 */
ze_result_t cmdConfig::checkColdResetPreconditions(devInfo *d, const ColdResetLookups &lookups)
{
	const uint32_t gpu = d->index;
	const std::string bdf = d->dev->getBDFStr();

	const SlotPowerInfo slot = lookups.slotPower(bdf);
	if (slot.support == SlotPowerSupport::NoPowerController) {
		ERR("Cold reset is not supported on GPU {} ({}): PCIe root port {} cannot power-cycle its slot "
			"(SltCap PwrCtrl{} HotPlug{}).\n",
			gpu, bdf, slot.rootPortBdf, slot.powerController ? '+' : '-', slot.hotPlugCapable ? '+' : '-');
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	if (slot.support == SlotPowerSupport::NoSlotControl) {
		if (slot.powerControl.empty()) {
			ERR("Cold reset is not supported on GPU {} ({}): xpu-smi has no power control for its PCIe slot on this "
				"system.\n",
				gpu, bdf);
		} else {
			ERR("Cold reset is not supported on GPU {} ({}): the slot of PCIe root port {} has no power control at "
				"{}.\n",
				gpu, bdf, slot.rootPortBdf, slot.powerControl);
		}
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	if (slot.support == SlotPowerSupport::Unknown) {
		if (slot.rootPortBdf.empty()) {
			ERR("Cold reset aborted: could not find the PCIe root port above GPU {} ({}).\n", gpu, bdf);
		} else {
			ERR("Cold reset aborted: could not read the slot capabilities of PCIe root port {} above GPU {} ({}); "
				"reading them needs root privileges (CAP_SYS_ADMIN).\n",
				slot.rootPortBdf, gpu, bdf);
		}
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	if (!configCmds[configCmdType::IGNORE_GPU_USER_PROCESSES].enabled) {
		std::vector<uint32_t> pids = lookups.gpuProcesses(bdf);
		if (!pids.empty()) {
			ERR("Cold reset aborted: {} process(es) are currently using GPU {} ({}):\n", pids.size(), gpu, bdf);
			for (uint32_t pid : pids) {
				std::string procName = GETPROCESSNAME(pid);
				ERR("  PID {} ({})\n", pid, procName.empty() ? "<unknown>" : procName.c_str());
			}
			ERR("Terminate these processes and re-run, or pass --ignore-gpu-user-processes to\n"
				"proceed.\n");
			return ZE_RESULT_ERROR_HANDLE_OBJECT_IN_USE;
		}
	}

	if (!configCmds[configCmdType::FORCE_RESET_GPUS].enabled) {
		std::vector<std::string> peers = lookups.slotPeers(bdf);
		if (!peers.empty()) {
			ERR("Cold reset aborted: {} other PCI device(s) share the PCIe slot with GPU {} ({})\n"
				"and would be reset by this operation:\n",
				peers.size(), gpu, bdf);
			for (const auto &peerBdf : peers) {
				ERR("  {}\n", peerBdf);
			}
			ERR("Pass --force-reset-gpus to proceed and reset all listed devices.\n");
			return ZE_RESULT_ERROR_NOT_AVAILABLE;
		}
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Cold resets the device via PCIe slot power cycle.
 *
 * Aborts if the GPU's slot cannot be power-cycled, if processes are using the GPU
 * (override with --ignore-gpu-user-processes) or if other PCI devices share the slot
 * (override with --force-reset-gpus); see checkColdResetPreconditions().
 *
 * On success the process exits via std::_Exit(0) because the GPU has
 * disappeared and re-enumerated; outstanding Level Zero handles are no
 * longer valid and clean teardown is unsafe.
 *
 * @param d Device information structure.
 *
 * @return ze_result_t Result of the operation. The function does not return
 *         on success (process exits).
 */
ze_result_t cmdConfig::coldResetDevice(devInfo *d)
{
	TRACING();

	static constexpr ColdResetLookups systemState{
		.slotPower = getSlotPowerSupport,
		.gpuProcesses = getGpuProcessesByBdf,
		.slotPeers = getDevicesSharingSlotWith,
	};
	if (const ze_result_t allowed = checkColdResetPreconditions(d, systemState); allowed != ZE_RESULT_SUCCESS) {
		return allowed;
	}

	const std::string bdfStr = d->dev->getBDFStr();
	PRINT("Performing cold reset on GPU {} ({}). Please wait ...\n", d->index, bdfStr);

	// Exiting between slot power off and re-enumeration leaves the GPU off the bus.
	const auto resetting = xpum::watchdog::suspend("GPU cold reset");

	ze_result_t result = d->dev->coldResetDevice();
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to cold reset device: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	PRINT("Cold reset succeeded for GPU {}\n", d->index);
	std::fflush(stdout);
	std::_Exit(0);
	return ZE_RESULT_SUCCESS;
}

namespace {

using ConfigCmdMap = std::unordered_map<configCmdType, configCmdStruct>;

/**
 * @brief Clears @p cmds and declares config's options on @p sub, bound into it.
 *
 * run() and needs() share this declaration, so they cannot disagree about a flag.
 *
 * @param[in,out] sub          App to declare the options on.
 * @param[out]    cmds         Receives each option's value as @p sub parses.
 * @param[out]    isQueryMode  Cleared when a setting option is parsed.
 */
void declareOptions(CLI::App &sub, ConfigCmdMap &cmds, bool &isQueryMode)
{
	for (auto &[k, v] : cmds) {
		v.enabled = false;
		v.val.clear();
	}

	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", cmds[configCmdType::CONFIGJSON].enabled, "Print result in JSON format");
	sub.add_option("-d,--device,--id", cmds[configCmdType::CONFIGDEVICE].val,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1)")
		->each([&cmds](const std::string &) { cmds[configCmdType::CONFIGDEVICE].enabled = true; });
	sub.add_option("-t,--tile", cmds[configCmdType::TILE].val, "Tile ID")->each([&cmds](const std::string &) {
		cmds[configCmdType::TILE].enabled = true;
	});
	sub.add_option("--set-health-status", cmds[configCmdType::SET_HEALTH_STATUS].val,
				   "Set device health status (" + settableHealthStatusList("|") + "), requires root privileges")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::SET_HEALTH_STATUS].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--frequencyrange", cmds[configCmdType::FREQUENCYRANGE].val,
				   "Set frequency range (MHz), e.g. minFreq:maxFreq")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::FREQUENCYRANGE].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--frequencylock", cmds[configCmdType::FREQUENCYLOCK].val,
				   "Lock GT frequency to a single value (MHz); sets min == max")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::FREQUENCYLOCK].enabled = true;
			isQueryMode = false;
		});
	sub.add_flag("--resetfrequencyrange", cmds[configCmdType::RESETFREQUENCYRANGE].enabled,
				 "Reset frequency range to the hardware default");
	sub.add_option("--powerlimit", cmds[configCmdType::POWERLIMIT].val, "Set power limit (W)")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::POWERLIMIT].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--standby", cmds[configCmdType::STANDBYMODE].val, "Set standby mode")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::STANDBYMODE].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--scheduler", cmds[configCmdType::SCHEDULERMODE].val, "Set scheduler mode")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::SCHEDULERMODE].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--memoryecc", cmds[configCmdType::MEMORYECC].val, "Enable (1) or disable (0) ECC")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::MEMORYECC].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--pciedowngrade", cmds[configCmdType::PCIEDOWNGRADE].val, "Set PCIe generation downgrade")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::PCIEDOWNGRADE].enabled = true;
			isQueryMode = false;
		});
	sub.add_flag("--reset", cmds[configCmdType::RESET].enabled, "Reset the GPU");
	sub.add_option("--powertype", cmds[configCmdType::POWERTYPE].val, "Power type")->each([&cmds](const std::string &) {
		cmds[configCmdType::POWERTYPE].enabled = true;
	});
	sub.add_flag("--clear-ras-errors", cmds[configCmdType::CLEARRAS].enabled, "Clear RAS error counters");
	sub.add_option("--fanspeed", cmds[configCmdType::FANSPEED].val,
				   "Set fan speed (%). Use --fanid to target a specific fan; omit for all fans")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::FANSPEED].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--fancurve", cmds[configCmdType::FANCURVE].val,
				   "Set fan curve as temp:speed pairs, e.g. 50:20,80:60,100:100")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::FANCURVE].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--fancurve-rpm", cmds[configCmdType::FANCURVERPM].val,
				   "Set fan curve in RPM as temp:rpm pairs, e.g. 50:800,80:1200")
		->each([&cmds, &isQueryMode](const std::string &) {
			cmds[configCmdType::FANCURVERPM].enabled = true;
			isQueryMode = false;
		});
	sub.add_option("--fanid", cmds[configCmdType::FANID].val, "Target fan ID (-1 = all fans, 0..N-1 = specific fan)")
		->each([&cmds](const std::string &) { cmds[configCmdType::FANID].enabled = true; });
	sub.add_flag("--coldreset", cmds[configCmdType::COLDRESET].enabled,
				 "Cold-reset the device (requires PCI BDF address for --device, not a device index)");
	sub.add_flag("--ignore-gpu-user-processes", cmds[configCmdType::IGNORE_GPU_USER_PROCESSES].enabled,
				 "Skip check for running GPU user processes before reset");
	sub.add_flag("--force-reset-gpus", cmds[configCmdType::FORCE_RESET_GPUS].enabled,
				 "Force GPU reset even if user processes are present");
}

} // namespace

/**
 * @brief Power-cycling the slot for --coldreset needs Admin.
 *
 * --reset stays on sysman: zeInit would open render fds and GuC exec queues on
 * the device, which go stale across the reset, and tearing them down at exit
 * makes xe emit a "Missing outer runtime PM protection" WARN.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  @p cmdArgs does not parse; run() reports why.
 * @retval {.driver = DriverMode::SysmanOnly}  --reset.
 * @retval planFromOptions()             Otherwise: --coldreset requires Admin (see configCmds). The
 *                                       configuration report's core ECC flag needs no engine.
 */
CommandPlan cmdConfig::needs(std::span<char *const> cmdArgs) const
{
	ConfigCmdMap parsed = configCmds;
	bool isQueryMode = true;
	CLI::App sub;
	declareOptions(sub, parsed, isQueryMode);
	if (!parsesCleanly(sub, cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	CommandPlan plan = planFromOptions(parsed);
	plan.driver = std::max(plan.driver, DriverMode::NoEngines);
	// zeInit's render fds and exec queues would go stale across the reset; see above.
	if (parsed[configCmdType::RESET].enabled) {
		plan.driver = DriverMode::SysmanOnly;
	}
	return plan;
}

/**
 * @brief Resets reach the device through PCI sysfs, so they run even when Level Zero finds no usable GPU.
 *
 * A wedged GPU is not reported by Level Zero, alone or next to working ones;
 * --reset and --coldreset then resolve its BDF with findDeviceForRecovery().
 * Unlike needs(), this matches the plain flags only: a spelling CLI11 also
 * accepts, such as --reset=true, keeps a driver failure fatal (fails closed).
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval true   @p cmdArgs contains --reset or --coldreset.
 * @retval false  Otherwise.
 */
bool cmdConfig::recoversWithoutDriver(std::span<char *const> cmdArgs) const
{
	return std::ranges::any_of(cmdArgs,
							   [](std::string_view token) { return token == "--reset" || token == "--coldreset"; });
}

/**
 * @brief Executes the config run.
 *
 * @return int Returns 0 on success.
 */
int cmdConfig::run(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;
	ze_result_t result;
	bool isQueryMode = true;

	CLI::App sub{"Configure GPU settings", "config"};
	declareOptions(sub, configCmds, isQueryMode);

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

	// Flags that constitute a write (non-query) operation
	if (configCmds[configCmdType::RESET].enabled || configCmds[configCmdType::CLEARRAS].enabled ||
		configCmds[configCmdType::COLDRESET].enabled || configCmds[configCmdType::RESETFREQUENCYRANGE].enabled) {
		isQueryMode = false;
	}

	// --frequencyrange and --frequencylock are mutually exclusive
	if (configCmds[configCmdType::FREQUENCYRANGE].enabled && configCmds[configCmdType::FREQUENCYLOCK].enabled) {
		ERR("Error: --frequencyrange and --frequencylock are mutually exclusive.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// --frequencyrange and --resetfrequencyrange target the same setting; applying both in one
	// invocation would leave the result dependent on command iteration order.
	if (configCmds[configCmdType::RESETFREQUENCYRANGE].enabled && configCmds[configCmdType::FREQUENCYRANGE].enabled) {
		ERR("--resetfrequencyrange cannot be combined with --frequencyrange.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Check the --set-health-status value here, before any device is looked up, so a bad value does not leave the
	// other settings of the same command applied.
	if (configCmds[configCmdType::SET_HEALTH_STATUS].enabled &&
		!parseHealthStatus(configCmds[configCmdType::SET_HEALTH_STATUS].val).has_value()) {
		return rejectHealthStatus(configCmds[configCmdType::SET_HEALTH_STATUS].val);
	}

	// Check if the device ID is provided
	if (configCmds[configCmdType::CONFIGDEVICE].val.empty()) {
		ERR("Device ID is required.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (configCmds[configCmdType::COLDRESET].enabled) {
		const std::string &devArg = configCmds[configCmdType::CONFIGDEVICE].val;
		if (!isValidBdf(devArg)) {
			ERR("Cold reset requires a PCI BDF address in DDDD:BB:DD.F format "
				"(e.g. 0000:4d:00.0), not a device ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	// Resets are recoveries: they reach a device Level Zero does not report, such as a wedged one, through sysfs.
	const char *deviceSpec = configCmds[configCmdType::CONFIGDEVICE].val.c_str();
	const bool recovery = configCmds[configCmdType::RESET].enabled || configCmds[configCmdType::COLDRESET].enabled;
	result = recovery ? args->sm.findDeviceForRecovery(deviceSpec, &deviceList)
					  : args->sm.findDevice(deviceSpec, &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'.\n",
			configCmds[configCmdType::CONFIGDEVICE].val.c_str());
		return result;
	}

	// A device found through PCI alone has no sysman modules, so only the resets can act on it.
	if (const auto pciOnly = std::ranges::find_if(deviceList, [](const devInfo &d) { return d.dev->isPciOnly(); });
		pciOnly != deviceList.end()) {
		for (const auto &[type, cmd] : configCmds) {
			if (cmd.enabled && cmd.func != nullptr && type != configCmdType::RESET &&
				type != configCmdType::COLDRESET) {
				ERR("{} needs a working Level Zero driver; {} is reached through PCI alone, so only --reset and "
					"--coldreset can act on it.\n",
					configCmdName(type), pciOnly->dev->getBDFStr());
				return ZE_RESULT_ERROR_INVALID_ARGUMENT;
			}
		}
	}

	if (configCmds[configCmdType::RESET].enabled) {
		if (configCmds[configCmdType::TILE].enabled) {
			ERR("Reset does not support tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (deviceList.size() != 1) {
			ERR("Reset requires a single device ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	if (configCmds[configCmdType::COLDRESET].enabled) {
		if (configCmds[configCmdType::TILE].enabled) {
			ERR("Cold reset does not support tile ID.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (deviceList.size() != 1) {
			ERR("Cold reset requires a single PCI BDF.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	}

	// If this is query mode, display configuration
	if (isQueryMode) {
		if (configCmds[configCmdType::CONFIGJSON].enabled) {
			if (deviceList.size() == 1) {
				std::string jsonOut = buildDeviceConfigJson(&deviceList[0], 0);
				PRINT("{}\n", jsonOut.c_str());
			} else {
				std::ostringstream out;
				out << "[\n";
				for (size_t i = 0; i < deviceList.size(); ++i) {
					out << buildDeviceConfigJson(&deviceList[i], 4);
					if (i + 1 < deviceList.size()) {
						out << ",";
					}
					out << "\n";
				}
				out << "]\n";
				PRINT("{}", out.str().c_str());
			}
		} else {
			for (auto &device : deviceList) {
				displayDeviceConfig(&device);
			}
		}
		return ZE_RESULT_SUCCESS;
	}

	// Apply the requested set commands. An unsupported command on an iGPU is skipped, not
	// failed, since it may still apply to other selected devices. Only report UNSUPPORTED
	// if nothing ran; a real execution error always takes precedence.
	ze_result_t firstError = ZE_RESULT_SUCCESS;
	bool hadError = false;			  // a supported command ran but failed
	bool anyCommandAttempted = false; // a supported command ran on at least one device
	bool skippedUnsupported = false;  // a command was skipped as unsupported on the target device

	for (auto &device : deviceList) {
		for (const auto &cmd : configCmds) {
			if (cmd.second.enabled && cmd.second.func != nullptr) {
				if (device.dev->isIGPU() && !cmd.second.canRunOnIGPU) {
					INFO("Command {} is not supported on integrated GPU (BDF: {}), skipping\n",
						 configCmdName(cmd.first), device.dev->getBDFStr());
					skippedUnsupported = true;
					continue;
				}
				anyCommandAttempted = true;
				result = (this->*cmd.second.func)(&device);
				if (result != ZE_RESULT_SUCCESS) {
					if (!hadError) {
						firstError = result;
						hadError = true;
					}
					// Continue processing other devices/commands instead of early return
					ERR("Failed to apply configuration to GPU {}, continuing with remaining devices...\n",
						device.index);
				}
			}
		}
	}

	if (hadError) {
		return firstError;
	}
	if (skippedUnsupported && !anyCommandAttempted) {
		ERR("Requested command(s) are not supported on the selected device(s).\n");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	return ZE_RESULT_SUCCESS;
}
