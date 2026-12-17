/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _POWER_H
#define _POWER_H

#include "sysman.h"
#include <array>
#include <vector>
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <span>
#include <string>

#define POWER_MONITOR_INTERNAL_PERIOD 80
#define DEFAULT_THROTTLE_POWER 300
/**
 * @brief Extended power limit descriptor
 *
 * This structure represents an extended power limit configuration for a device
 * or subdevice power domain. It provides information about specific power level
 * settings, current limit values, and whether the limit is locked.
 */
struct PowerLimitExt
{
	zes_power_level_t level; ///< Power level type (e.g., sustained, burst, peak)
	uint32_t limitMw;		 ///< Power limit value
	bool locked;			 ///< Indicates if the power limit is locked and cannot be modified
	zes_power_domain_t domain = ZES_POWER_DOMAIN_UNKNOWN; ///< Power domain that reports the limit
	bool ignored = false; ///< The hardware does not enforce the limit; see power::isLimitIgnored()
};

/**
 * @brief Where power::getThrottlePowerMw() took the power health threshold from.
 */
enum class ThrottlePowerSource
{
	BurstLimit, ///< The card's configured burst power limit (PL2), which a customer may have capped.
	AmcTdp,		///< The TDP in the AMC FRU data.
	Config,		///< device_thresholds.json, or DEFAULT_THROTTLE_POWER when it has no value.
};

class device; // Forward declaration

// Device-specific power thresholds to avoid DLL interface issues with STL containers
class PowerThresholds
{
private:
	std::map<uint32_t, uint64_t> healthDeviceToTdps;
	/** Guards the one-time config file load. std::once_flag and std::mutex can be neither copied
	 *  nor moved, so they live here behind power's unique_ptr rather than in power itself. */
	std::once_flag configFlag;
	/** Serialises AMC TDP reads and guards amcTdp and amcSettled. */
	std::mutex amcMutex;
	/** TDP in watts read from the AMC FRU, 0 until a read returns one. */
	uint64_t amcTdp = 0;
	/** Set once the AMC read gave a final answer, so it is not asked again. */
	bool amcSettled = false;
	/** The background AMC read started by power::preloadThrottlePower(), if any. */
	std::future<void> preload;

public:
	PowerThresholds() = default;
	~PowerThresholds() = default;

	// Getter - return default if not found
	uint64_t getThrottlePower(uint32_t deviceId, uint64_t defaultValue) const;

	// Setter for loading configuration
	void setThrottlePower(uint32_t deviceId, uint64_t value);

	// Runs load exactly once; concurrent callers wait until it has finished
	void loadConfigOnce(const std::function<void()> &load) { std::call_once(configFlag, load); }

	/**
	 * Returns the AMC TDP, calling read first unless an earlier call already settled it. read
	 * stores the TDP it got, if any, and returns true when its answer is final; false (AMC busy or
	 * not responding) leaves the TDP to be read again on the next call. Concurrent callers wait.
	 */
	/// Runs task on its own thread unless one is already running. Returns false if no thread could
	/// be started.
	bool startPreload(const std::function<void()> &task);

	/// Waits for the thread started by startPreload(), if any.
	void waitPreload()
	{
		if (preload.valid()) {
			preload.wait();
		}
	}

	uint64_t amcThrottlePower(const std::function<bool(uint64_t &)> &read)
	{
		std::lock_guard<std::mutex> lock(amcMutex);
		if (!amcSettled) {
			amcSettled = read(amcTdp);
		}
		return amcTdp;
	}
};

class LIBXPUM_API power : public sysman
{
private:
	uint32_t powerCount;
	zes_pwr_handle_t *powerHandles;
	zes_device_handle_t zeDeviceHandle;
	device *deviceHandle;
	std::unique_ptr<PowerThresholds> thresholds;
	uint64_t defaultThrottlePower;
	/** One flag per getEnergy() domain — index 0 card, index 1 package — set once its
	 *  "domain not exposed" notice has been logged, so a dump loop reports it once. */
	std::array<bool, 2> energyDomainMissingLogged;
	/** Same, for the getEnergyPerTile() notice, which a stats run repeats per sample. */
	bool perTileEnergyDomainMissingLogged;

	// Threshold loading. Private because they write the threshold state without the locks:
	// only getThrottlePowerMw() and preloadThrottlePower() call them, under PowerThresholds'
	// mutex and once_flag, so a direct call could race the preload thread.
	void ensureThrottlePowerLoaded();
	bool readAmcThrottlePower(uint64_t &watts);
	void loadConfigThresholds();
	void loadThresholdSection(const nlohmann::json &thresholdsJson, const std::string &key,
							  std::function<void(uint32_t, uint64_t)> setter);
	static uint32_t parseDeviceId(const std::string &hexKey);
	static ze_result_t readLimitsExt(zes_pwr_handle_t handle, std::vector<zes_power_limit_ext_desc_t> &descs);
	static const PowerLimitExt *findLimit(std::span<const PowerLimitExt> limits, zes_power_domain_t domain,
										  zes_power_level_t level) noexcept;

public:
	power();
	~power();
	// power owns powerHandles and thresholds; a member-wise copy or move would leave two objects
	// releasing the same memory.
	power(const power &) = delete;
	power &operator=(const power &) = delete;
	power(power &&) = delete;
	power &operator=(power &&) = delete;
	ze_result_t enumPowerDomains(zes_device_handle_t device);
	ze_result_t getProperties(zes_pwr_handle_t powerHandle, zes_power_properties_t *properties,
							  zes_power_ext_properties_t *extProps);
	/**
	 * @brief Reads the power limit of one power domain with zesPowerGetLimitsExt2(), again while it
	 * returns ZE_RESULT_NOT_READY (see sysman_retry::callUntilReady()).
	 *
	 * @param[in]  powerHandle The power domain.
	 * @param[out] limitMw     The limit in milliwatts. Unchanged on failure.
	 * @return The result of zesPowerGetLimitsExt2(), or ZE_RESULT_ERROR_UNSUPPORTED_FEATURE when the
	 *         loader does not export it; the entry point is looked up at run time.
	 */
	ze_result_t getLimitExt2(zes_pwr_handle_t powerHandle, uint32_t &limitMw);
	ze_result_t getEnergyCounter(zes_pwr_handle_t powerHandle, zes_power_energy_counter_t *energyCounter);
	ze_result_t getEnergyThreshold(zes_pwr_handle_t powerHandle);
	ze_result_t getPowerLimits(zes_pwr_handle_t powerHandle);
	ze_result_t getEnergy(uint64_t *power, uint64_t *timeStamp, bool forPackage);
	[[nodiscard]] ze_result_t getInstantPower(uint32_t *milliwatts, bool forGPU);
	[[nodiscard]] ze_result_t getMemoryInstantPower(uint32_t *milliwatts);

	/// Spelled-out name of a Level Zero power domain, e.g. "Card". Never null; "Unknown" for
	/// domains this build does not name.
	static const char *domainName(zes_power_domain_t domain);

	/**
	 * @param [out] tileEnergy  Map of tile_id -> (energy_microjoules, timestamp_microseconds).
	 * @param [out] domainUsed  Optional. Set to the domain the readings came from, or to
	 *                          ZES_POWER_DOMAIN_UNKNOWN when no reading was taken or when the
	 *                          per-tile readings do not all share one domain. Callers that label
	 *                          the figure must not assume a domain without consulting this.
	 */
	ze_result_t getEnergyPerTile(std::map<uint32_t, std::pair<uint64_t, uint64_t>> &tileEnergy,
								 zes_power_domain_t *domainUsed = nullptr);
	ze_result_t setSustainedLimit(uint32_t limit_mw, int32_t tile_id = -1);
	ze_result_t setBurstLimit(uint32_t limit_mw);
	ze_result_t setPeakLimit(uint32_t limit_ac_mw, uint32_t limit_dc_mw);
	ze_result_t getLimitsExt(std::vector<PowerLimitExt> &limits);
	/**
	 * @brief Finds the limit xpu-smi reports for a device, in one domain and at one level.
	 *
	 * The domain is always the card domain; a device without one, or whose card domain could not
	 * be read, reports no limit. The limit is never taken from another domain or level, also not
	 * because the one chosen reads 0: xe reports a limit
	 * whose pcode mailbox read failed as 0, and taking another one showed, for example, the
	 * critical limit (959 W on CRI) as power.limit.
	 *
	 * @param[in] limits The limits, as getLimitsExt() returns them.
	 * @param[in] level  The level to find; std::nullopt for the enforced limit: sustained where
	 *                   the domain reports it, otherwise burst, never peak.
	 * @return The first card-domain limit of that level, whatever its value; nullptr when there is
	 *         none.
	 */
	static const PowerLimitExt *findReportedLimit(std::span<const PowerLimitExt> limits,
												  std::optional<zes_power_level_t> level) noexcept;
	/**
	 * @brief Whether a handle of @p handleDomain answers a getEnergy() request.
	 *
	 * A handle answers when it is of the requested domain. A card request is also answered by
	 * the device's only handle when that handle is the package domain. A package request is
	 * never answered by the GPU domain.
	 *
	 * @param[in] handleDomain The domain of the handle.
	 * @param[in] forPackage   The package domain when true, the card domain when false.
	 * @param[in] powerCount   The number of power handles the device enumerates.
	 * @return true when the handle serves the request, false when it is skipped.
	 */
	static bool energyDomainMatches(zes_power_domain_t handleDomain, bool forPackage, uint32_t powerCount) noexcept;
	ze_result_t getReportedLimit(std::optional<zes_power_level_t> level, PowerLimitExt &limit);
	ze_result_t setLimitsExt(int32_t tile_id, zes_power_level_t level, uint32_t limit_mw);
	ze_result_t getDomainLimits(std::map<zes_power_domain_t, std::map<zes_power_level_t, int32_t>> &domainLimits);
	ze_result_t getMaxPowerLimit(std::string &range);

	uint32_t getPowerCount() { return powerCount; }
	/**
	 * @brief Gets the power health threshold of the device, in milliwatts.
	 *
	 * @param[in]  pciDeviceId  PCI device ID, for the device-specific config file entry.
	 * @param[out] source       Optional. Set to where the threshold came from.
	 * @param[out] burstLimitMw Optional. Set to the card burst limit (PL2) the threshold was
	 *                          derived from, or to 0 when it did not come from PL2.
	 */
	uint64_t getThrottlePowerMw(uint32_t pciDeviceId, ThrottlePowerSource *source = nullptr,
								uint32_t *burstLimitMw = nullptr);
	/// Guard band, in percent, the power health threshold sits above the card burst limit (PL2).
	/// Firmware holds a card under load at PL2, so power at or just above it is the card running
	/// as configured, not a reason to warn.
	static constexpr uint32_t BURST_LIMIT_GUARD_BAND_PERCENT = 5;
	/// Power health threshold for a card burst limit (PL2): PL2 plus BURST_LIMIT_GUARD_BAND_PERCENT,
	/// in milliwatts, rounded up, so power reads as at or above it exactly when it is at or above
	/// PL2 x 1.05.
	static uint64_t burstLimitThresholdMw(uint32_t burstLimitMw) noexcept;
	/**
	 * @brief The power health Warning description, e.g.
	 * "Unhealthy power domain value, 112 >= 105 (power limit PL2 100 W + 5% guard band)".
	 *
	 * @param[in] powerMw      The measured power.
	 * @param[in] thresholdMw  The threshold it was compared with, as getThrottlePowerMw() returns it.
	 * @param[in] source       Where the threshold came from.
	 * @param[in] burstLimitMw The PL2 the threshold came from; used only for ThrottlePowerSource::BurstLimit.
	 */
	static std::string powerHealthWarning(uint64_t powerMw, uint64_t thresholdMw, ThrottlePowerSource source,
										  uint32_t burstLimitMw);
	/// Average power in milliwatts, rounded down, of @p energyUj microjoules used over
	/// @p intervalUs microseconds. 0 for an interval of 0.
	static uint64_t averagePowerMw(uint64_t energyUj, uint64_t intervalUs) noexcept;
	/// Highest card burst limit (PL2) taken as the power health threshold: 2 kW, well above any
	/// supported card. A higher PL2, e.g. UINT32_MAX mW, is a bad or sentinel value.
	static constexpr uint32_t MAX_PLAUSIBLE_BURST_LIMIT_MW = 2'000'000;
	/// Whether a card burst limit (PL2) is a usable power health threshold: above 0 and at most
	/// MAX_PLAUSIBLE_BURST_LIMIT_MW.
	static bool isPlausibleBurstLimitMw(uint32_t limitMw) noexcept;
	/// Whether the hardware ignores a limit: its enabled state can be set and it is disabled.
	static bool isLimitIgnored(const zes_power_limit_ext_desc_t &desc) noexcept;
	/// A power in milliwatts as watts for health output, e.g. "300" or "250.6". Never rounded.
	static std::string formatMwAsWatts(uint64_t milliwatts);
	/// Whether @p limitMw is below a domain's reported minimum; a minimum of 0 or less is none.
	[[nodiscard]] static bool isBelowMinLimit(uint32_t limitMw, int32_t minLimitMw) noexcept;
	/// The settable range in whole watts, e.g. "188 to 375", from a domain's reported limits.
	[[nodiscard]] static std::string limitRangeW(int32_t minLimitMw, int32_t maxLimitMw);
	/// Short description of a threshold source for health output, e.g. "power limit PL2". Never null.
	static const char *throttlePowerSourceName(ThrottlePowerSource source) noexcept;
	void preloadThrottlePower();
	zes_pwr_handle_t *getPowerHandles() { return powerHandles; }
	ze_result_t setPowerLimit(double powerLimit);

	ze_result_t init(zes_device_handle_t zeDevice) override;
	ze_result_t init(zes_device_handle_t zeDevice, class device *device);
	ze_result_t zesRun(zes_device_handle_t device) override;
};

#endif