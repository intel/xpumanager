/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "power.h"
#include "device.h"
#include "dynload.h"
#include <bit>
#include "firmware.h"
#include "sysman_retry.h"
#include <algorithm>
#include <thread>
#include <map>
#include <memory>
#include <chrono>
#include <system_error>
#include <tuple>

/**
 * @brief Finds the first limit of one domain and level.
 *
 * @param[in] limits The limits to search.
 * @param[in] domain The domain.
 * @param[in] level  The level.
 * @return The limit, or nullptr when there is none.
 */
const PowerLimitExt *power::findLimit(std::span<const PowerLimitExt> limits, zes_power_domain_t domain,
									  zes_power_level_t level) noexcept
{
	const auto it =
		std::ranges::find_if(limits, [&](const PowerLimitExt &l) { return l.domain == domain && l.level == level; });
	return it == limits.end() ? nullptr : &*it;
}

const PowerLimitExt *power::findReportedLimit(std::span<const PowerLimitExt> limits,
											  std::optional<zes_power_level_t> level) noexcept
{
	constexpr zes_power_domain_t domain = ZES_POWER_DOMAIN_CARD;
	if (level) {
		return findLimit(limits, domain, *level);
	}
	if (const auto *sustained = findLimit(limits, domain, ZES_POWER_LEVEL_SUSTAINED)) {
		return sustained;
	}
	return findLimit(limits, domain, ZES_POWER_LEVEL_BURST);
}

/**
 * @brief Maps a Level Zero power domain to its spelled-out name.
 *
 * Used for log output and, via getEnergyPerTile()'s @c domainUsed out-parameter, to title the
 * energy row in @c xpu-smi @c stats after the domain the reading actually came from.
 *
 * @param domain Domain reported in zes_power_ext_properties_t::domain.
 * @return Static string, never null; "Unknown" for domains this build does not name.
 */
const char *power::domainName(zes_power_domain_t domain)
{
	switch (domain) {
	case ZES_POWER_DOMAIN_CARD:
		return "Card";
	case ZES_POWER_DOMAIN_PACKAGE:
		return "Package";
	case ZES_POWER_DOMAIN_STACK:
		return "Stack";
	case ZES_POWER_DOMAIN_MEMORY:
		return "Memory";
	case ZES_POWER_DOMAIN_GPU:
		return "GPU";
	case ZES_POWER_DOMAIN_UNKNOWN:
	default:
		return "Unknown";
	}
}

/**
 * @brief Helper function to parse device ID from hexadecimal string
 *
 * @param hexKey Hexadecimal string representation of device ID
 * @return uint32_t Parsed device ID
 */
uint32_t power::parseDeviceId(const std::string &hexKey) { return (uint32_t)std::stoul(hexKey, nullptr, 16); }

/**
 * @brief Helper function to load threshold data from JSON into a map
 *
 * This function checks if the JSON object contains the specified key,
 * and if so, iterates through its items to populate the target map
 * with device ID to threshold value mappings.
 *
 * @param thresholdsJson JSON object containing threshold data
 * @param key Key to look for in the JSON object
 * @param setter Function to call for each device threshold pair
 */
void power::loadThresholdSection(const nlohmann::json &thresholdsJson, const std::string &key,
								 std::function<void(uint32_t, uint64_t)> setter)
{
	if (thresholdsJson.contains(key)) {
		for (const auto &[deviceKey, value] : thresholdsJson[key].items()) {
			uint32_t deviceId = parseDeviceId(deviceKey);
			setter(deviceId, value.get<uint64_t>());
		}
	}
}

/**
 * @brief Constructor for the power class
 *
 * Initializes the power management object with default values. Power thresholds are loaded on
 * the first getThrottlePowerMw() or ensureThrottlePowerLoaded() call, as reading the TDP from the
 * AMC needs the device context.
 */
power::power()
	: powerCount(0), powerHandles(nullptr), zeDeviceHandle(nullptr), deviceHandle(nullptr),
	  thresholds(std::make_unique<PowerThresholds>()), defaultThrottlePower(DEFAULT_THROTTLE_POWER),
	  energyDomainMissingLogged({false, false}), perTileEnergyDomainMissingLogged(false)
{}

/**
 * @brief Reads the Thermal Design Power (TDP) from the AMC FRU data
 *
 * Reading the AMC initializes it, so this runs from the first getThrottlePowerMw() or
 * ensureThrottlePowerLoaded() call rather than from init(), keeping that cost off commands that
 * never ask for the threshold.
 *
 * A failed read is not final. The AMC reports a card whose bus another process holds (a firmware
 * update, a discovery run) the same way as a FRU without a TDP, so the read is tried again on the
 * next call instead of leaving this process on the config value.
 *
 * @param [out] watts TDP in watts, set only when the AMC returned one.
 * @return bool true when the answer is final: the TDP was read, or the device has no AMC to ask.
 */
bool power::readAmcThrottlePower(uint64_t &watts)
{
	if (!deviceHandle || !deviceHandle->hasAmc()) {
		return true;
	}
	firmware *fw = deviceHandle->getFirmware();
	if (!fw) {
		return true;
	}
	const std::string bdf = deviceHandle->getPCI()->getBDFStr();
	uint32_t tdpWatts = 0;
	if (fw->getAmcTdpWatts(bdf.c_str(), &tdpWatts) == ZE_RESULT_SUCCESS && tdpWatts > 0) {
		DBG("Power threshold for device {} from AMC TDP: {} W\n", bdf.c_str(), tdpWatts);
		watts = tdpWatts;
		return true;
	}
	DBG("TDP not available from AMC for device {}, using config thresholds for now\n", bdf.c_str());
	return false;
}

/**
 * @brief Loads the power thresholds from device_thresholds.json
 *
 * Supplies the threshold when the AMC does not: the device-specific "tdps" entry, else the
 * "power_tdp" default, else DEFAULT_THROTTLE_POWER. See getThrottlePowerMw() for the full order.
 */
void power::loadConfigThresholds()
{
	try {
		std::ifstream configFile(std::string(XPUM_CONFIG_DIR) + std::string("device_thresholds.json"));

		if (configFile.is_open()) {
			nlohmann::json configJson;
			configFile >> configJson;
			configFile.close();

			if (configJson.contains("default_thresholds") && configJson["default_thresholds"].contains("power_tdp")) {
				defaultThrottlePower = configJson["default_thresholds"]["power_tdp"].get<uint64_t>();
			}

			if (configJson.contains("power_thresholds")) {
				auto powerThresholdsJson = configJson["power_thresholds"];
				loadThresholdSection(powerThresholdsJson, "tdps", [this](uint32_t deviceId, uint64_t value) {
					thresholds->setThrottlePower(deviceId, value);
				});
			} else {
				DBG("Power thresholds config file section not found, using defaults\n");
			}
		}
	} catch (const std::exception &e) {
		ERR("Error loading power thresholds config: {}\n", e.what());
		DBG("Using default power thresholds\n");
	}
}

/**
 * @brief Destructor for the power class
 *
 * This destructor performs cleanup operations for the power management
 * object, releasing allocated memory for power domain handles and ensuring
 * proper resource deallocation when the power object is destroyed.
 */
power::~power()
{
	// A preload thread uses this object, so it has to finish first
	thresholds->waitPreload();
	if (powerHandles) {
		delete[] powerHandles;
		powerHandles = nullptr;
	}
}

/**
 * @brief PowerThresholds getter method
 */
uint64_t PowerThresholds::getThrottlePower(uint32_t deviceId, uint64_t defaultValue) const
{
	auto it = healthDeviceToTdps.find(deviceId);
	return (it != healthDeviceToTdps.end()) ? it->second : defaultValue;
}

/**
 * @brief PowerThresholds setter method
 */
void PowerThresholds::setThrottlePower(uint32_t deviceId, uint64_t value) { healthDeviceToTdps[deviceId] = value; }

/**
 * @brief Computes the average power of an energy counter interval, in milliwatts.
 *
 * The power health check compares this with getThrottlePowerMw() in milliwatts. Comparing in
 * whole watts would round the measured power and a limit that is not a whole number of watts,
 * such as a PL2 of 250.6 W, in different ways, so power near the limit could be reported on the
 * wrong side of it.
 *
 * The quotient and the remainder are scaled separately, so the result does not overflow for any
 * interval shorter than about 580 years.
 *
 * @param[in] energyUj   Energy used over the interval, in microjoules.
 * @param[in] intervalUs Length of the interval, in microseconds.
 * @return The average power in milliwatts, rounded down; 0 when @p intervalUs is 0.
 */
uint64_t power::averagePowerMw(uint64_t energyUj, uint64_t intervalUs) noexcept
{
	if (intervalUs == 0) {
		return 0;
	}
	// 1 uJ / 1 us is 1 W, so the ratio is scaled by 1000 for milliwatts.
	return energyUj / intervalUs * 1000 + energyUj % intervalUs * 1000 / intervalUs;
}

/**
 * @brief Checks that a card burst limit (PL2) is usable as the power health threshold.
 *
 * A PL2 above MAX_PLAUSIBLE_BURST_LIMIT_MW, such as UINT32_MAX mW (4.29 MW), is a bad or
 * sentinel value from the driver, not a power cap. Taking it as the threshold would keep power
 * health OK whatever the card draws, so getThrottlePowerMw() falls back to the TDP instead.
 *
 * @param[in] limitMw The burst limit in milliwatts.
 * @return true when @p limitMw is above 0 and at most MAX_PLAUSIBLE_BURST_LIMIT_MW.
 */
bool power::isPlausibleBurstLimitMw(uint32_t limitMw) noexcept
{
	return limitMw > 0 && limitMw <= MAX_PLAUSIBLE_BURST_LIMIT_MW;
}

/**
 * @brief Checks whether the hardware ignores a power limit.
 *
 * By the Level Zero specification, zes_power_limit_ext_desc_t::enabled tells whether a limit is
 * enforced, and is ignored when zes_power_limit_ext_desc_t::enabledStateLocked is true. A limit
 * is therefore ignored only when its enabled state is not locked and it is disabled. The Linux
 * driver locks the enabled state of every limit and does not fill in enabled, so checking
 * enabled alone would treat every Linux limit as ignored.
 *
 * @param[in] desc The limit, as zesPowerGetLimitsExt() returns it.
 * @return true when the enabled state is not locked and the limit is disabled.
 */
bool power::isLimitIgnored(const zes_power_limit_ext_desc_t &desc) noexcept
{
	return !desc.enabledStateLocked && !desc.enabled;
}

/**
 * @brief Checks a requested power limit against a power domain's reported minimum.
 *
 * Sysman reports -1 when a domain has no minimum (every product but CRI on Linux).
 *
 * @param[in] limitMw    The requested limit, in milliwatts.
 * @param[in] minLimitMw zes_power_properties_t::minLimit of the domain, in milliwatts.
 * @retval true  The domain has a minimum and @p limitMw is below it.
 * @retval false The domain has no minimum, or @p limitMw is at or above it.
 */
bool power::isBelowMinLimit(uint32_t limitMw, int32_t minLimitMw) noexcept
{
	return minLimitMw > 0 && limitMw < static_cast<uint32_t>(minLimitMw);
}

/**
 * @brief Formats the settable power limit range of a domain in whole watts.
 *
 * The CLI takes whole watts, so the lower bound is the minimum rounded up; it is 1 when the
 * domain reports no minimum. The upper bound is the maximum rounded down.
 *
 * @param[in] minLimitMw zes_power_properties_t::minLimit, in milliwatts; 0 or less is none.
 * @param[in] maxLimitMw zes_power_properties_t::maxLimit, in milliwatts; must be above 0.
 * @retval std::string The range, e.g. "188 to 375".
 */
std::string power::limitRangeW(int32_t minLimitMw, int32_t maxLimitMw)
{
	const int64_t minW = minLimitMw > 0 ? (int64_t{minLimitMw} + 999) / 1000 : 1;
	return std::to_string(minW) + " to " + std::to_string(maxLimitMw / 1000);
}

/**
 * @brief Formats a power in milliwatts as watts for health output.
 *
 * Whole watts are written without a fraction, so a threshold from the TDP or the config file
 * reads as before, e.g. "300". Otherwise the milliwatts are kept, without trailing zeros, e.g.
 * "250.6", so the value is never rounded across the threshold it is compared with.
 *
 * @param[in] milliwatts The power in milliwatts.
 * @return The power in watts, without a unit.
 */
std::string power::formatMwAsWatts(uint64_t milliwatts)
{
	std::string text = std::to_string(milliwatts / 1000);
	if (const uint64_t fraction = milliwatts % 1000; fraction != 0) {
		std::string digits = std::to_string(fraction);
		digits.insert(0, 3 - digits.size(), '0');
		digits.erase(digits.find_last_not_of('0') + 1);
		text += '.' + digits;
	}
	return text;
}

/**
 * @brief Names a power health threshold source for health output.
 *
 * Used in the power health Warning description, e.g. "(power limit PL2)" or "(TDP)", so the
 * user can tell which value the power was compared with.
 *
 * @param[in] source Where getThrottlePowerMw() took the threshold from.
 * @return Static string, never null; "threshold" for a config file value or an unknown source.
 */
const char *power::throttlePowerSourceName(ThrottlePowerSource source) noexcept
{
	switch (source) {
	case ThrottlePowerSource::BurstLimit:
		return "power limit PL2";
	case ThrottlePowerSource::AmcTdp:
		return "TDP";
	case ThrottlePowerSource::Config:
		return "threshold";
	}
	return "threshold";
}

/**
 * @brief Gets the power health threshold for a card burst limit (PL2).
 *
 * The threshold is PL2 x (100 + BURST_LIMIT_GUARD_BAND_PERCENT) / 100. It need not be a whole
 * number of milliwatts, e.g. 375.01 W gives 393.7605 W; it is rounded up, so that a measured
 * power in milliwatts is at or above the returned value exactly when it is at or above the
 * unrounded threshold.
 *
 * @param[in] burstLimitMw The burst limit in milliwatts.
 * @return The threshold in milliwatts.
 */
uint64_t power::burstLimitThresholdMw(uint32_t burstLimitMw) noexcept
{
	constexpr uint64_t scale = 100 + BURST_LIMIT_GUARD_BAND_PERCENT;
	return (static_cast<uint64_t>(burstLimitMw) * scale + 99) / 100;
}

/**
 * @brief Builds the power health Warning description.
 *
 * Shows the measured power, the threshold it was compared with and where the threshold came
 * from. For a threshold from PL2 the PL2 value and the guard band are shown too, e.g.
 * "Unhealthy power domain value, 112 >= 105 (power limit PL2 100 W + 5% guard band)", so the
 * user sees both the cap they set and the value actually used.
 *
 * @param[in] powerMw      The measured power in milliwatts.
 * @param[in] thresholdMw  The threshold in milliwatts.
 * @param[in] source       Where the threshold came from.
 * @param[in] burstLimitMw The PL2 in milliwatts; used only when @p source is BurstLimit.
 * @return The description.
 */
std::string power::powerHealthWarning(uint64_t powerMw, uint64_t thresholdMw, ThrottlePowerSource source,
									  uint32_t burstLimitMw)
{
	std::string origin = throttlePowerSourceName(source);
	if (source == ThrottlePowerSource::BurstLimit) {
		origin += ' ' + formatMwAsWatts(burstLimitMw) + " W + " + std::to_string(BURST_LIMIT_GUARD_BAND_PERCENT) +
				  "% guard band";
	}
	return "Unhealthy power domain value, " + formatMwAsWatts(powerMw) + " >= " + formatMwAsWatts(thresholdMw) + " (" +
		   origin + ")";
}

/**
 * @brief Gets the power health threshold for a specific device
 *
 * The threshold is taken from the first of these that provides one:
 * 1. The card's configured burst power limit (PL2), as power::getReportedLimit() reads it, plus
 *    a BURST_LIMIT_GUARD_BAND_PERCENT guard band (see burstLimitThresholdMw()). This is the limit
 *    xpu-smi config --powerlimit <W> --powertype burst sets, so a customer power cap is honored;
 *    the guard band keeps a card that firmware holds at the cap from reading as Warning. It is
 *    read on every call, as it can be changed at any time.
 * 2. The Thermal Design Power (TDP) in the AMC FRU data, when the device has an AMC.
 * 3. The device-specific "tdps" entry in device_thresholds.json.
 * 4. The "power_tdp" default in device_thresholds.json.
 * 5. DEFAULT_THROTTLE_POWER.
 *
 * The threshold is returned in milliwatts, as PL2 need not be a whole number of watts; the
 * other sources are in watts and are converted.
 *
 * @param[in]  pciDeviceId  PCI device ID to lookup device-specific threshold
 * @param[out] source       Optional. Set to where the threshold came from.
 * @param[out] burstLimitMw Optional. Set to the PL2 the threshold came from, 0 for other sources.
 * @return uint64_t Power health threshold in milliwatts
 */
uint64_t power::getThrottlePowerMw(uint32_t pciDeviceId, ThrottlePowerSource *source, uint32_t *burstLimitMw)
{
	auto setSource = [source](ThrottlePowerSource s) {
		if (source) {
			*source = s;
		}
	};
	if (burstLimitMw) {
		*burstLimitMw = 0;
	}

	if (powerCount > 0) {
		PowerLimitExt burst{};
		const ze_result_t res = getReportedLimit(ZES_POWER_LEVEL_BURST, burst);
		if (res == ZE_RESULT_SUCCESS) {
			if (burst.ignored) {
				// The hardware does not enforce it, so power above it is no reason to warn.
				DBG("Card burst limit (PL2) of {} mW is disabled, falling back to the TDP\n", burst.limitMw);
			} else if (isPlausibleBurstLimitMw(burst.limitMw)) {
				const uint64_t thresholdMw = burstLimitThresholdMw(burst.limitMw);
				DBG("Power threshold from the card burst limit (PL2): PL2 {} mW + {}% guard band = {} mW\n",
					burst.limitMw, BURST_LIMIT_GUARD_BAND_PERCENT, thresholdMw);
				setSource(ThrottlePowerSource::BurstLimit);
				if (burstLimitMw) {
					*burstLimitMw = burst.limitMw;
				}
				return thresholdMw;
			} else {
				// A threshold this high would keep power health OK whatever the card draws.
				ERR("Card burst limit (PL2) of {} mW is above {} mW and is not used as the power threshold, "
					"falling back to the TDP\n",
					burst.limitMw, MAX_PLAUSIBLE_BURST_LIMIT_MW);
			}
		} else {
			DBG("Card burst limit (PL2) not available: 0x{:X} ({}), falling back to the TDP\n",
				static_cast<uint32_t>(res), l0_error_to_string(res));
		}
	}

	const uint64_t amcWatts =
		thresholds->amcThrottlePower([this](uint64_t &watts) { return readAmcThrottlePower(watts); });
	if (amcWatts > 0) {
		setSource(ThrottlePowerSource::AmcTdp);
		return amcWatts * 1000;
	}
	thresholds->loadConfigOnce([this]() { loadConfigThresholds(); });
	setSource(ThrottlePowerSource::Config);
	return thresholds->getThrottlePower(pciDeviceId, defaultThrottlePower) * 1000;
}

/**
 * @brief PowerThresholds preload starter
 */
bool PowerThresholds::startPreload(const std::function<void()> &task)
{
	if (preload.valid() && preload.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
		return true;
	}
	try {
		preload = std::async(std::launch::async, task);
	} catch (const std::system_error &e) {
		DBG("Could not start power threshold preload: {}\n", e.what());
		return false;
	}
	return true;
}

/**
 * @brief Starts reading the AMC TDP on a worker thread
 *
 * The first read from an AMC sets up the card over I2C, which is slow. Each card has its own lock,
 * so a command that will ask several devices for their threshold can call this on each of them
 * first: the cards are then set up in parallel, and the setup overlaps whatever the command does
 * before it calls getThrottlePowerMw(), which waits for a read that is still running. Devices that
 * have no AMC to read are skipped. The thread first reads the card burst limit (PL2), which
 * getThrottlePowerMw() prefers, and leaves the AMC alone when there is one: the destructor waits for
 * the thread, so an AMC read nobody needs would only delay the command. Not being able to start
 * the thread is not an error, as getThrottlePowerMw() reads the AMC itself.
 */
void power::preloadThrottlePower()
{
	if (!deviceHandle || deviceHandle->isIGPU() || !deviceHandle->hasAmc()) {
		return;
	}
	std::ignore = thresholds->startPreload([this]() {
		PowerLimitExt burst{};
		if (powerCount > 0 && getReportedLimit(ZES_POWER_LEVEL_BURST, burst) == ZE_RESULT_SUCCESS && !burst.ignored &&
			isPlausibleBurstLimitMw(burst.limitMw)) {
			return;
		}
		ensureThrottlePowerLoaded();
	});
}

/**
 * @brief Reads the AMC TDP if no earlier read has settled it
 *
 * Once a read gives a final answer, later calls return without asking the AMC again; until
 * then each call tries again. A call made while a read is running waits for it to finish.
 * getThrottlePowerMw() does the same read, so callers that only need the value never call this
 * directly. A caller may run it on a worker thread ahead of getThrottlePowerMw() so that the AMC
 * read overlaps other work.
 */
void power::ensureThrottlePowerLoaded()
{
	thresholds->amcThrottlePower([this](uint64_t &watts) { return readAmcThrottlePower(watts); });
}

/**
 * @brief Enumerates available power domains for a device
 *
 * This function discovers and catalogs all power domains available on the
 * specified device. Power domains represent different power management
 * zones that can be monitored and controlled independently.
 *
 * @param device Handle to the Level Zero Sysman device
 * @return ze_result_t ZE_RESULT_SUCCESS on successful enumeration, error code otherwise
 */
ze_result_t power::enumPowerDomains(zes_device_handle_t device)
{
	ze_result_t result = zesDeviceEnumPowerDomains(device, &powerCount, nullptr);
	if (result != ZE_RESULT_SUCCESS || powerCount == 0) {
		ERR("Failed to enumerate power domains. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	powerHandles = new zes_pwr_handle_t[powerCount];
	result = zesDeviceEnumPowerDomains(device, &powerCount, powerHandles);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get power domains. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	// A fresh enumeration can expose a different set of domains, so the one-time
	// missing-domain notices are re-armed for it.
	energyDomainMissingLogged = {false, false};
	perTileEnergyDomainMissingLogged = false;

	DBG("Found {} power domains.\n", powerCount);
	return result;
}

/**
 * @brief Gets properties for a specific power domain
 *
 * This function retrieves detailed properties and capabilities for a
 * specific power domain, including supported power limits and thresholds.
 *
 * @param powerHandle Handle to the specific power domain
 * @param properties Pointer to structure to store power domain properties
 * @param extProps Pointer to structure to store extended power domain properties
 * @return ze_result_t ZE_RESULT_SUCCESS on successful property retrieval, error code otherwise
 */
ze_result_t power::getProperties(zes_pwr_handle_t powerHandle, zes_power_properties_t *properties,
								 zes_power_ext_properties_t *extProps)
{
	memset(properties, 0, sizeof(zes_power_properties_t));
	memset(extProps, 0, sizeof(zes_power_ext_properties_t));
	properties->pNext = extProps;
	properties->stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
	extProps->stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;

	ze_result_t result = zesPowerGetProperties(powerHandle, properties);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get properties for power domain 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Power Properties:\n");
	DBG("  Default Limit: {} W\n", properties->defaultLimit);
	DBG("  Max Limit: {} W\n", properties->maxLimit);
	DBG("  Min Limit: {} W\n", properties->minLimit);
	DBG("  Is Energy threshold supported: {}\n", properties->isEnergyThresholdSupported);
	DBG("  Can control: {}\n", properties->canControl);
	DBG("  onSubdevice: {}\n", properties->onSubdevice);
	DBG("  subdeviceId: {}\n", properties->subdeviceId);
	DBG("  extProperties:\n");
	DBG("    Domain: {}\n", extProps->domain);
	DBG("    Domain Type: {}\n", power::domainName(extProps->domain));

	return result;
}

namespace {

/**
 * @brief Calls zesPowerGetLimitsExt2 for the power limit of @p handle.
 *
 * zesPowerGetLimitsExt2 is a recent Level Zero entry point, so it is looked up at run time: a binary
 * built against new headers still starts with an older loader, where the call is unsupported.
 *
 * @param[in]  handle  Power domain handle.
 * @param[out] limitMw Receives the limit in milliwatts.
 *
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The loader has no zesPowerGetLimitsExt2.
 * @retval Other                               The result of zesPowerGetLimitsExt2.
 */
ze_result_t powerGetLimitsExt2(zes_pwr_handle_t handle, uint32_t *limitMw)
{
	using Pfn = ze_result_t (*)(zes_pwr_handle_t, uint32_t *);
	static_assert(sizeof(void *) == sizeof(Pfn), "function-pointer size must match data-pointer size");
	static const Pfn fn = []() noexcept -> Pfn {
		void *raw = resolveL0Sym("zesPowerGetLimitsExt2");
		return raw != nullptr ? std::bit_cast<Pfn>(raw) : nullptr;
	}();
	if (fn == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	return fn(handle, limitMw);
}

} // namespace

/**
 * @brief Reads the power limit of one power domain with zesPowerGetLimitsExt2(), again while it
 * returns ZE_RESULT_NOT_READY (see sysman_retry::callUntilReady()).
 *
 * The entry point is looked up at run time; a loader without it reports
 * ZE_RESULT_ERROR_UNSUPPORTED_FEATURE.
 *
 * @param[in]  powerHandle The power domain.
 * @param[out] limitMw     The limit in milliwatts. Unchanged on failure.
 * @return The result of zesPowerGetLimitsExt2(), or ZE_RESULT_ERROR_UNSUPPORTED_FEATURE when the
 *         loader does not export it.
 */
ze_result_t power::getLimitExt2(zes_pwr_handle_t powerHandle, uint32_t &limitMw)
{
	uint32_t limit = 0;
	const ze_result_t result = sysman_retry::callUntilReady([&] { return powerGetLimitsExt2(powerHandle, &limit); });
	if (result != ZE_RESULT_SUCCESS) {
		DBG("zesPowerGetLimitsExt2 failed. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	DBG("zesPowerGetLimitsExt2: {} mW\n", limit);
	limitMw = limit;
	return result;
}

/**
 * @brief Gets the energy threshold for a power domain
 *
 * This function retrieves the energy threshold settings for the specified
 * power domain, which determines when energy-related events are triggered.
 *
 * @param powerHandle Handle to the specific power domain
 * @return ze_result_t ZE_RESULT_SUCCESS on successful threshold retrieval, error code otherwise
 */
ze_result_t power::getEnergyThreshold(zes_pwr_handle_t powerHandle)
{
	zes_energy_threshold_t energyThreshold;
	ze_result_t result = zesPowerGetEnergyThreshold(powerHandle, &energyThreshold);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get energy threshold. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Energy Threshold:\n");
	DBG("  Enabled: {}\n", energyThreshold.enable);
	DBG("  Threshold: {:f} J\n", energyThreshold.threshold);
	DBG("  Process ID: {}\n", energyThreshold.processId);

	return result;
}

/**
 * @brief Gets the current energy counter for a power domain
 *
 * This function retrieves the current energy consumption counter value
 * for the specified power domain, providing accumulated energy usage data.
 *
 * @param powerHandle Handle to the specific power domain
 * @param energyCounter Pointer to structure to store energy counter data
 * @return ze_result_t ZE_RESULT_SUCCESS on successful counter retrieval, error code otherwise
 */
ze_result_t power::getEnergyCounter(zes_pwr_handle_t powerHandle, zes_power_energy_counter_t *energyCounter)
{
	memset(energyCounter, 0, sizeof(zes_power_energy_counter_t));
	ze_result_t result = zesPowerGetEnergyCounter(powerHandle, energyCounter);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get energy counter. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}

	DBG("Energy Counter:\n");
	DBG("  Energy: {} J\n", energyCounter->energy);
	DBG("  Timestamp: {} us\n", energyCounter->timestamp);

	return result;
}

/**
 * @brief Reads the extended power limits of one power domain.
 *
 * Takes the count and then the limits, and makes both calls again while either returns
 * ZE_RESULT_NOT_READY (see sysman_retry::callUntilReady()), so that a count and limits from
 * different attempts are never combined.
 *
 * @param[in]  handle The power domain.
 * @param[out] descs  The limits, in the order the driver reports them; empty on failure.
 * @return The result of the last call made.
 */
ze_result_t power::readLimitsExt(zes_pwr_handle_t handle, std::vector<zes_power_limit_ext_desc_t> &descs)
{
	const ze_result_t result = sysman_retry::callUntilReady([&] {
		uint32_t count = 0;
		ze_result_t res = zesPowerGetLimitsExt(handle, &count, nullptr);
		if (res != ZE_RESULT_SUCCESS) {
			return res;
		}
		zes_power_limit_ext_desc_t blank = {};
		blank.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		descs.assign(count, blank);
		res = zesPowerGetLimitsExt(handle, &count, descs.data());
		descs.resize(count, blank);
		return res;
	});
	if (result != ZE_RESULT_SUCCESS) {
		descs.clear();
	}
	return result;
}

/**
 * @brief Gets the current power limits for a power domain
 *
 * This function retrieves the current power limit configuration for the
 * specified power domain, including both sustained and burst power limits.
 *
 * @param powerHandle Handle to the specific power domain
 * @return ze_result_t ZE_RESULT_SUCCESS on successful limit retrieval, error code otherwise
 */
ze_result_t power::getPowerLimits(zes_pwr_handle_t powerHandle)
{
	std::vector<zes_power_limit_ext_desc_t> powerLimits;
	ze_result_t result = readLimitsExt(powerHandle, powerLimits);
	if (result != ZE_RESULT_SUCCESS) {
		DBG("Failed to get extended power limits. 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	const auto powerLimitsCount = static_cast<uint32_t>(powerLimits.size());

	DBG("Power Limits Count: {}\n", powerLimitsCount);
	DBG("Power Limits:\n");
	for (uint32_t i = 0; i < powerLimitsCount; ++i) {
		DBG("  Limit {}:\n", i);
		DBG("    Source: {}\n", powerLimits[i].source);
		DBG("    Limit: {} mW\n", powerLimits[i].limit);
		DBG("    Interval: {} ms\n", powerLimits[i].interval);
	}

	return result;
}

/**
 * @brief Sets the power limit for the device
 *
 * This function applies a new power limit setting to the device's primary
 * power domain, controlling the maximum sustained power consumption.
 *
 * @param powerLimit The new power limit value in watts
 * @return ze_result_t ZE_RESULT_SUCCESS if power limit set successfully, error code otherwise
 */
ze_result_t power::setPowerLimit(double powerLimit)
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	uint32_t powerLimitsCount;

	for (uint32_t i = 0; i < powerCount; ++i) {
		result = zesPowerGetLimitsExt(powerHandles[i], &powerLimitsCount, NULL);
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to get extended power limits. 0x{:X} ({})\n", result, l0_error_to_string(result));
			return result;
		}

		std::vector<zes_power_limit_ext_desc_t> powerLimits(powerLimitsCount);
		result = zesPowerGetLimitsExt(powerHandles[i], &powerLimitsCount, powerLimits.data());
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to get power limits. 0x{:X} ({})\n", result, l0_error_to_string(result));
			return result;
		}

		for (uint32_t j = 0; j < powerLimitsCount; ++j) {
			powerLimits[j].limit = static_cast<uint32_t>(powerLimit * 1000); // Convert to mW
		}

		result = zesPowerSetLimitsExt(powerHandles[i], &powerLimitsCount, powerLimits.data());
		if (result != ZE_RESULT_SUCCESS) {
			ERR("Failed to set power limits. 0x{:X} ({})\n", result, l0_error_to_string(result));
			return result;
		}
		DBG("Successfully set power limits:\n");
	}
	return result;
}

bool power::energyDomainMatches(zes_power_domain_t handleDomain, bool forPackage, uint32_t powerCount) noexcept
{
	if (forPackage) {
		return handleDomain == ZES_POWER_DOMAIN_PACKAGE;
	}
	return handleDomain == ZES_POWER_DOMAIN_CARD || (powerCount == 1 && handleDomain == ZES_POWER_DOMAIN_PACKAGE);
}

/**
 * @brief Gets energy consumption data for specific power domains
 *
 * This function retrieves energy consumption information from either the package or the
 * card-level power domain, providing accumulated energy usage and timestamp data for power
 * analysis and monitoring purposes.
 *
 * A device need not expose every domain. A device that enumerates no handle for the requested
 * domain returns ZE_RESULT_ERROR_UNSUPPORTED_FEATURE (leaving @p pwr and @p timeStamp untouched)
 * and logs the domains it did enumerate, once per domain per object, so the resulting N/A in the
 * CLI can be traced to the missing channel rather than to a failed read. In particular a package
 * request never falls back to the GPU domain.
 *
 * The exception is a card request on a device that enumerates exactly one power handle: if that
 * handle is ZES_POWER_DOMAIN_PACKAGE it satisfies the card request too, because package energy is
 * the only thing the device reports. This long-standing fallback keeps such cards reporting power
 * instead of N/A, and being restricted to powerCount == 1 it cannot mask a genuinely absent card
 * domain on a device that enumerates several handles.
 *
 * @param pwr Pointer to store the energy consumption value (in microjoules)
 * @param timeStamp Pointer to store the timestamp of the energy reading (in microseconds)
 * @param forPackage Flag indicating whether to get package domain (true) or card domain (false) energy
 * @retval ZE_RESULT_SUCCESS                    Energy was read for the requested domain.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  The device enumerates no matching power domain and
 *                                              the single-handle package fallback does not apply.
 * @retval other                                Propagated from zesPowerGetProperties /
 *                                              zesPowerGetEnergyCounter.
 */
ze_result_t power::getEnergy(uint64_t *pwr, uint64_t *timeStamp, bool forPackage)
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	zes_power_energy_counter_t energyCounter = {};
	zes_power_properties_t properties;
	zes_power_ext_properties_t extProps;
	zes_power_domain_t domain = forPackage ? ZES_POWER_DOMAIN_PACKAGE : ZES_POWER_DOMAIN_CARD;

	if (pwr == nullptr || timeStamp == nullptr) {
		ERR("Power or timestamp pointer is null.\n");
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}

	bool found = false;
	std::string enumeratedDomains; // Only used by the not-found notice below.
	for (uint32_t i = 0; i < powerCount; ++i) {
		// First we are supposed to get the properties of the power domain. This is so that we can check if the domain
		// matches the one we are looking for (PACKAGE or CARD).
		result = getProperties(powerHandles[i], &properties, &extProps);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}

		if (!enumeratedDomains.empty()) {
			enumeratedDomains += ", ";
		}
		enumeratedDomains += power::domainName(extProps.domain);

		// Skip anything but the requested domain, except that a lone package handle (as is the case in some GPUs)
		// answers the card request too: it is the only energy the device reports.
		if (!energyDomainMatches(extProps.domain, forPackage, powerCount)) {
			continue;
		}

		// Once we found the right domain, we can get the energy counter
		result = getEnergyCounter(powerHandles[i], &energyCounter);
		if (result != ZE_RESULT_SUCCESS) {
			DBG("Failed to get energy counter for power domain {}. 0x{:X} ({})\n", i, result,
				l0_error_to_string(result));
			return result;
		}

		// Some platforms answer the counter read with success and an all-zero struct even though the
		// driver's own hwmon energy channel is accumulating. Nothing here can recover the value, but
		// say so, so the resulting N/A is traceable to the counter rather than to a failed read.
		if (energyCounter.energy == 0 && energyCounter.timestamp == 0) {
			DBG("{} power domain {} read succeeded but reports 0 µJ at timestamp 0\n",
				power::domainName(extProps.domain), i);
		}

		*pwr = energyCounter.energy;
		*timeStamp = energyCounter.timestamp;
		found = true;
		break;
	}

	if (!found) {
		// Emitted once per domain per object: a dump loop calls this twice per tick, and the
		// answer cannot change for the lifetime of the enumeration.
		bool &logged = energyDomainMissingLogged.at(forPackage ? 1 : 0);
		if (!logged) {
			logged = true;
			INFO("Device exposes no {} power domain (enumerated: {}); {}-domain power and energy report N/A.\n",
				 power::domainName(domain), enumeratedDomains.empty() ? "none" : enumeratedDomains,
				 power::domainName(domain));
		}
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	return result;
}

namespace {

/**
 * @brief Calls zesPowerGetUsage for the instantaneous power of @p handle.
 *
 * zesPowerGetUsage is a recent Level Zero entry point, so it is looked up at run time: a binary
 * built against new headers still starts with an older loader, where the call is unsupported.
 *
 * @param[in]  handle     Power domain handle.
 * @param[out] milliwatts Receives the instantaneous power.
 *
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The loader has no zesPowerGetUsage.
 * @retval Other                               The result of zesPowerGetUsage.
 */
ze_result_t powerGetInstantUsage(zes_pwr_handle_t handle, uint32_t *milliwatts)
{
	using Pfn = ze_result_t (*)(zes_pwr_handle_t, uint32_t *, uint32_t *);
	static_assert(sizeof(void *) == sizeof(Pfn), "function-pointer size must match data-pointer size");
	static const Pfn fn = []() noexcept -> Pfn {
		void *raw = resolveL0Sym("zesPowerGetUsage");
		return raw != nullptr ? std::bit_cast<Pfn>(raw) : nullptr;
	}();
	if (fn == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	uint32_t averageMilliwatts = 0;
	return fn(handle, milliwatts, &averageMilliwatts);
}

} // namespace

/**
 * @brief Reads the instantaneous power of the card or the GPU domain.
 *
 * Picks the requested domain, or a lone package handle for either. Unlike getEnergy(), a GPU request
 * reads the GPU domain, not the package domain.
 *
 * @param[out] milliwatts Receives the instantaneous power in milliwatts.
 * @param[in]  forGPU     The GPU domain when true, the card domain when false.
 *
 * @retval ZE_RESULT_SUCCESS                    @p milliwatts was written.
 * @retval ZE_RESULT_ERROR_INVALID_NULL_POINTER @p milliwatts is null.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  No matching domain, or the runtime or loader cannot
 *                                              report instantaneous power.
 * @retval Other                                The error from reading the domain.
 */
ze_result_t power::getInstantPower(uint32_t *milliwatts, bool forGPU)
{
	if (milliwatts == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	const zes_power_domain_t domain = forGPU ? ZES_POWER_DOMAIN_GPU : ZES_POWER_DOMAIN_CARD;
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t properties{};
		zes_power_ext_properties_t extProps{};
		if (const auto result = getProperties(powerHandles[i], &properties, &extProps); result != ZE_RESULT_SUCCESS) {
			return result;
		}
		if (extProps.domain != domain && (powerCount != 1 || extProps.domain != ZES_POWER_DOMAIN_PACKAGE)) {
			continue;
		}
		const auto result = powerGetInstantUsage(powerHandles[i], milliwatts);
		if (result != ZE_RESULT_SUCCESS) {
			DBG("No instantaneous power for the {} power domain. 0x{:X} ({})\n", power::domainName(extProps.domain),
				static_cast<uint32_t>(result), l0_error_to_string(result));
		}
		return result;
	}
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/**
 * @brief Reads the instantaneous power of the memory power domain.
 *
 * @param[out] milliwatts Receives the instantaneous power in milliwatts.
 *
 * @retval ZE_RESULT_SUCCESS                    @p milliwatts was written.
 * @retval ZE_RESULT_ERROR_INVALID_NULL_POINTER @p milliwatts is null.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  The device has no memory power domain, or the
 *                                              runtime or loader cannot report instantaneous power.
 * @retval Other                                The error from reading the domain.
 */
ze_result_t power::getMemoryInstantPower(uint32_t *milliwatts)
{
	if (milliwatts == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t properties{};
		zes_power_ext_properties_t extProps{};
		if (const auto result = getProperties(powerHandles[i], &properties, &extProps); result != ZE_RESULT_SUCCESS) {
			return result;
		}
		if (extProps.domain == ZES_POWER_DOMAIN_MEMORY && !properties.onSubdevice) {
			return powerGetInstantUsage(powerHandles[i], milliwatts);
		}
	}
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/**
 * @brief Gets energy counters for each tile/subdevice
 *
 * This function enumerates all power domains and returns energy counter data
 * for each subdevice/tile. It maps subdevice IDs to their corresponding
 * energy and timestamp values. Used for per-tile power monitoring.
 *
 * For multi-tile GPUs with subdevice power domains, returns per-tile data.
 * For single-tile GPUs or GPUs that only expose CARD-level power, returns
 * the card-level data as tile 0.
 *
 * Which domain the readings came from therefore depends on what the device enumerates, so it is
 * reported back through @c domainUsed for callers that label the figure.
 *
 * @param [out] tileEnergy Map of tile_id -> (energy_microjoules, timestamp_microseconds)
 * @param [out] domainUsed Optional. The domain every returned reading came from, or
 *                         ZES_POWER_DOMAIN_UNKNOWN if nothing was read or the tiles disagree.
 * @return ze_result_t ZE_RESULT_SUCCESS on successful energy retrieval, error code otherwise
 */
ze_result_t power::getEnergyPerTile(std::map<uint32_t, std::pair<uint64_t, uint64_t>> &tileEnergy,
									zes_power_domain_t *domainUsed)
{
	TRACING();
	ze_result_t result = ZE_RESULT_SUCCESS;
	tileEnergy.clear();
	if (domainUsed != nullptr) {
		*domainUsed = ZES_POWER_DOMAIN_UNKNOWN;
	}

	// First pass: look for subdevice-level power domains (multi-tile GPUs)
	bool foundSubdevicePower = false;
	// Set when a domain could not be queried, so an empty result is not reported as an absent domain.
	bool readFailed = false;
	zes_power_domain_t sharedDomain = ZES_POWER_DOMAIN_UNKNOWN;
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t properties = {};
		zes_power_ext_properties_t extProps = {};
		result = getProperties(powerHandles[i], &properties, &extProps);
		if (result != ZE_RESULT_SUCCESS) {
			DBG("Failed to get properties for power domain {}\n", i);
			readFailed = true;
			continue;
		}

		if (properties.onSubdevice) {
			zes_power_energy_counter_t energyCounter = {};
			result = getEnergyCounter(powerHandles[i], &energyCounter);
			if (result != ZE_RESULT_SUCCESS) {
				DBG("Failed to get energy counter for subdevice power domain {}: 0x{:X} ({})\n", i, result,
					l0_error_to_string(result));
				readFailed = true;
				continue;
			}

			uint32_t tileId = properties.subdeviceId;
			tileEnergy[tileId] = std::make_pair(energyCounter.energy, energyCounter.timestamp);
			DBG("Tile {} (subdevice, domain={}) energy: {} µJ, timestamp: {} µs\n", tileId, domainName(extProps.domain),
				energyCounter.energy, energyCounter.timestamp);
			// A sum across tiles only belongs to one domain if every tile reported the same one.
			if (!foundSubdevicePower) {
				sharedDomain = extProps.domain;
			} else if (sharedDomain != extProps.domain) {
				sharedDomain = ZES_POWER_DOMAIN_UNKNOWN;
			}
			foundSubdevicePower = true;
		}
	}

	if (foundSubdevicePower) {
		if (domainUsed != nullptr) {
			*domainUsed = sharedDomain;
		}
		return ZE_RESULT_SUCCESS;
	}

	// Second pass: look for CARD or PACKAGE level power
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t properties = {};
		zes_power_ext_properties_t extProps = {};
		result = getProperties(powerHandles[i], &properties, &extProps);
		if (result != ZE_RESULT_SUCCESS) {
			continue;
		}

		if (extProps.domain == ZES_POWER_DOMAIN_CARD || extProps.domain == ZES_POWER_DOMAIN_PACKAGE ||
			extProps.domain == ZES_POWER_DOMAIN_GPU) {
			zes_power_energy_counter_t energyCounter = {};
			result = getEnergyCounter(powerHandles[i], &energyCounter);
			if (result != ZE_RESULT_SUCCESS) {
				DBG("Failed to get energy counter for power domain {}: 0x{:X} ({})\n", i, result,
					l0_error_to_string(result));
				readFailed = true;
				continue;
			}

			tileEnergy[0] = std::make_pair(energyCounter.energy, energyCounter.timestamp);
			if (domainUsed != nullptr) {
				*domainUsed = extProps.domain;
			}
			DBG("Tile 0 (device-level, domain={}) energy: {} µJ, timestamp: {} µs\n", domainName(extProps.domain),
				energyCounter.energy, energyCounter.timestamp);
			// See getEnergy(): a successful read of an all-zero counter is a platform quirk, not an
			// error, and it surfaces as N/A. Log it so the N/A points at the counter.
			if (energyCounter.energy == 0 && energyCounter.timestamp == 0) {
				DBG("{} power domain {} read succeeded but reports 0 µJ at timestamp 0\n", domainName(extProps.domain),
					i);
			}
			break; // Only need one device-level reading
		}
	}

	// An empty map is reported to callers as success with no data, which surfaces as N/A rather
	// than as an error. Say so once, so that N/A is traceable to the absent domain. A domain that
	// is present but refused the read (typically: the counter is root-only and xpu-smi runs as an
	// ordinary user) is not a platform fact; the failed reads are already logged above at DBG,
	// and the caller decides how to tell the user, once, rather than once per device.
	if (tileEnergy.empty() && !readFailed && !perTileEnergyDomainMissingLogged) {
		perTileEnergyDomainMissingLogged = true;
		INFO("Device exposes no subdevice, card, package or GPU power domain out of {} enumerated; "
			 "energy consumed reports N/A.\n",
			 powerCount);
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Sets the sustained power limit for a device or specific tile
 *
 * This function configures the sustained power limit, which controls the
 * long-term average power consumption. The limit can be applied to either
 * the entire device or a specific tile/subdevice.
 *
 * @param limitMw The sustained power limit in milliwatts
 * @param tileId Tile identifier (-1 for device level, >= 0 for specific tile)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful limit configuration, error code otherwise
 */
ze_result_t power::setSustainedLimit(uint32_t limitMw, int32_t tileId)
{
	// Get subdevice mapping if tileId is specified
	uint32_t targetSubdeviceId = 0;
	bool isSubdeviceTarget = false;

	if (tileId != -1) {
		if (deviceHandle == nullptr) {
			ERR("Parent device not set. Cannot map tile to subdevice.\n");
			return ZE_RESULT_ERROR_UNINITIALIZED;
		}

		zes_subdevice_exp_properties_t subdeviceProps = {};
		ze_result_t res = deviceHandle->getSubdeviceProperties(static_cast<uint32_t>(tileId), subdeviceProps);
		if (res != ZE_RESULT_SUCCESS) {
			return res;
		}
		targetSubdeviceId = subdeviceProps.subdeviceId;
		isSubdeviceTarget = true;
	}

	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		props.pNext = nullptr;
		ze_result_t res = zesPowerGetProperties(powerHandles[i], &props);
		if (res != ZE_RESULT_SUCCESS) {
			ERR("Failed to get power properties. 0x{:X} ({})\n", res, l0_error_to_string(res));
			continue;
		}

		// Match based on tileId mapping or device level
		bool isMatch = false;
		if (isSubdeviceTarget) {
			// Match specific subdevice
			isMatch = (props.onSubdevice && props.subdeviceId == targetSubdeviceId);
		} else {
			// Match device-level (root device)
			isMatch = !props.onSubdevice;
		}

		if (isMatch) {
			zes_power_sustained_limit_t sustained = {};
			sustained.enabled = true;
			sustained.power = limitMw;
			sustained.interval = 0; // Use default

			res = zesPowerSetLimits(powerHandles[i], &sustained, nullptr, nullptr);
			if (res == ZE_RESULT_SUCCESS) {
				return res;
			}
			ERR("Failed to set sustained limit. 0x{:X} ({})\n", res, l0_error_to_string(res));
		}
	}

	ERR("No matching power domain found for tileId {}.\n", tileId);
	return ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Sets the burst power limit for a device
 *
 * This function configures the burst power limit, which controls the
 * short-term peak power consumption that can be sustained during
 * brief periods of high activity.
 *
 * @param limitMw The burst power limit in milliwatts
 * @return ze_result_t ZE_RESULT_SUCCESS on successful limit configuration, error code otherwise
 */
ze_result_t power::setBurstLimit(uint32_t limitMw)
{
	ze_result_t firstError = ZE_RESULT_ERROR_UNKNOWN;
	bool foundRootDomain = false;

	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		props.pNext = nullptr;
		ze_result_t res = zesPowerGetProperties(powerHandles[i], &props);
		if (res != ZE_RESULT_SUCCESS) {
			if (firstError == ZE_RESULT_ERROR_UNKNOWN) {
				firstError = res;
			}
			continue;
		}

		// Only apply to device-level power domains
		if (!props.onSubdevice) {
			foundRootDomain = true;
			zes_power_burst_limit_t burst = {};
			burst.enabled = true;
			burst.power = limitMw;

			res = zesPowerSetLimits(powerHandles[i], nullptr, &burst, nullptr);
			if (res == ZE_RESULT_SUCCESS) {
				return res;
			}
			if (firstError == ZE_RESULT_ERROR_UNKNOWN) {
				firstError = res;
			}
		}
	}

	if (!foundRootDomain) {
		ERR("No matching device-level power domain found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	if (firstError != ZE_RESULT_ERROR_UNKNOWN) {
		ERR("Failed to set burst limit. 0x{:X} ({})\n", firstError, l0_error_to_string(firstError));
		return firstError;
	}

	return ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Sets the peak power limits for AC and DC power sources
 *
 * This function configures the peak power limits for both AC and DC
 * power sources, controlling the absolute maximum power consumption
 * from each power source type.
 *
 * @param limitAcMw The AC peak power limit in milliwatts
 * @param limitDcMw The DC peak power limit in milliwatts
 * @return ze_result_t ZE_RESULT_SUCCESS on successful limit configuration, error code otherwise
 */
ze_result_t power::setPeakLimit(uint32_t limitAcMw, uint32_t limitDcMw)
{
	ze_result_t firstError = ZE_RESULT_ERROR_UNKNOWN;
	bool foundRootDomain = false;

	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		props.pNext = nullptr;
		ze_result_t res = zesPowerGetProperties(powerHandles[i], &props);
		if (res != ZE_RESULT_SUCCESS) {
			if (firstError == ZE_RESULT_ERROR_UNKNOWN) {
				firstError = res;
			}
			continue;
		}

		// Only apply to device-level power domains
		if (!props.onSubdevice) {
			foundRootDomain = true;
			zes_power_peak_limit_t peak = {};
			peak.powerAC = limitAcMw;
			peak.powerDC = limitDcMw;

			res = zesPowerSetLimits(powerHandles[i], nullptr, nullptr, &peak);
			if (res == ZE_RESULT_SUCCESS) {
				return res;
			}
			if (firstError == ZE_RESULT_ERROR_UNKNOWN) {
				firstError = res;
			}
		}
	}

	if (!foundRootDomain) {
		ERR("No matching device-level power domain found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	if (firstError != ZE_RESULT_ERROR_UNKNOWN) {
		ERR("Failed to set peak limit. 0x{:X} ({})\n", firstError, l0_error_to_string(firstError));
		return firstError;
	}

	return ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Gets extended power limit information for all power domains
 *
 * This function retrieves detailed power limit information using the
 * extended power management interface, including power levels, current
 * limits, and lock status for device-level power domains.
 *
 * Each Sysman call is made again while it returns ZE_RESULT_NOT_READY (see
 * sysman_retry::callUntilReady()).
 *
 * @param limits Vector to populate with extended power limit information, each with its domain
 * @return ze_result_t ZE_RESULT_SUCCESS when every device-level domain was read; otherwise the
 *         first error, as the limits of a domain are then missing. A domain without extended
 *         limits (ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) is not an error. @p limits still holds
 *         the limits that were read.
 */
ze_result_t power::getLimitsExt(std::vector<PowerLimitExt> &limits)
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		zes_power_ext_properties_t extProps = {};
		zes_power_limit_ext_desc_t defaultLimit = {};

		extProps.defaultLimit = &defaultLimit;
		extProps.stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;
		props.pNext = &extProps;
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;

		ze_result_t res = sysman_retry::callUntilReady([&] { return zesPowerGetProperties(powerHandles[i], &props); });
		if (res != ZE_RESULT_SUCCESS) {
			ERR("Failed to get power properties. 0x{:X} ({})\n", res, l0_error_to_string(res));
			// The domain of the handle is unknown, so the limits may be incomplete.
			if (result == ZE_RESULT_SUCCESS) {
				result = res;
			}
			continue;
		}

		if (props.onSubdevice == false) {
			std::vector<zes_power_limit_ext_desc_t> powerExtDescs;
			res = readLimitsExt(powerHandles[i], powerExtDescs);
			if (res != ZE_RESULT_SUCCESS) {
				if (res != ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
					ERR("Failed to get extended power limits. 0x{:X} ({})\n", res, l0_error_to_string(res));
					// The limits of this domain are missing, not absent: report the read as failed.
					if (result == ZE_RESULT_SUCCESS) {
						result = res;
					}
				}
				continue;
			}

			for (const auto &desc : powerExtDescs) {
				PowerLimitExt limit;
				limit.level = static_cast<zes_power_level_t>(desc.level);
				limit.limitMw = desc.limit;
				limit.locked = desc.limitValueLocked;
				limit.ignored = isLimitIgnored(desc);
				limit.domain = extProps.domain;
				limits.push_back(limit);
			}
		}
	}

	return result;
}

/**
 * @brief Reads the limit xpu-smi reports for the device, as power::findReportedLimit() finds it.
 *
 * A limit that reads 0 is read again, up to sysman_retry::NOT_READY_ATTEMPTS reads in all,
 * sysman_retry::NOT_READY_PAUSE apart: xe reports a limit whose pcode mailbox read failed as 0
 * with success.
 *
 * @param[in]  level The level; std::nullopt for the enforced limit.
 * @param[out] limit The limit. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   @p limit was written.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The device reports no such limit.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE       The limit read as 0 on every read.
 * @retval ZE_RESULT_NOT_READY                 The driver declined the read on every attempt.
 * @retval other                               No card limit was read because a power domain
 *                                             could not be read; see power::getLimitsExt(). A
 *                                             failure in another domain does not hide a card
 *                                             limit that was read.
 */
ze_result_t power::getReportedLimit(std::optional<zes_power_level_t> level, PowerLimitExt &limit)
{
	std::vector<PowerLimitExt> limits;
	for (unsigned attempt = 0; attempt < sysman_retry::NOT_READY_ATTEMPTS; ++attempt) {
		if (attempt > 0) {
			std::this_thread::sleep_for(sysman_retry::NOT_READY_PAUSE);
		}
		limits.clear();
		// getLimitsExt() adds all limits of a domain or none, so a card limit found here means
		// the card domain was read in full; a failure in another domain must not hide it.
		const ze_result_t res = getLimitsExt(limits);
		const auto *found = findReportedLimit(limits, level);
		if (found == nullptr) {
			return res != ZE_RESULT_SUCCESS ? res : ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}
		if (found->limitMw != 0) {
			limit = *found;
			return ZE_RESULT_SUCCESS;
		}
		DBG("Power limit read as 0 (read {} of {})\n", attempt + 1, sysman_retry::NOT_READY_ATTEMPTS);
	}
	return ZE_RESULT_ERROR_NOT_AVAILABLE;
}

/**
 * @brief Gets power domain limits for all power domains
 *
 * This function retrieves power limit values organized by power domain and
 * power level, aggregating extended power limit information across all
 * device-level power handles.
 *
 * @param domainLimits Output map of power domain to power level to limit value in milliwatts
 * @return ze_result_t ZE_RESULT_SUCCESS on successful retrieval, error code otherwise
 */
ze_result_t power::getDomainLimits(std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> &domainLimits)
{
	domainLimits.clear();
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		zes_power_ext_properties_t extProps = {};
		zes_power_limit_ext_desc_t defaultLimit = {};

		extProps.defaultLimit = &defaultLimit;
		extProps.stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;
		props.pNext = &extProps;
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;

		ze_result_t res = zesPowerGetProperties(powerHandles[i], &props);
		if (res != ZE_RESULT_SUCCESS) {
			DBG("Failed to get power properties for handle {}. 0x{:X} ({})\n", i, res, l0_error_to_string(res));
			continue;
		}
		if (props.onSubdevice) {
			continue;
		}

		uint32_t limitCount = 0;
		res = zesPowerGetLimitsExt(powerHandles[i], &limitCount, nullptr);
		if (res != ZE_RESULT_SUCCESS) {
			DBG("Failed to get power limit count for handle {}. 0x{:X} ({})\n", i, res, l0_error_to_string(res));
			continue;
		}

		std::vector<zes_power_limit_ext_desc_t> powerExtDescs(limitCount);
		res = zesPowerGetLimitsExt(powerHandles[i], &limitCount, powerExtDescs.data());
		if (res != ZE_RESULT_SUCCESS) {
			DBG("Failed to get extended power limits for handle {}. 0x{:X} ({})\n", i, res, l0_error_to_string(res));
			continue;
		}

		for (uint32_t j = 0; j < limitCount; j++) {
			zes_power_level_t level = static_cast<zes_power_level_t>(powerExtDescs[j].level);
			domainLimits[extProps.domain][level] = powerExtDescs[j].limit;
		}
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Gets the maximum power limit as a formatted string range
 *
 * This function queries all power handles to find the maximum power limit
 * and returns it as a formatted string range (e.g., "1 to 300"), preferring
 * the package-level domain value. The lower bound is the reported minimum
 * rounded up to a whole watt, or 1 when the domain reports none.
 *
 * @param range Output string containing the formatted power limit range in watts
 * @return ze_result_t ZE_RESULT_SUCCESS on successful retrieval, error code otherwise
 */
ze_result_t power::getMaxPowerLimit(std::string &range)
{
	range.clear();
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		zes_power_ext_properties_t extProps = {};
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		props.pNext = &extProps;
		extProps.stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;
		if (zesPowerGetProperties(powerHandles[i], &props) != ZE_RESULT_SUCCESS) {
			continue;
		}
		if (props.maxLimit > 0) {
			range = limitRangeW(props.minLimit, props.maxLimit);
			if (extProps.domain == ZES_POWER_DOMAIN_PACKAGE) {
				break;
			}
		}
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Sets extended power limits for a specific power level
 *
 * This function configures power limits using the extended power management
 * interface, allowing fine-grained control over specific power levels for
 * either the entire device or individual tiles.
 *
 * @param tileId Tile identifier (-1 for device level, >= 0 for specific tile)
 * @param level The power level to configure (e.g., sustained, burst, peak)
 * @param limitMw The power limit in milliwatts
 * @return ze_result_t ZE_RESULT_SUCCESS on successful limit configuration,
 *         ZE_RESULT_ERROR_NOT_AVAILABLE if limit is locked,
 *         ZE_RESULT_ERROR_INVALID_ARGUMENT if @p limitMw is below the domain's reported minimum,
 *         ZE_RESULT_ERROR_UNSUPPORTED_FEATURE if level not found,
 *         error code otherwise
 */
ze_result_t power::setLimitsExt(int32_t tileId, zes_power_level_t level, uint32_t limitMw)
{
	// Get subdevice mapping if tileId is specified
	uint32_t targetSubdeviceId = 0;
	bool isSubdeviceTarget = false;

	if (tileId != -1) {
		if (deviceHandle == nullptr) {
			ERR("Parent device not set. Cannot map tile to subdevice.\n");
			return ZE_RESULT_ERROR_UNINITIALIZED;
		}

		zes_subdevice_exp_properties_t subdeviceProps = {};
		ze_result_t res = deviceHandle->getSubdeviceProperties(static_cast<uint32_t>(tileId), subdeviceProps);
		if (res != ZE_RESULT_SUCCESS) {
			return res;
		}
		targetSubdeviceId = subdeviceProps.subdeviceId;
		isSubdeviceTarget = true;
	}

	// A device can expose several matching domains (e.g. card and package), each reporting only
	// some levels: on Windows the first root-device domain may report sustained only, while burst
	// and peak are on another one. Use the first matching domain that reports the level.
	bool domainMatched = false;
	bool levelLocked = false;
	// First failure reading a matching domain's limits; reported if no domain could serve the
	// request, so a read error is not misreported as "level not found".
	ze_result_t readFailure = ZE_RESULT_SUCCESS;
	for (uint32_t i = 0; i < powerCount; ++i) {
		zes_power_properties_t props = {};
		zes_power_ext_properties_t extProps = {};
		extProps.stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		props.pNext = &extProps;
		ze_result_t res = zesPowerGetProperties(powerHandles[i], &props);
		if (res != ZE_RESULT_SUCCESS) {
			// Another handle may still serve the request; only the final outcome is an error.
			DBG("Failed to get power properties for handle {}. 0x{:X} ({})\n", i, res, l0_error_to_string(res));
			continue;
		}

		// Match based on tileId mapping or device level
		const bool isMatch =
			isSubdeviceTarget ? (props.onSubdevice && props.subdeviceId == targetSubdeviceId) : !props.onSubdevice;
		if (!isMatch) {
			continue;
		}
		domainMatched = true;

		// A domain without extended limits (e.g. a Windows card domain enumerated before the
		// package domain that holds them) is skipped, not reported as an error.
		uint32_t limitCount = 0;
		res = zesPowerGetLimitsExt(powerHandles[i], &limitCount, nullptr);
		if (res != ZE_RESULT_SUCCESS || limitCount == 0) {
			DBG("{} domain (handle {}) has no extended limits (count {}). 0x{:X} ({})\n", domainName(extProps.domain),
				i, limitCount, res, l0_error_to_string(res));
			if (res != ZE_RESULT_SUCCESS && res != ZE_RESULT_ERROR_UNSUPPORTED_FEATURE &&
				readFailure == ZE_RESULT_SUCCESS) {
				readFailure = res;
			}
			continue;
		}

		std::vector<zes_power_limit_ext_desc_t> powerExtDescs(limitCount);
		res = zesPowerGetLimitsExt(powerHandles[i], &limitCount, powerExtDescs.data());
		if (res != ZE_RESULT_SUCCESS) {
			DBG("Failed to read extended limits for handle {}. 0x{:X} ({})\n", i, res, l0_error_to_string(res));
			if (readFailure == ZE_RESULT_SUCCESS) {
				readFailure = res;
			}
			continue;
		}
		powerExtDescs.resize(limitCount);

		// A level can appear once per source (e.g. peak on AC and on DC); set every one of them.
		bool found = false;
		bool locked = false;
		for (auto &desc : powerExtDescs) {
			DBG("{} domain (handle {}): level {} source {} limit {} mW locked {}\n", domainName(extProps.domain), i,
				desc.level, desc.source, desc.limit, desc.limitValueLocked);
			if (desc.level != level) {
				continue;
			}
			found = true;
			locked = locked || desc.limitValueLocked;
			desc.limit = limitMw;
		}
		if (!found) {
			continue;
		}
		if (locked) {
			DBG("Power limit for level {} is locked in {} domain (handle {}).\n", level, domainName(extProps.domain),
				i);
			levelLocked = true;
			continue;
		}
		// Sysman passes the value to the KMD unchecked and the KMD stores any value below its
		// floor, so the reported minimum is enforced here. A value above the maximum is clamped
		// by the KMD and reported by the caller's read-back.
		if (isBelowMinLimit(limitMw, props.minLimit)) {
			ERR("Requested power limit {} W is below the minimum of {} W for this GPU.\n", formatMwAsWatts(limitMw),
				formatMwAsWatts(static_cast<uint64_t>(props.minLimit)));
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		res = zesPowerSetLimitsExt(powerHandles[i], &limitCount, powerExtDescs.data());
		if (res != ZE_RESULT_SUCCESS) {
			ERR("Failed to set extended power limits. 0x{:X} ({})\n", res, l0_error_to_string(res));
		}
		return res;
	}

	if (!domainMatched) {
		ERR("No matching power domain found for tileId {}.\n", tileId);
		return ZE_RESULT_ERROR_UNKNOWN;
	}
	if (levelLocked) {
		ERR("Power limit for level {} is locked.\n", level);
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	}
	if (readFailure != ZE_RESULT_SUCCESS) {
		ERR("Failed to read extended power limits. 0x{:X} ({})\n", readFailure, l0_error_to_string(readFailure));
		return readFailure;
	}
	ERR("Power level {} not found.\n", level);
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/**
 * @brief Initializes the power management module for a device (legacy version)
 *
 * This function performs initial setup of power monitoring capabilities by
 * enumerating all available power domains and retrieving their power limits.
 * Note: This version does not support tile-specific operations.
 *
 * @param device Handle to the device for power initialization
 * @return ze_result_t ZE_RESULT_SUCCESS on successful initialization, error code otherwise
 */
ze_result_t power::init(zes_device_handle_t zeDevice)
{
	zeDeviceHandle = zeDevice;
	deviceHandle = nullptr;

	ze_result_t result = enumPowerDomains(zeDeviceHandle);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	// The limits are only logged here and are read again whenever they are queried, so a
	// failed read, as when the pcode mailbox is busy, must not disable power for the device.
	for (uint32_t i = 0; i < powerCount; ++i) {
		(void)getPowerLimits(powerHandles[i]);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Initializes the power management module for a device with parent device context
 *
 * This function performs initial setup of power monitoring capabilities by
 * enumerating all available power domains and retrieving their power limits.
 * This version supports tile-specific operations through the parent device pointer.
 *
 * @param device Handle to the device for power initialization
 * @param parent Pointer to parent device object for subdevice mapping support
 * @return ze_result_t ZE_RESULT_SUCCESS on successful initialization, error code otherwise
 */
ze_result_t power::init(zes_device_handle_t zeDevice, class device *device)
{
	zeDeviceHandle = zeDevice;
	deviceHandle = device;

	ze_result_t result = enumPowerDomains(zeDeviceHandle);
	if (result != ZE_RESULT_SUCCESS) {
		return result;
	}

	// The limits are only logged here and are read again whenever they are queried, so a
	// failed read, as when the pcode mailbox is busy, must not disable power for the device.
	for (uint32_t i = 0; i < powerCount; ++i) {
		(void)getPowerLimits(powerHandles[i]);
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Performs comprehensive power monitoring runtime operations
 *
 * This function executes a complete power monitoring cycle for all power domains,
 * including property retrieval, energy counter reading, threshold checking, and
 * power limit analysis for comprehensive power management assessment.
 *
 * @param device Handle to the device (unused in current implementation)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful execution, error code otherwise
 */
ze_result_t power::zesRun(UNUSED zes_device_handle_t device)
{
	ze_result_t result = ZE_RESULT_SUCCESS;
	zes_power_energy_counter_t energyCounter;
	zes_power_properties_t properties;
	zes_power_ext_properties_t extProps;

	for (uint32_t i = 0; i < powerCount; ++i) {
		result = getProperties(powerHandles[i], &properties, &extProps);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
		result = getEnergyCounter(powerHandles[i], &energyCounter);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}

		getEnergyThreshold(powerHandles[i]);

		result = getPowerLimits(powerHandles[i]);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
	}
	return result;
}
