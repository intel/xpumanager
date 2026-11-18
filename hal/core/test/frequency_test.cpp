/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Unit tests for the per-tile frequency getters. The Level Zero frequency calls they make are
 * defined here, so the test needs no GPU and can list a device's frequency domains in any order.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "frequency.h"
#include "utility/logger/log_level.h"
#include "utility/logger/log_record.h"
#include "utility/logger/logger.h"
#include "utility/logger/sink_base.h"
#include "utility/scope_exit.h"

#ifdef INFO
#undef INFO
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

/** @brief One frequency domain as the fake device reports it. */
struct FakeDomain
{
	zes_freq_domain_t type;		  ///< Domain type returned by zesFrequencyGetProperties.
	bool onSubdevice;			  ///< Whether the domain is on a subdevice.
	uint32_t subdeviceId;		  ///< Subdevice of the domain when onSubdevice is set.
	ze_result_t propertiesResult; ///< Result returned by zesFrequencyGetProperties.
	ze_result_t rangeResult;	  ///< Result returned by zesFrequencyGetRange.
	zes_freq_range_t range;		  ///< Range written by zesFrequencyGetRange when it succeeds.
	double actual;				  ///< Actual clock written by zesFrequencyGetState.
};

constexpr std::size_t MAX_DOMAINS = 4;

/**
 * @brief The domains the fake device reports, in enumeration order.
 *
 * @return The mutable list, set by each test before frequency::init().
 */
std::vector<FakeDomain> &domains()
{
	static std::vector<FakeDomain> list;
	return list;
}

/**
 * @brief Storage whose element addresses serve as distinct opaque handles.
 *
 * @return One element per possible domain plus one for the device.
 */
std::array<int, MAX_DOMAINS + 1> &handleStorage()
{
	static std::array<int, MAX_DOMAINS + 1> storage{};
	return storage;
}

/**
 * @brief The handle of the domain at @p index.
 *
 * @param [in] index Position of the domain in domains()
 * @return A handle the fakes below map back to that domain
 */
zes_freq_handle_t domainHandle(std::size_t index)
{
	// reinterpret_cast: the C API's handles are opaque pointers that the fakes never follow.
	return reinterpret_cast<zes_freq_handle_t>(&handleStorage().at(index));
}

/**
 * @brief The handle of the fake device.
 *
 * @return A non-null handle that zesDeviceEnumFrequencyDomains accepts
 */
zes_device_handle_t fakeDevice() { return reinterpret_cast<zes_device_handle_t>(&handleStorage().at(MAX_DOMAINS)); }

/**
 * @brief The fake domain behind @p handle.
 *
 * @param [in] handle A handle returned by zesDeviceEnumFrequencyDomains
 * @return The domain
 * @throws std::out_of_range The handle is not one of the fake domains
 */
const FakeDomain &domainOf(zes_freq_handle_t handle)
{
	for (std::size_t i = 0; i < domains().size(); ++i) {
		if (domainHandle(i) == handle) {
			return domains()[i];
		}
	}
	throw std::out_of_range("unknown frequency handle");
}

/** @brief In-memory sink capturing every record, prefix included. */
class CaptureSink final : public Sink
{
	std::string captured;

public:
	/**
	 * @brief Appends the record's prefix and message to the captured text.
	 *
	 * @param [in] record The log record
	 */
	void emit(const LogRecord &record) override
	{
		captured += std::string(record.prefix);
		captured += std::string(record.msg);
	}

	/// @brief Nothing to flush: the text is kept in memory.
	void sync() noexcept override {}

	/**
	 * @brief Everything captured so far.
	 *
	 * @return The captured text
	 */
	[[nodiscard]] const std::string &str() const noexcept { return captured; }
};

/**
 * @brief Runs @p action at the default log level and returns what it logged.
 *
 * The sinks and the log level are restored afterwards, also when @p action throws.
 *
 * @param [in] action Callable to run
 * @return Everything @p action logged
 */
template <typename Action> std::string logAtDefaultLevel(Action &&action)
{
	const LogLevel saved = Logger::getLevel();
	auto sink = std::make_shared<CaptureSink>();
	Logger::setLevel(LogLevel::INFO);
	Logger::instance().setSink(sink);
	const ScopeExit restore{[saved] {
		Logger::instance().setSink(nullptr);
		Logger::setLevel(saved);
	}};
	std::forward<Action>(action)();
	return sink->str();
}

} // namespace

// The fakes replace the loader's entry points for the frequency calls these tests make.
extern "C" {

/**
 * @brief Fake zesDeviceEnumFrequencyDomains: reports the domains set in domains().
 *
 * @param [in] hDevice Unused
 * @param [in,out] pCount Receives the number of domains
 * @param [out] phFrequency Receives the handles when not null
 * @return ZE_RESULT_SUCCESS
 */
ze_result_t zesDeviceEnumFrequencyDomains([[maybe_unused]] zes_device_handle_t hDevice, uint32_t *pCount,
										  zes_freq_handle_t *phFrequency)
{
	if (phFrequency != nullptr) {
		for (std::size_t i = 0; i < domains().size() && i < *pCount; ++i) {
			phFrequency[i] = domainHandle(i);
		}
	}
	*pCount = static_cast<uint32_t>(domains().size());
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fake zesFrequencyGetProperties: reports the domain's type and subdevice, or fails as set.
 *
 * @param [in] hFrequency Domain handle
 * @param [out] pProperties Receives the type, onSubdevice and subdeviceId when the read succeeds
 * @return The domain's propertiesResult
 */
ze_result_t zesFrequencyGetProperties(zes_freq_handle_t hFrequency, zes_freq_properties_t *pProperties)
{
	const FakeDomain &domain = domainOf(hFrequency);
	if (domain.propertiesResult != ZE_RESULT_SUCCESS) {
		return domain.propertiesResult;
	}
	pProperties->type = domain.type;
	pProperties->onSubdevice = domain.onSubdevice ? 1 : 0;
	pProperties->subdeviceId = domain.subdeviceId;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fake zesFrequencyGetState: reports the domain's actual clock.
 *
 * @param [in] hFrequency Domain handle
 * @param [out] pState Receives the actual clock
 * @return ZE_RESULT_SUCCESS
 */
ze_result_t zesFrequencyGetState(zes_freq_handle_t hFrequency, zes_freq_state_t *pState)
{
	pState->actual = domainOf(hFrequency).actual;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fake zesFrequencyGetRange: reports the domain's range, or fails as set.
 *
 * @param [in] hFrequency Domain handle
 * @param [out] pLimits Receives the range when the read succeeds
 * @return The domain's rangeResult
 */
ze_result_t zesFrequencyGetRange(zes_freq_handle_t hFrequency, zes_freq_range_t *pLimits)
{
	const FakeDomain &domain = domainOf(hFrequency);
	if (domain.rangeResult == ZE_RESULT_SUCCESS) {
		*pLimits = domain.range;
	}
	return domain.rangeResult;
}

} // extern "C"

TEST_CASE("getFreqRangePerTile keys each range like getCurFreqPerTile keys the clock, in any enumeration order")
{
	// Subdevice 1 is enumerated before subdevice 0; each range must still land on its own tile.
	domains() = {
		{ZES_FREQ_DOMAIN_GPU, true, 1, ZE_RESULT_SUCCESS, ZE_RESULT_SUCCESS, {300.0, 1600.0}, 900.0},
		{ZES_FREQ_DOMAIN_GPU, true, 0, ZE_RESULT_SUCCESS, ZE_RESULT_SUCCESS, {2000.0, 2200.0}, 2100.0},
		{ZES_FREQ_DOMAIN_MEDIA, true, 0, ZE_RESULT_SUCCESS, ZE_RESULT_SUCCESS, {1200.0, 1500.0}, 1300.0},
	};
	frequency freq;
	REQUIRE(freq.init(fakeDevice()) == ZE_RESULT_SUCCESS);

	std::map<uint32_t, double> clocks;
	REQUIRE(freq.getCurFreqPerTile(ZES_FREQ_DOMAIN_GPU, clocks) == ZE_RESULT_SUCCESS);
	std::map<uint32_t, zes_freq_range_t> ranges;
	freq.getFreqRangePerTile(ZES_FREQ_DOMAIN_GPU, ranges);

	REQUIRE(clocks.size() == 2);
	REQUIRE(ranges.size() == 2);
	CHECK(clocks.at(0) == doctest::Approx(2100.0));
	CHECK(ranges.at(0).min == doctest::Approx(2000.0));
	CHECK(ranges.at(0).max == doctest::Approx(2200.0));
	CHECK(clocks.at(1) == doctest::Approx(900.0));
	CHECK(ranges.at(1).min == doctest::Approx(300.0));
	CHECK(ranges.at(1).max == doctest::Approx(1600.0));

	freq.getFreqRangePerTile(ZES_FREQ_DOMAIN_MEDIA, ranges);
	REQUIRE(ranges.size() == 1);
	CHECK(ranges.at(0).min == doctest::Approx(1200.0));
	CHECK(ranges.at(0).max == doctest::Approx(1500.0));
}

TEST_CASE("getFreqRangePerTile puts a domain that is not on a subdevice on tile 0 and quietly skips unreadable ones")
{
	// Unreadable domains must be skipped and the read must go on past them. The properties-unreadable
	// domain comes after the device-level one on purpose: its zero-initialised properties would read as
	// a device-level GPU domain, so keeping it would overwrite tile 0's range. The device-level domain
	// reports a stale subdevice ID, which must not move it off tile 0.
	domains() = {
		{ZES_FREQ_DOMAIN_GPU, true, 1, ZE_RESULT_SUCCESS, ZE_RESULT_ERROR_UNSUPPORTED_FEATURE, {0.0, 0.0}, 0.0},
		{ZES_FREQ_DOMAIN_GPU, false, 3, ZE_RESULT_SUCCESS, ZE_RESULT_SUCCESS, {400.0, 2400.0}, 0.0},
		{ZES_FREQ_DOMAIN_GPU, true, 4, ZE_RESULT_ERROR_UNKNOWN, ZE_RESULT_SUCCESS, {300.0, 1600.0}, 0.0},
		{ZES_FREQ_DOMAIN_GPU, true, 2, ZE_RESULT_SUCCESS, ZE_RESULT_SUCCESS, {500.0, 1500.0}, 0.0},
	};
	frequency freq;
	REQUIRE(freq.init(fakeDevice()) == ZE_RESULT_SUCCESS);

	std::map<uint32_t, zes_freq_range_t> ranges{{7, {1.0, 2.0}}}; // stale entry that must be cleared
	const std::string logText = logAtDefaultLevel([&] { freq.getFreqRangePerTile(ZES_FREQ_DOMAIN_GPU, ranges); });

	REQUIRE(ranges.size() == 2);
	CHECK(ranges.at(0).min == doctest::Approx(400.0));
	CHECK(ranges.at(0).max == doctest::Approx(2400.0));
	CHECK(ranges.at(2).min == doctest::Approx(500.0));
	CHECK(ranges.at(2).max == doctest::Approx(1500.0));
	CHECK(logText.empty()); // an unreadable domain is no error
}
