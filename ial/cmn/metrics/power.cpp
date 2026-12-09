/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Power metrics: instantaneous draw (card and package domain), accumulated energy, and power limits.
 * CARD_DRAW, CARD_DRAW_GPU (package domain), ENERGY_CONSUMED, and ENERGY_CONSUMED_GPU are Live
 * metrics read from MetricCache. power.limit and power.max_limit are Static metrics that query the
 * power HAL directly at getter time.
 *
 * Each domain is reported under its own name, so the two are never conflated: power.draw and
 * energy.consumed are card-domain, power.draw.gpu and energy.consumed.gpu are package-domain
 * (ZES_POWER_DOMAIN_PACKAGE). The .gpu fields keep their names for --query-gpu compatibility.
 * A device that enumerates several power domains but no package handle reports N/A for both .gpu
 * fields while the card-domain fields still read; they never fall back to ZES_POWER_DOMAIN_GPU.
 * See power::getEnergy(), which logs the missing domain.
 *
 * On a device whose only power domain is ZES_POWER_DOMAIN_PACKAGE, power::getEnergy() serves that
 * single handle to the card request as well, so all four fields report package figures. Package
 * energy is the only thing such a device measures, so there is nothing gained by blanking the
 * card-domain fields.
 */

#include "power.h"
#include "device.h"
#include "metrics_registry.h"
#include "ze_api.h"
#include "zes_api.h"
#include <algorithm>
#include <array>
#include <optional>
#include <cstdint>
#include "utility/compat/format.h"
#include <power.h>
#include <ranges>
#include <span>
#include <string>
#include <vector>

namespace metrics::power {

namespace {

/**
 * @brief Renders the average power draw over [before, after] in watts.
 *
 * Divides the energy delta (µJ) by the time delta (µs), which yields watts directly. A counter
 * that wrapped within the window is accounted for by @ref energyDeltaUj.
 *
 * @param[in]  before Energy snapshot taken at the start of the sampling interval.
 * @param[in]  after  Energy snapshot taken at the end of the sampling interval.
 * @param[out] out    The draw formatted as @c "%.2f", or @c "N/A" when time did not advance or
 *                    the counter went backwards in a way a wrap cannot explain.
 *
 * @retval ZE_RESULT_SUCCESS                    @p out was written.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  @p before holds no reading, or time ran backwards.
 */
ze_result_t powerDraw(const EnergySnapshot &before, const EnergySnapshot &after, MetricValue &out)
{
	if (before.ts == 0 || after.ts < before.ts) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	const auto delta = energyDeltaUj(before, after);
	if (after.ts == before.ts || !delta) {
		out = "N/A";
		return ZE_RESULT_SUCCESS;
	}
	out = xpum::compat::format("{:.2f}", static_cast<double>(*delta) / static_cast<double>(after.ts - before.ts));
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Renders one cumulative energy counter as joules.
 *
 * Shared by @c energy.consumed and @c energy.consumed.gpu, which differ only in which
 * @ref EnergySnapshot they read.
 *
 * @param[in]  snap Snapshot closing the sampling window for the domain being reported.
 * @param[out] out  On success, the counter formatted as @c "%.2f" joules. Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                    The snapshot holds a reading.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE  @c snap.ts is zero — the device never produced a
 *                                              reading for this domain, either because the HAL
 *                                              call failed or because the domain is not enumerated.
 *
 * @throws None.
 */
ze_result_t energyJoules(const EnergySnapshot &snap, MetricValue &out)
{
	if (snap.ts == 0) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	out = xpum::compat::format("{:.2f}", static_cast<double>(snap.energy) / 1'000'000.0);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Reads one power limit of the device, as power::getReportedLimit() finds it.
 *
 * The limit comes from the card domain only, and is never taken from another domain or level
 * because the one asked for reads 0.
 *
 * @param[in]  d     Device to query.
 * @param[in]  level The level; std::nullopt for the enforced limit (sustained, otherwise burst).
 * @param[out] out   Set to the limit in watts, @c "%.2f" (e.g. @c "150.00"). Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   @p out was written.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No power HAL, or the device reports no such limit.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE       The limit read as 0 on every read.
 * @retval ZE_RESULT_NOT_READY                 The driver declined the read on every attempt.
 * @retval other                               No card limit was read because a power domain
 *                                             could not be read; see power::getReportedLimit().
 */
ze_result_t reportedLimitW(devInfo &d, std::optional<zes_power_level_t> level, MetricValue &out)
{
	auto *pw = d.dev->getPower();
	if (pw == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	PowerLimitExt limit{};
	if (const ze_result_t res = pw->getReportedLimit(level, limit); res != ZE_RESULT_SUCCESS) {
		return res;
	}
	out = xpum::compat::format("{:.2f}", static_cast<double>(limit.limitMw) / 1000.0);
	return ZE_RESULT_SUCCESS;
}

ze_result_t getBestLimitW(devInfo &d, MetricValue &out) { return reportedLimitW(d, std::nullopt, out); }

/** @brief Reads the power limit of one level; see reportedLimitW(). */
template <zes_power_level_t LEVEL> ze_result_t levelLimitW(devInfo &d, MetricValue &out, const MetricCache &)
{
	return reportedLimitW(d, LEVEL, out);
}

/**
 * @brief Queries the device for the maximum configurable power limit.
 *
 * Iterates over all power domain handles returned by the power HAL and returns the
 * maximum power limit from the first card-level (non-subdevice) domain that reports
 * a positive @c maxLimit value.
 *
 * @param[in]  d   Device to query. Must have been initialised; the function safely
 *                 returns @c ZE_RESULT_ERROR_UNSUPPORTED_FEATURE if the power HAL
 *                 sub-object is @c nullptr or returns no handles.
 * @param[out] out On success, set to a string formatted as @c "%.2f" watts
 *                 (e.g. @c "300.00"). Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS               A card-domain handle with a positive
 *                                         @c maxLimit was found and written to @p out.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE The power HAL is unavailable, no handles
 *                                         are exposed, or no card-domain handle reports
 *                                         a positive @c maxLimit.
 *
 * @pre @p d.dev must not be @c nullptr (undefined behaviour otherwise).
 *
 * @throws None — all HAL calls return @c ze_result_t error codes; no exceptions
 *                are thrown by this function.
 *
 * @note A local @c zes_power_ext_properties_t is always passed to @c getProperties
 *       because the HAL implementation dereferences it unconditionally
 *       (memset + pNext assignment).
 */
/**
 * @brief Reads one limit from the device-level power domain properties.
 *
 * @tparam LIMIT zes_power_properties_t::maxLimit, ::defaultLimit or ::minLimit.
 *
 * @retval ZE_RESULT_SUCCESS                   @p out holds the limit in watts.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE       Device-level domains exist but report no value.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No power HAL, or no device-level power domain.
 */
template <int32_t zes_power_properties_t::*LIMIT> ze_result_t propertyLimitW(devInfo &d, MetricValue &out)
{
	auto *pw = d.dev->getPower();
	if (pw == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	const uint32_t count = pw->getPowerCount();
	auto *handles = pw->getPowerHandles();
	if (handles == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	bool deviceLevel = false;
	for (uint32_t i = 0; i < count; ++i) {
		zes_power_properties_t props{};
		zes_power_ext_properties_t extProps{};
		props.stype = ZES_STRUCTURE_TYPE_POWER_PROPERTIES;
		extProps.stype = ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES;
		if (pw->getProperties(handles[i], &props, &extProps) != ZE_RESULT_SUCCESS || props.onSubdevice != 0U) {
			continue;
		}
		deviceLevel = true;
		if (props.*LIMIT > 0) {
			out = xpum::compat::format("{:.2f}", static_cast<double>(props.*LIMIT) / 1000.0);
			return ZE_RESULT_SUCCESS;
		}
	}
	// A device-level domain that reports -1 (or 0) does not know the limit; without one there is none.
	return deviceLevel ? ZE_RESULT_ERROR_NOT_AVAILABLE : ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

ze_result_t getMaxLimitW(devInfo &d, MetricValue &out)
{
	return propertyLimitW<&zes_power_properties_t::maxLimit>(d, out);
}

/**
 * @brief Reads the power limit with zesPowerGetLimitsExt2().
 *
 * Walks the device-level power domains in enumeration order, as propertyLimitW() does, and
 * reports the first limit above 0.
 *
 * @param[in]  d   Device to query.
 * @param[out] out On success, the limit in watts, @c "%.2f". Unchanged on failure.
 *
 * @retval ZE_RESULT_SUCCESS                   @p out holds the limit in watts.
 * @retval ZE_RESULT_ERROR_NOT_AVAILABLE       A device-level domain was read, but every limit read 0.
 * @retval ZE_RESULT_ERROR_UNSUPPORTED_FEATURE No power HAL, no device-level power domain, or every
 *                                             device-level domain reports the call as unsupported.
 * @retval other                               No domain could be read: the first error other than
 *                                             ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, in enumeration
 *                                             order.
 */
ze_result_t ext2LimitW(devInfo &d, MetricValue &out)
{
	auto *pw = d.dev->getPower();
	if (pw == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	const uint32_t count = pw->getPowerCount();
	auto *handles = pw->getPowerHandles();
	if (handles == nullptr) {
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	bool readOne = false;
	// The first error other than UNSUPPORTED_FEATURE: only domains that all report the call as
	// unsupported let powerLimitW() fall back, whatever order the driver lists them in.
	ze_result_t firstError = ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	for (uint32_t i = 0; i < count; ++i) {
		zes_power_properties_t props{};
		zes_power_ext_properties_t extProps{};
		if (pw->getProperties(handles[i], &props, &extProps) != ZE_RESULT_SUCCESS || props.onSubdevice != 0U) {
			continue;
		}
		uint32_t limitMw = 0;
		if (const ze_result_t res = pw->getLimitExt2(handles[i], limitMw); res != ZE_RESULT_SUCCESS) {
			if (firstError == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
				firstError = res;
			}
			continue;
		}
		readOne = true;
		if (limitMw > 0) {
			out = xpum::compat::format("{:.2f}", static_cast<double>(limitMw) / 1000.0);
			return ZE_RESULT_SUCCESS;
		}
	}
	return readOne ? ZE_RESULT_ERROR_NOT_AVAILABLE : firstError;
}

/**
 * @brief Reads the power limit behind @c power.limit and @c power.limit.requested.
 *
 * Takes the limit from zesPowerGetLimitsExt2(), see ext2LimitW(). Only where that reports
 * ZE_RESULT_ERROR_UNSUPPORTED_FEATURE does it fall back to the zesPowerGetLimitsExt() limit of
 * the card domain, see getBestLimitW(): sustained, otherwise burst.
 *
 * @param[in]  d   Device to query.
 * @param[out] out On success, the limit in watts, @c "%.2f". Unchanged on failure.
 * @return The result of ext2LimitW(), or of getBestLimitW() after the fallback.
 */
ze_result_t powerLimitW(devInfo &d, MetricValue &out)
{
	if (const ze_result_t res = ext2LimitW(d, out); res != ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
		return res;
	}
	return getBestLimitW(d, out);
}

constexpr auto CARD_DRAW =
	QueryMetric{// NOLINT(readability-identifier-naming)
				.name = "power.draw",
				.unit = "W",
				.description = "Card-domain power draw averaged over the sampling interval; computed from energy "
							   "counter deltas between cache snapshots",
				.source = MetricSource::Live,
				.groups = MetricGroup::POWER,
				.inputs = MetricInput::POWER,
				.getter = [](devInfo & /*d*/, MetricValue &out, const MetricCache &cache) -> ze_result_t {
					return powerDraw(cache.cardPowerBefore, cache.cardPowerAfter, out);
				}};

constexpr auto CARD_DRAW_GPU =
	QueryMetric{// NOLINT(readability-identifier-naming)
				.name = "power.draw.gpu",
				.unit = "W",
				.description = "Package-domain power draw averaged over the sampling interval; computed from "
							   "package energy counter deltas between cache snapshots. N/A on a device with no "
							   "package power domain",
				.source = MetricSource::Live,
				.groups = MetricGroup::POWER,
				.inputs = MetricInput::POWER,
				.getter = [](devInfo & /*d*/, MetricValue &out, const MetricCache &cache) -> ze_result_t {
					return powerDraw(cache.gpuPowerBefore, cache.gpuPowerAfter, out);
				}};

constexpr auto ENERGY_CONSUMED =
	QueryMetric{// NOLINT(readability-identifier-naming)
				.name = "energy.consumed",
				.unit = "J",
				.description = "Cumulative card-domain energy consumed since the last counter reset; monotonically "
							   "increasing until counter wrap. Counterpart of power.draw",
				.source = MetricSource::Live,
				.groups = MetricGroup::POWER,
				.inputs = MetricInput::POWER,
				.getter = [](devInfo & /*d*/, MetricValue &out, const MetricCache &cache) -> ze_result_t {
					return energyJoules(cache.cardPowerAfter, out);
				}};

constexpr auto ENERGY_CONSUMED_GPU = QueryMetric{
	// NOLINT(readability-identifier-naming)
	.name = "energy.consumed.gpu",
	.unit = "J",
	.description = "Cumulative package-domain energy consumed since the last counter reset; monotonically "
				   "increasing until counter wrap. N/A on a device with no package power domain. Counterpart of "
				   "power.draw.gpu",
	.source = MetricSource::Live,
	.groups = MetricGroup::POWER,
	.inputs = MetricInput::POWER,
	.getter = [](devInfo & /*d*/, MetricValue &out, const MetricCache &cache) -> ze_result_t {
		return energyJoules(cache.gpuPowerAfter, out);
	}};

constexpr auto INSTANT_DRAW = QueryMetric{
	// NOLINT(readability-identifier-naming)
	.name = "power.draw.instant",
	.unit = "W",
	.description = "Card-domain power draw at this moment, as the driver reports it (zesPowerGetUsage). Needs a "
				   "runtime and loader that support it; on CRI it comes from telemetry, which needs root",
	.source = MetricSource::Live,
	.groups = MetricGroup::POWER,
	.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
		auto *pw = d.dev->getPower();
		if (pw == nullptr) {
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}
		uint32_t milliwatts = 0;
		const auto r = pw->getInstantPower(&milliwatts, false);
		if (r == ZE_RESULT_SUCCESS) {
			out = xpum::compat::format("{:.2f}", static_cast<double>(milliwatts) / 1000.0);
		}
		return r;
	}};

// ── Power limit metrics ──────────────────────────────────────────────────────
// power.limit     = current power limit: zesPowerGetLimitsExt2(), else the card-domain zesPowerGetLimitsExt() limit
// power.max_limit = maximum configurable power limit from device properties

constexpr auto POWER_LIMIT_ALIASES =
	std::to_array<std::string_view>({"power.management.limit", "power.management.limit.default"});

constexpr auto LIMIT = QueryMetric{
	// NOLINT(readability-identifier-naming)
	.name = "power.limit",
	.aliases = POWER_LIMIT_ALIASES,
	.unit = "W",
	.description = "Current power limit: from zesPowerGetLimitsExt2() on the first device-level power domain that "
				   "reports a limit above 0; where that is unsupported, the zesPowerGetLimitsExt() limit of the card "
				   "domain, sustained where the domain reports one, otherwise burst",
	.source = MetricSource::Static,
	.groups = MetricGroup::POWER,
	.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t { return powerLimitW(d, out); }};

constexpr auto MAX_LIMIT = QueryMetric{
	// NOLINT(readability-identifier-naming)
	.name = "power.max_limit",
	.unit = "W",
	.description = "Maximum configurable power limit as reported by device properties; the upper bound for any "
				   "user-settable power limit",
	.source = MetricSource::Static,
	.groups = MetricGroup::POWER,
	.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t { return getMaxLimitW(d, out); }};

constexpr auto DEFAULT_LIMIT =
	QueryMetric{// NOLINT(readability-identifier-naming)
				.name = "power.limit.default",
				.unit = "W",
				.description = "Default power limit from device properties (the card's rated power)",
				.source = MetricSource::Static,
				.groups = MetricGroup::POWER,
				.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
					return propertyLimitW<&zes_power_properties_t::defaultLimit>(d, out);
				}};

constexpr auto MIN_LIMIT = QueryMetric{// NOLINT(readability-identifier-naming)
									   .name = "power.limit.min",
									   .unit = "W",
									   .description = "Lowest power limit that can be set, from device properties",
									   .source = MetricSource::Static,
									   .groups = MetricGroup::POWER,
									   .getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
										   return propertyLimitW<&zes_power_properties_t::minLimit>(d, out);
									   }};

constexpr auto REQUESTED_LIMIT = QueryMetric{
	// NOLINT(readability-identifier-naming)
	.name = "power.limit.requested",
	.unit = "W",
	.description = "Requested power limit: from zesPowerGetLimitsExt2() on the first device-level power domain "
				   "that reports a limit above 0; where that is unsupported, the same fallback as power.limit",
	.source = MetricSource::Static,
	.groups = MetricGroup::POWER,
	.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t { return powerLimitW(d, out); }};

constexpr auto MEMORY_INSTANT_DRAW =
	QueryMetric{// NOLINT(readability-identifier-naming)
				.name = "power.draw.memory.instant",
				.unit = "W",
				.description = "Memory-domain power draw at this moment, on devices with a memory power domain",
				.source = MetricSource::Live,
				.groups = MetricGroup::POWER,
				.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
					auto *pw = d.dev->getPower();
					if (pw == nullptr) {
						return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
					}
					uint32_t milliwatts = 0;
					const auto r = pw->getMemoryInstantPower(&milliwatts);
					if (r == ZE_RESULT_SUCCESS) {
						out = xpum::compat::format("{:.2f}", static_cast<double>(milliwatts) / 1000.0);
					}
					return r;
				}};

constexpr auto BURST_LIMIT = QueryMetric{// NOLINT(readability-identifier-naming)
										 .name = "power.limit.burst",
										 .unit = "W",
										 .description = "Burst power limit (PL2), on devices that report one",
										 .source = MetricSource::Static,
										 .groups = MetricGroup::POWER,
										 .getter = levelLimitW<ZES_POWER_LEVEL_BURST>};

constexpr auto PEAK_LIMIT = QueryMetric{// NOLINT(readability-identifier-naming)
										.name = "power.limit.peak",
										.unit = "W",
										.description = "Peak power limit (PL4), on devices that report one",
										.source = MetricSource::Static,
										.groups = MetricGroup::POWER,
										.getter = levelLimitW<ZES_POWER_LEVEL_PEAK>};

constexpr auto ALL = std::to_array<QueryMetric>({CARD_DRAW, CARD_DRAW_GPU, INSTANT_DRAW, ENERGY_CONSUMED,
												 ENERGY_CONSUMED_GPU, LIMIT, REQUESTED_LIMIT, BURST_LIMIT, PEAK_LIMIT,
												 MAX_LIMIT, DEFAULT_LIMIT, MIN_LIMIT, MEMORY_INSTANT_DRAW});

} // namespace

/**
 * @brief Returns the compile-time array of all power @c QueryMetric descriptors.
 *
 * Exposes the following metrics, all belonging to @c MetricGroup::POWER:
 * - @c power.draw           (Live)   — card-domain instantaneous draw in watts
 * - @c power.draw.gpu       (Live)   — package-domain draw in watts
 * - @c energy.consumed      (Live)   — cumulative card-domain energy in joules
 * - @c energy.consumed.gpu  (Live)   — cumulative package-domain energy in joules
 * - @c power.draw.instant   (Live)   — card-domain draw at this moment in watts
 * - @c power.limit          (Static) — current power limit in watts (zesPowerGetLimitsExt2, else Ext)
 * - @c power.limit.requested (Static) — requested power limit in watts; same source as power.limit
 * - @c power.limit.burst    (Static) — burst power limit in watts
 * - @c power.limit.peak     (Static) — peak power limit in watts
 * - @c power.max_limit      (Static) — maximum configurable power limit in watts
 *
 * @return A non-owning @c std::span over the internal @c ALL array. The span is valid
 *         for the lifetime of the program (the backing array has static storage duration).
 *
 * @throws None — @c noexcept; the array is statically allocated and the span
 *                constructor cannot throw.
 *
 * @note This function is intended to be called once during registry initialisation.
 *       Callers should not hold the span across a reload or re-registration event.
 */
std::span<const QueryMetric> getPowerMetrics() noexcept { return ALL; }

} // namespace metrics::power
