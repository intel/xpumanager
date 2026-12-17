/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "cmd_config.h"
#include "device.h"
#include "firmware.h" // for igsc_lib.h, which only builds with the warning settings fwupd.h gives it
#include "utility/logger/logger.h"
#include "utility/logger/ostream_sink.h"
#include "utility/scope_exit.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Defined by the xpu-smi executable; cmds.h declares it extern.
std::string progName = "test";

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::array<int, 4> fakeHandleStorage{};
zes_power_domain_t fakeStandardDomain = ZES_POWER_DOMAIN_CARD;
int32_t fakeStandardMaxLimitMw = 660000;
int32_t fakeStandardMinLimitMw = 1000;
std::vector<zes_power_limit_ext_desc_t> fakeStandardLimits{};
uint32_t setLimitsExtCalls = 0U;
zes_power_level_t lastSetStandardLevel = ZES_POWER_LEVEL_UNKNOWN;
int32_t lastSetStandardLimitMw = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

template <typename Handle> [[nodiscard]] Handle fakeHandle(std::size_t index)
{
	return reinterpret_cast<Handle>(&fakeHandleStorage.at(index));
}

void resetFakePowerState()
{
	fakeStandardDomain = ZES_POWER_DOMAIN_CARD;
	fakeStandardMaxLimitMw = 660000;
	fakeStandardMinLimitMw = 1000;
	fakeStandardLimits.clear();
	setLimitsExtCalls = 0U;
	lastSetStandardLevel = ZES_POWER_LEVEL_UNKNOWN;
	lastSetStandardLimitMw = 0;
	cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "", false);
	cmdConfig::setConfigOption(configCmdType::POWERTYPE, "", false);
}

/** @brief What the fake Sysman ECC functions below report, and how often ECC was set. */
struct FakeEcc
{
	ze_result_t availableResult = ZE_RESULT_SUCCESS;					/**< Returned by zesDeviceEccAvailable() */
	ze_result_t configurableResult = ZE_RESULT_SUCCESS;					/**< Returned by zesDeviceEccConfigurable() */
	ze_result_t stateResult = ZE_RESULT_SUCCESS;						/**< Returned by zesDeviceGetEccState() */
	ze_result_t setStateResult = ZE_RESULT_SUCCESS;						/**< Returned by zesDeviceSetEccState() */
	zes_device_ecc_state_t currentState = ZES_DEVICE_ECC_STATE_ENABLED; /**< Current state it reports */
	zes_device_ecc_state_t pendingState = ZES_DEVICE_ECC_STATE_ENABLED; /**< Pending state it reports */
	zes_structure_type_t stateStype{}; /**< Structure type zesDeviceGetEccState() was last given */
	uint32_t setStateCalls = 0U;	   /**< Number of zesDeviceSetEccState() calls */
	ze_bool_t available = true;		   /**< Availability zesDeviceEccAvailable() reports */
	ze_bool_t configurable = true;	   /**< Configurability zesDeviceEccConfigurable() reports */
	bool coreEccFlag = false;		   /**< Whether zeDeviceGetProperties() sets ZE_DEVICE_PROPERTY_FLAG_ECC */
};

/**
 * @brief The state of the fake Sysman ECC functions, shared by every test case in this file.
 * @return The fake ECC state.
 */
FakeEcc &fakeEcc()
{
	static FakeEcc state;
	return state;
}

/** @brief Makes the fake Sysman report ECC that is on and can be changed, and clears the --memoryecc option. */
void resetFakeEccState()
{
	fakeEcc() = FakeEcc{};
	cmdConfig::setConfigOption(configCmdType::MEMORYECC, "", false);
}

/**
 * @brief Makes the fake Sysman report ECC that is always on, and clears the --memoryecc option. Sysman then says ECC
 *        is available but not configurable, reports no pending state, and refuses any change as unsupported.
 */
void fakeAlwaysOnEcc()
{
	resetFakeEccState();
	fakeEcc().configurable = false;
	fakeEcc().pendingState = ZES_DEVICE_ECC_STATE_UNAVAILABLE;
}

/**
 * @brief The pending action Sysman reports with an ECC state.
 * @return A warm card reset while the pending state differs from the current one, otherwise no action.
 */
zes_device_action_t fakeEccPendingAction()
{
	return fakeEcc().currentState == fakeEcc().pendingState ? ZES_DEVICE_ACTION_NONE
															: ZES_DEVICE_ACTION_WARM_CARD_RESET;
}

} // namespace

extern "C" {

ze_result_t zesDeviceEnumPowerDomains(zes_device_handle_t, uint32_t *pCount, zes_pwr_handle_t *phPower)
{
	if (phPower != nullptr && *pCount >= 1U) {
		phPower[0] = fakeHandle<zes_pwr_handle_t>(2);
	}
	*pCount = 1U;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesPowerGetProperties(zes_pwr_handle_t, zes_power_properties_t *pProperties)
{
	if (pProperties == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	pProperties->onSubdevice = false;
	pProperties->subdeviceId = 0U;
	pProperties->canControl = true;
	pProperties->isEnergyThresholdSupported = false;
	pProperties->defaultLimit = fakeStandardMaxLimitMw;
	pProperties->minLimit = fakeStandardMinLimitMw;
	pProperties->maxLimit = fakeStandardMaxLimitMw;
	if (pProperties->pNext != nullptr) {
		auto *extProps = static_cast<zes_power_ext_properties_t *>(pProperties->pNext);
		if (extProps->stype == ZES_STRUCTURE_TYPE_POWER_EXT_PROPERTIES) {
			extProps->domain = fakeStandardDomain;
			if (extProps->defaultLimit != nullptr) {
				extProps->defaultLimit->limit = fakeStandardMaxLimitMw;
			}
		}
	}
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesPowerGetLimits(zes_pwr_handle_t, zes_power_sustained_limit_t *pSustained,
							  zes_power_burst_limit_t *pBurst, zes_power_peak_limit_t *pPeak)
{
	if (pSustained != nullptr) {
		pSustained->enabled = true;
		pSustained->power = fakeStandardMaxLimitMw;
		pSustained->interval = 1000;
	}
	if (pBurst != nullptr) {
		pBurst->enabled = false;
		pBurst->power = -1;
	}
	if (pPeak != nullptr) {
		pPeak->powerAC = -1;
		pPeak->powerDC = -1;
	}
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesPowerGetLimitsExt(zes_pwr_handle_t, uint32_t *pCount, zes_power_limit_ext_desc_t *pSustained)
{
	if (pCount == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	if (fakeStandardLimits.empty()) {
		*pCount = 0U;
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	if (pSustained != nullptr) {
		const uint32_t copyCount = std::min(*pCount, static_cast<uint32_t>(fakeStandardLimits.size()));
		for (uint32_t i = 0U; i < copyCount; ++i) {
			pSustained[i] = fakeStandardLimits[i];
		}
	}
	*pCount = static_cast<uint32_t>(fakeStandardLimits.size());
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesPowerSetLimitsExt(zes_pwr_handle_t, uint32_t *pCount, zes_power_limit_ext_desc_t *pSustained)
{
	++setLimitsExtCalls;
	if (pCount != nullptr && pSustained != nullptr) {
		for (uint32_t i = 0U; i < *pCount; ++i) {
			for (auto &desc : fakeStandardLimits) {
				if (desc.level == pSustained[i].level) {
					if (desc.limit != pSustained[i].limit || *pCount == 1U) {
						lastSetStandardLevel = pSustained[i].level;
						lastSetStandardLimitMw = pSustained[i].limit;
					}
					desc.limit = pSustained[i].limit;
				}
			}
		}
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fake of zesDeviceEccAvailable(): reports the availability set in fakeEcc().
 * @param[out] pAvailable Receives fakeEcc().available.
 * @return fakeEcc().availableResult
 */
ze_result_t zesDeviceEccAvailable(zes_device_handle_t, ze_bool_t *pAvailable)
{
	if (pAvailable != nullptr) {
		*pAvailable = fakeEcc().available;
	}
	return fakeEcc().availableResult;
}

/**
 * @brief Fake of zesDeviceEccConfigurable(): reports the configurability set in fakeEcc().
 * @param[out] pConfigurable Receives fakeEcc().configurable.
 * @return fakeEcc().configurableResult
 */
ze_result_t zesDeviceEccConfigurable(zes_device_handle_t, ze_bool_t *pConfigurable)
{
	if (pConfigurable != nullptr) {
		*pConfigurable = fakeEcc().configurable;
	}
	return fakeEcc().configurableResult;
}

/**
 * @brief Fake of zesDeviceGetEccState(): reports the states set in fakeEcc() and records the structure type it is
 *        given.
 * @param[in,out] pState Receives the current and pending state and the pending action, also when the read fails.
 * @return fakeEcc().stateResult
 */
ze_result_t zesDeviceGetEccState(zes_device_handle_t, zes_device_ecc_properties_t *pState)
{
	// Like Sysman, fill in the states even when the read fails.
	if (pState != nullptr) {
		fakeEcc().stateStype = pState->stype;
		pState->currentState = fakeEcc().currentState;
		pState->pendingState = fakeEcc().pendingState;
		pState->pendingAction = fakeEccPendingAction();
	}
	return fakeEcc().stateResult;
}

/**
 * @brief Fake of zesDeviceSetEccState(): counts the call and, unless fakeEcc().setStateResult is an error, makes the
 *        requested state the pending one.
 * @param[in]  newState Requested state.
 * @param[out] pState   Receives the current and pending state and the pending action after the change.
 * @return fakeEcc().setStateResult, or ZE_RESULT_ERROR_INVALID_NULL_POINTER for a null argument.
 */
ze_result_t zesDeviceSetEccState(zes_device_handle_t, const zes_device_ecc_desc_t *newState,
								 zes_device_ecc_properties_t *pState)
{
	++fakeEcc().setStateCalls;
	if (newState == nullptr || pState == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	if (fakeEcc().setStateResult != ZE_RESULT_SUCCESS) {
		return fakeEcc().setStateResult;
	}
	fakeEcc().pendingState = newState->state;
	pState->currentState = fakeEcc().currentState;
	pState->pendingState = fakeEcc().pendingState;
	pState->pendingAction = fakeEccPendingAction();
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Fake of zeDeviceGetProperties() for every core device handle in this binary: sets only the flags.
 * @param[out] pDeviceProperties Receives ZE_DEVICE_PROPERTY_FLAG_ECC in flags if fakeEcc().coreEccFlag is set.
 * @return ZE_RESULT_SUCCESS, or ZE_RESULT_ERROR_INVALID_NULL_POINTER for a null argument.
 */
ze_result_t zeDeviceGetProperties(ze_device_handle_t, ze_device_properties_t *pDeviceProperties)
{
	if (pDeviceProperties == nullptr) {
		return ZE_RESULT_ERROR_INVALID_NULL_POINTER;
	}
	pDeviceProperties->flags =
		fakeEcc().coreEccFlag ? static_cast<ze_device_property_flags_t>(ZE_DEVICE_PROPERTY_FLAG_ECC) : 0U;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesDeviceGetProperties(zes_device_handle_t, zes_device_properties_t *pProperties)
{
	if (pProperties != nullptr) {
		pProperties->numSubdevices = 1U;
	}
	return ZE_RESULT_SUCCESS;
}

} // extern "C"

namespace {

/** @brief Column where option names start: the HEADING indent. */
constexpr std::size_t NAME_COLUMN = static_cast<std::size_t>(HEADING);

/** @brief Column where option descriptions start, so SUB_HEADING continuation lines line up under them. */
constexpr std::size_t DESC_COLUMN = static_cast<std::size_t>(SUB_HEADING);

/**
 * @brief Runs cmdConfig::help() and returns what it printed.
 *
 * @return The help text, one entry per line, without line terminators.
 */
std::vector<std::string> captureConfigHelpLines()
{
	std::ostringstream oss;
	Logger::instance().setSink(std::make_shared<OStreamSink>(oss));
	{
		// Restore the default stdout/stderr sinks so later tests are unaffected.
		ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};
		cmdConfig cmd;
		cmd.help();
	}

	std::vector<std::string> lines;
	std::istringstream in(oss.str());
	for (std::string line; std::getline(in, line);) {
		lines.push_back(line);
	}
	return lines;
}

/**
 * @brief Finds the first line equal to @p text at or after index @p from.
 *
 * @param[in] lines Help text lines.
 * @param[in] text  Line to look for.
 * @param[in] from  Index to start the search at.
 * @return Index of the matching line, or lines.size() if there is none.
 */
std::size_t findLine(const std::vector<std::string> &lines, const std::string &text, std::size_t from)
{
	for (std::size_t i = from; i < lines.size(); ++i) {
		if (lines[i] == text) {
			return i;
		}
	}
	return lines.size();
}

/**
 * @brief Tells whether @p line is an option line, i.e. an option name at the HEADING indent.
 *
 * @param[in] line Help text line.
 * @return true if the line has NAME_COLUMN spaces followed by '-'; false otherwise.
 */
bool isOptionLine(const std::string &line)
{
	return line.find_first_not_of(' ') == NAME_COLUMN && line[NAME_COLUMN] == '-';
}

/**
 * @brief Returns the option name of an option line, e.g. "--fanid" or "-t,--tile".
 *
 * @param[in] line Option line (see isOptionLine()).
 * @return Text from NAME_COLUMN up to the first space after it.
 */
std::string optionName(const std::string &line)
{
	return line.substr(NAME_COLUMN, line.find(' ', NAME_COLUMN) - NAME_COLUMN);
}

/**
 * @brief Returns the column where the description of an option line starts.
 *
 * @param[in] line Option line (see isOptionLine()).
 * @return Index of the first non-space character after the option name, or std::string::npos if the line has no
 *         description.
 */
std::size_t descriptionColumn(const std::string &line)
{
	const std::size_t nameEnd = line.find(' ', NAME_COLUMN);
	return nameEnd == std::string::npos ? std::string::npos : line.find_first_not_of(' ', nameEnd);
}

/**
 * @brief Finds the line for option @p name in the Options block.
 *
 * @param[in] lines Help text lines.
 * @param[in] name  Option name as printed, e.g. "--fanid".
 * @return The option line, or an empty string if the Options block has none for @p name.
 */
std::string findOptionLine(const std::vector<std::string> &lines, const std::string &name)
{
	for (std::size_t i = findLine(lines, "Options:", 0U); i < lines.size(); ++i) {
		if (isOptionLine(lines[i]) && optionName(lines[i]) == name) {
			return lines[i];
		}
	}
	return {};
}

/**
 * @brief Captures stderr while alive. The default logger sinks write ERR() to std::cerr, so the buffer of that stream
 *        is swapped for a string buffer, and restored afterwards.
 */
class StderrCapture
{
	std::ostringstream err;
	std::streambuf *savedErr;

public:
	/** @brief Install the default logger sinks and send std::cerr into this capture. */
	StderrCapture() : savedErr(std::cerr.rdbuf(err.rdbuf())) { Logger::instance().setSink(nullptr); }
	/** @brief Give std::cerr its own buffer back. */
	~StderrCapture() { std::cerr.rdbuf(savedErr); }
	StderrCapture(const StderrCapture &) = delete;
	StderrCapture &operator=(const StderrCapture &) = delete;
	StderrCapture(StderrCapture &&) = delete;
	StderrCapture &operator=(StderrCapture &&) = delete;

	/**
	 * @brief What was written to stderr so far.
	 * @return The captured stderr text.
	 */
	[[nodiscard]] std::string text() const { return err.str(); }
};

/**
 * @brief Captures stdout and stderr apart while alive. The default logger sinks write PRINT() to std::cout and ERR()
 *        to std::cerr, so the buffers of those two streams are swapped for string buffers, and restored afterwards.
 */
class StreamCapture
{
	std::ostringstream out;
	std::ostringstream err;
	std::streambuf *savedOut;
	std::streambuf *savedErr;

public:
	/** @brief Install the default logger sinks and send std::cout and std::cerr into this capture. */
	StreamCapture() : savedOut(std::cout.rdbuf(out.rdbuf())), savedErr(std::cerr.rdbuf(err.rdbuf()))
	{
		Logger::instance().setSink(nullptr);
	}
	/** @brief Give std::cout and std::cerr their own buffers back. */
	~StreamCapture()
	{
		std::cout.rdbuf(savedOut);
		std::cerr.rdbuf(savedErr);
	}
	StreamCapture(const StreamCapture &) = delete;
	StreamCapture &operator=(const StreamCapture &) = delete;
	StreamCapture(StreamCapture &&) = delete;
	StreamCapture &operator=(StreamCapture &&) = delete;

	/**
	 * @brief What was written to stdout so far.
	 * @return The captured stdout text.
	 */
	[[nodiscard]] std::string stdoutText() const { return out.str(); }

	/**
	 * @brief What was written to stderr so far.
	 * @return The captured stderr text.
	 */
	[[nodiscard]] std::string stderrText() const { return err.str(); }
};

/** @brief What one cmdConfig::setMemoryEcc() call returned, did and wrote. */
struct MemoryEccRun
{
	ze_result_t result;		/**< Return value of cmdConfig::setMemoryEcc() */
	uint32_t setStateCalls; /**< Number of zesDeviceSetEccState() calls it made */
	std::string out;		/**< What it wrote to stdout */
	std::string err;		/**< What it wrote to stderr */
};

/**
 * @brief Runs `config --memoryecc VALUE` on GPU 0, a device backed by the fake Sysman ECC functions.
 *
 * The output is captured only during the call, so doctest's own reports of later checks stay on the console.
 *
 * @param[in] value Value of --memoryecc, "0" or "1".
 * @return What cmdConfig::setMemoryEcc() returned, how often it set ECC, and what it wrote to stdout and stderr.
 */
MemoryEccRun runMemoryEcc(std::string value)
{
	cmdConfig::setConfigOption(configCmdType::MEMORYECC, std::move(value), true);
	cmdConfig cmd;
	device dev;
	devInfo d{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};
	const uint32_t callsBefore = fakeEcc().setStateCalls;
	const StreamCapture capture;
	const ze_result_t result = cmd.setMemoryEcc(&d);
	return {result, fakeEcc().setStateCalls - callsBefore, capture.stdoutText(), capture.stderrText()};
}

/** @brief Printed when ECC that cannot be changed is already in the requested state, enabled. */
constexpr std::string_view FIXED_ENABLED_KEPT =
	"Memory ECC is already enabled on GPU 0 (it cannot be changed on this device).\n";

/** @brief Printed when ECC that cannot be changed is already in the requested state, disabled. */
constexpr std::string_view FIXED_DISABLED_KEPT =
	"Memory ECC is already disabled on GPU 0 (it cannot be changed on this device).\n";

/** @brief Printed when ECC that cannot be changed is enabled and the request was to disable it. */
constexpr std::string_view FIXED_ENABLED_REFUSED = "[Error] Memory ECC configuration is not supported on GPU 0: "
												   "memory ECC is enabled and cannot be changed on this device.\n";

/** @brief Printed when ECC that cannot be changed is disabled and the request was to enable it. */
constexpr std::string_view FIXED_DISABLED_REFUSED = "[Error] Memory ECC configuration is not supported on GPU 0: "
													"memory ECC is disabled and cannot be changed on this device.\n";

/** @brief Printed when a device without ECC is asked to disable it. */
constexpr std::string_view NO_ECC_KEPT = "Memory ECC is already disabled on GPU 0 (ECC not supported).\n";

/**
 * @brief Printed when a memory ECC change is refused without a more specific reason: there is no ECC to enable, the
 *        state cannot be read or is unknown, ECC can be changed but the change failed, or another state is pending.
 */
constexpr std::string_view NOT_SUPPORTED = "[Error] Memory ECC configuration is not supported on GPU 0.\n";

/** @brief Printed when the ECC state cannot be read without root privileges. */
constexpr std::string_view NEEDS_ROOT =
	"[Error] Insufficient permissions to change memory ECC on GPU 0. Root privileges are required.\n";

/** @brief Printed when ECC that can be changed was set to be disabled. */
constexpr std::string_view CHANGED_TO_DISABLED =
	"Successfully disabled ECC memory setting on GPU 0 \n"
	"Please perform Warm reset of the card for the change to take effect.\n";

/**
 * @brief Runs `xpu-smi config OPTIONS...`. The parsed options are kept where the config setters read them.
 *
 * The driver in the argument struct is never initialized, so run() finds no device: it returns at the latest at the
 * device lookup. No setter runs and no GPU is touched.
 *
 * @param[in,out] cmd     Command to run.
 * @param[in]     options Arguments after "config", e.g. {"-d", "0", "--set-health-status", "ok"}.
 * @return What cmdConfig::run() returned.
 */
int runConfig(cmdConfig &cmd, const std::vector<std::string> &options)
{
	std::vector<std::string> storage{"xpu-smi", "config"};
	storage.insert(storage.end(), options.begin(), options.end());
	std::vector<char *> argv;
	argv.reserve(storage.size());
	for (std::string &arg : storage) {
		argv.push_back(arg.data());
	}
	arg_struct args{};
	args.argc = static_cast<int>(argv.size());
	args.argv = argv.data();
	return cmd.run(&args);
}

/**
 * @brief Counts how often @p needle occurs in @p text, without overlaps.
 *
 * @param[in] text   Text to search.
 * @param[in] needle Non-empty text to look for.
 * @return The number of occurrences.
 */
std::size_t countOf(const std::string &text, const std::string &needle)
{
	std::size_t count = 0U;
	for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
		++count;
	}
	return count;
}

} // namespace

TEST_SUITE("cmdConfig::help")
{
	// GSD-13196: option lines are padded by hand. "--pciedowngrade" had four spaces
	// too many, so its description started at column 34 instead of 30.
	TEST_CASE("Every option description starts in the description column")
	{
		const std::vector<std::string> lines = captureConfigHelpLines();
		const std::size_t optionsAt = findLine(lines, "Options:", 0U);
		REQUIRE(optionsAt < lines.size());

		std::size_t checked = 0U;
		for (std::size_t i = optionsAt + 1U; i < lines.size(); ++i) {
			if (!isOptionLine(lines[i])) {
				continue;
			}
			// A name too long for the field is followed by a single space.
			const std::size_t expected = std::max(DESC_COLUMN, NAME_COLUMN + optionName(lines[i]).size() + 1U);
			CHECK_MESSAGE(descriptionColumn(lines[i]) == expected, lines[i]);
			++checked;
		}
		// Guards against the option-line match silently finding nothing.
		CHECK(checked > 10U);
	}

	// GSD-13196: the "--fanid" option line was printed inside the Usage block.
	TEST_CASE("Usage block holds only usage lines and --fanid is listed under Options")
	{
		const std::vector<std::string> lines = captureConfigHelpLines();
		const std::size_t usageAt = findLine(lines, "Usage: " + progName + " config [Options]", 0U);
		REQUIRE(usageAt < lines.size());
		const std::size_t blankAt = findLine(lines, "", usageAt);
		REQUIRE(blankAt + 1U < lines.size());
		CHECK(lines[blankAt + 1U] == "Options:");

		const std::string usagePrefix = std::string(NAME_COLUMN, ' ') + progName + " config ";
		for (std::size_t i = usageAt + 1U; i < blankAt; ++i) {
			CHECK_MESSAGE(lines[i].starts_with(usagePrefix), lines[i]);
		}

		CHECK(findOptionLine(lines, "--fanid").ends_with("Fan target: -1 (all fans, default) or 0..N-1"));
	}

	// GSD-13196: the "--ignore-gpu-user-processes" sentence was split so that its
	// last word, "open.", was printed alone on the next line.
	TEST_CASE("No continuation line is a single word")
	{
		const std::vector<std::string> lines = captureConfigHelpLines();
		CHECK(findOptionLine(lines, "--ignore-gpu-user-processes").ends_with(" have the GPU open."));

		for (const std::string &line : lines) {
			const std::size_t textAt = line.find_first_not_of(' ');
			if (textAt != std::string::npos && textAt >= DESC_COLUMN) {
				CHECK_MESSAGE(line.find(' ', textAt) != std::string::npos, line);
			}
		}
	}

	// GSD-13963: "failed" was offered here, but the kernel driver rejects it, so setting it
	// always ended in ZE_RESULT_ERROR_UNKNOWN.
	TEST_CASE("--set-health-status offers only ok, warning and critical")
	{
		const std::vector<std::string> lines = captureConfigHelpLines();
		const std::string usage = std::string(NAME_COLUMN, ' ') + progName +
								  " config --device [deviceId] --set-health-status ok|warning|critical";
		CHECK_MESSAGE(findLine(lines, usage, 0U) < lines.size(), usage);
		const std::string option = findOptionLine(lines, "--set-health-status");
		CHECK_MESSAGE(option.ends_with(" Set device health status (ok|warning|critical)"), option);
	}
}

TEST_SUITE("parseHealthStatus")
{
	TEST_CASE("ok, warning and critical map to their health status in any letter case")
	{
		CHECK(parseHealthStatus("ok") == ZES_DEVICE_HEALTH_STATUS_EXT_OK);
		CHECK(parseHealthStatus("OK") == ZES_DEVICE_HEALTH_STATUS_EXT_OK);
		CHECK(parseHealthStatus("warning") == ZES_DEVICE_HEALTH_STATUS_EXT_WARNING);
		CHECK(parseHealthStatus("Warning") == ZES_DEVICE_HEALTH_STATUS_EXT_WARNING);
		CHECK(parseHealthStatus("critical") == ZES_DEVICE_HEALTH_STATUS_EXT_CRITICAL);
		CHECK(parseHealthStatus("CRITICAL") == ZES_DEVICE_HEALTH_STATUS_EXT_CRITICAL);
	}

	// GSD-13963: the kernel driver accepts only ok, warning and critical, so "failed" must be
	// refused before it reaches the driver.
	TEST_CASE("failed is rejected in any letter case")
	{
		CHECK_FALSE(parseHealthStatus("failed").has_value());
		CHECK_FALSE(parseHealthStatus("Failed").has_value());
		CHECK_FALSE(parseHealthStatus("FAILED").has_value());
	}

	TEST_CASE("empty, partial and padded values are rejected")
	{
		CHECK_FALSE(parseHealthStatus("").has_value());
		CHECK_FALSE(parseHealthStatus("o").has_value());
		CHECK_FALSE(parseHealthStatus("fail").has_value());
		CHECK_FALSE(parseHealthStatus("okay").has_value());
		CHECK_FALSE(parseHealthStatus(" ok").has_value());
		CHECK_FALSE(parseHealthStatus("critical\n").has_value());
	}
}

// GSD-13963: "failed" was passed on to the driver, which rejects it, and a bad value failed only after the other
// settings of the same command had been applied. These tests have no device, so returning before the device lookup
// also means returning before any setting is applied.
TEST_SUITE("cmdConfig::run --set-health-status")
{
	TEST_CASE("a value the driver does not take is rejected before any device is looked up")
	{
		for (const std::string value : {"failed", "FAILED", "foo"}) {
			CAPTURE(value);
			cmdConfig cmd;
			const StderrCapture capture;
			CHECK(runConfig(cmd, {"-d", "0", "--set-health-status", value}) ==
				  static_cast<int>(ZE_RESULT_ERROR_INVALID_ARGUMENT));
			CHECK_MESSAGE(countOf(capture.text(), "[Error] Invalid health status '" + value +
													  "'. Valid values are: ok, warning, critical.\n") == 1U,
						  capture.text());
			CHECK_MESSAGE(capture.text().find("not found") == std::string::npos, capture.text());
		}
	}

	TEST_CASE("with several devices and another setting, a bad value gives one error and stops the command")
	{
		cmdConfig cmd;
		const StderrCapture capture;
		CHECK(runConfig(cmd, {"-d", "0,1,2", "--frequencyrange", "1000,1500", "--set-health-status", "foo"}) ==
			  static_cast<int>(ZE_RESULT_ERROR_INVALID_ARGUMENT));
		CHECK_MESSAGE(countOf(capture.text(), "Invalid health status") == 1U, capture.text());
		CHECK_MESSAGE(capture.text().find("not found") == std::string::npos, capture.text());
	}
}

// The device below is default-constructed, so it has no Sysman device handle (zesDevice is null):
// device::setDeviceHealth() then returns ZE_RESULT_ERROR_UNINITIALIZED without calling Level Zero. Getting that
// result shows a value was passed on.
TEST_SUITE("cmdConfig::setHealthStatus")
{
	// run() stores the value before it checks it, so the setter's own check can still be reached.
	TEST_CASE("failed is refused before it is passed on to the device")
	{
		for (const std::string value : {"failed", "FAILED"}) {
			CAPTURE(value);
			cmdConfig cmd;
			device dev;
			devInfo d{0, &dev, nullptr, nullptr};
			{
				const StderrCapture runCapture;
				REQUIRE_MESSAGE(runConfig(cmd, {"-d", "0", "--set-health-status", value}) ==
									static_cast<int>(ZE_RESULT_ERROR_INVALID_ARGUMENT),
								runCapture.text());
			}
			const StderrCapture capture;
			CHECK(cmd.setHealthStatus(&d) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
			CHECK_MESSAGE(countOf(capture.text(), "[Error] Invalid health status '" + value +
													  "'. Valid values are: ok, warning, critical.\n") == 1U,
						  capture.text());
		}
	}

	TEST_CASE("ok, warning and critical are passed on to the device")
	{
		for (const std::string value : {"ok", "WARNING", "critical"}) {
			CAPTURE(value);
			cmdConfig cmd;
			device dev;
			devInfo d{0, &dev, nullptr, nullptr};
			const StderrCapture capture;
			// run() must have accepted the value and stopped at the device lookup, not failed on the arguments.
			REQUIRE_MESSAGE(runConfig(cmd, {"-d", "0", "--set-health-status", value}) ==
								static_cast<int>(ZE_RESULT_ERROR_INVALID_ARGUMENT),
							capture.text());
			REQUIRE_MESSAGE(capture.text().find("Device handle not found for device ID '0'") != std::string::npos,
							capture.text());
			CHECK(cmd.setHealthStatus(&d) == ZE_RESULT_ERROR_UNINITIALIZED);
			CHECK_MESSAGE(capture.text().find("Invalid health status") == std::string::npos, capture.text());
		}
	}
}

TEST_SUITE("reportHealthStatusFailure")
{
	// Sysman answers ZE_RESULT_ERROR_NOT_AVAILABLE when the kernel driver has no gpu_health file for the device.
	TEST_CASE("a device without the GPU health indicator is reported as not supported")
	{
		const StderrCapture capture;
		reportHealthStatusFailure(3U, ZE_RESULT_ERROR_NOT_AVAILABLE);
		CHECK(capture.text() == "[Error] Setting health status is not supported on GPU 3: the device or its kernel "
								"driver has no GPU health indicator.\n");
	}

	TEST_CASE("an unknown error points at the device and its firmware and keeps the result code")
	{
		const StderrCapture capture;
		reportHealthStatusFailure(3U, ZE_RESULT_ERROR_UNKNOWN);
		CHECK_MESSAGE(capture.text().starts_with("[Error] Setting health status failed on GPU 3: the driver reported "
												 "an unknown error. The device or its firmware may not support it;"),
					  capture.text());
		CHECK_MESSAGE(capture.text().ends_with(" 0x7FFFFFFE (ZE_RESULT_ERROR_UNKNOWN)\n"), capture.text());
	}

	TEST_CASE("a loader or GPU driver without the API is told to update")
	{
		const StderrCapture capture;
		reportHealthStatusFailure(3U, ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK(capture.text() == "[Error] Setting health status is not supported on GPU 3 by the installed Level Zero "
								"loader or GPU driver. Update them or use a supported device.\n");
	}

	TEST_CASE("messages carry no second Error prefix")
	{
		for (const ze_result_t result :
			 {ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS, ZE_RESULT_ERROR_DEVICE_IN_LOW_POWER_STATE}) {
			CAPTURE(result);
			const StderrCapture capture;
			reportHealthStatusFailure(3U, result);
			CHECK_MESSAGE(capture.text().starts_with("[Error] "), capture.text());
			CHECK_MESSAGE(capture.text().find("Error: ") == std::string::npos, capture.text());
			CHECK_MESSAGE(countOf(capture.text(), "\n") == 1U, capture.text());
		}
	}
}

TEST_SUITE("cmdConfig::power")
{
	TEST_CASE("setPowerLimit applies sustained limit via standard zesPowerSetLimitsExt")
	{
		resetFakePowerState();
		zes_power_limit_ext_desc_t sustainedDesc{};
		sustainedDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		sustainedDesc.level = ZES_POWER_LEVEL_SUSTAINED;
		sustainedDesc.limit = 660000;
		sustainedDesc.limitValueLocked = false;
		fakeStandardLimits = {sustainedDesc};

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};

		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "500", true);
		cmdConfig cmd;
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_SUCCESS);
		CHECK(setLimitsExtCalls == 1U);
		CHECK(lastSetStandardLevel == ZES_POWER_LEVEL_SUSTAINED);
		CHECK(lastSetStandardLimitMw == 500000);
	}

	TEST_CASE("setPowerLimit auto-selects burst or peak level and honors explicit --powertype")
	{
		resetFakePowerState();
		zes_power_limit_ext_desc_t burstDesc{};
		burstDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		burstDesc.level = ZES_POWER_LEVEL_BURST;
		burstDesc.limit = 600000;
		burstDesc.limitValueLocked = false;

		zes_power_limit_ext_desc_t peakDesc{};
		peakDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		peakDesc.level = ZES_POWER_LEVEL_PEAK;
		peakDesc.limit = 700000;
		peakDesc.limitValueLocked = false;

		fakeStandardLimits = {burstDesc, peakDesc};

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};

		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "480", true);
		cmdConfig cmd;
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_SUCCESS);
		CHECK(setLimitsExtCalls == 1U);
		CHECK(lastSetStandardLevel == ZES_POWER_LEVEL_BURST);
		CHECK(lastSetStandardLimitMw == 480000);

		cmdConfig::setConfigOption(configCmdType::POWERTYPE, "peak", true);
		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "520", true);
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_SUCCESS);
		CHECK(setLimitsExtCalls == 2U);
		CHECK(lastSetStandardLevel == ZES_POWER_LEVEL_PEAK);
		CHECK(lastSetStandardLimitMw == 520000);
	}

	TEST_CASE("setPowerLimit rejects a limit below the reported minimum without invoking setter")
	{
		resetFakePowerState();
		// CRI: Sysman reports half the 375 W default as the minimum, and the KMD would store anything.
		fakeStandardMaxLimitMw = 375000;
		fakeStandardMinLimitMw = 187500;
		zes_power_limit_ext_desc_t burstDesc{};
		burstDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		burstDesc.level = ZES_POWER_LEVEL_BURST;
		burstDesc.limit = 375000;
		fakeStandardLimits = {burstDesc};

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};
		cmdConfig cmd;

		for (const std::string below : {"10", "187"}) {
			CAPTURE(below);
			cmdConfig::setConfigOption(configCmdType::POWERLIMIT, below, true);
			const StderrCapture capture;
			CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
			CHECK_MESSAGE(capture.text().find("below the minimum of 187.5 W") != std::string::npos, capture.text());
		}
		CHECK(setLimitsExtCalls == 0U);
		CHECK(fakeStandardLimits.front().limit == 375000);

		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "188", true);
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_SUCCESS);
		CHECK(setLimitsExtCalls == 1U);
		CHECK(lastSetStandardLimitMw == 188000);
	}

	TEST_CASE("setPowerLimit refuses a limit too large for Sysman instead of wrapping it")
	{
		resetFakePowerState();
		fakeStandardMaxLimitMw = 375000;
		fakeStandardMinLimitMw = 187500;
		zes_power_limit_ext_desc_t burstDesc{};
		burstDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		burstDesc.level = ZES_POWER_LEVEL_BURST;
		burstDesc.limit = 375000;
		fakeStandardLimits = {burstDesc};

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};
		cmdConfig cmd;

		// 4295155 W x 1000 wrapped in uint32_t to 187704 mW, above the minimum, and was written.
		for (const std::string tooLarge : {"4295155", "2147484", "2147483647"}) {
			CAPTURE(tooLarge);
			cmdConfig::setConfigOption(configCmdType::POWERLIMIT, tooLarge, true);
			const StderrCapture capture;
			CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
			CHECK_MESSAGE(capture.text().find("at most 2147483 W") != std::string::npos, capture.text());
		}
		CHECK(setLimitsExtCalls == 0U);
		CHECK(fakeStandardLimits.front().limit == 375000);

		// The largest request Sysman can take is passed on; the driver clamps it to the maximum.
		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "2147483", true);
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_SUCCESS);
		CHECK(lastSetStandardLimitMw == 2147483000);
	}

	TEST_CASE("setPowerLimit rejects invalid --powertype without invoking setter")
	{
		resetFakePowerState();
		zes_power_limit_ext_desc_t sustainedDesc{};
		sustainedDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		sustainedDesc.level = ZES_POWER_LEVEL_SUSTAINED;
		sustainedDesc.limit = 660000;
		fakeStandardLimits = {sustainedDesc};

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};

		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "500", true);
		cmdConfig::setConfigOption(configCmdType::POWERTYPE, "invalid_type", true);
		cmdConfig cmd;
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
		CHECK(setLimitsExtCalls == 0U);
	}

	TEST_CASE("setPowerLimit returns UNSUPPORTED_FEATURE when no power domains are available")
	{
		resetFakePowerState();
		fakeStandardLimits.clear();

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};

		cmdConfig::setConfigOption(configCmdType::POWERLIMIT, "450", true);
		cmdConfig cmd;
		CHECK(cmd.setPowerLimit(&info) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK(setLimitsExtCalls == 0U);
	}

	TEST_CASE("buildDeviceConfigJson reports standard domain limits and valid power range")
	{
		resetFakePowerState();
		zes_power_limit_ext_desc_t sustainedDesc{};
		sustainedDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		sustainedDesc.level = ZES_POWER_LEVEL_SUSTAINED;
		sustainedDesc.limit = 610000;

		zes_power_limit_ext_desc_t burstDesc{};
		burstDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		burstDesc.level = ZES_POWER_LEVEL_BURST;
		burstDesc.limit = 620000;

		zes_power_limit_ext_desc_t peakDesc{};
		peakDesc.stype = ZES_STRUCTURE_TYPE_POWER_LIMIT_EXT_DESC;
		peakDesc.level = ZES_POWER_LEVEL_PEAK;
		peakDesc.limit = 700000;

		fakeStandardLimits = {sustainedDesc, burstDesc, peakDesc};
		fakeStandardMaxLimitMw = 660000;

		device dev;
		REQUIRE(dev.getPower()->init(fakeHandle<zes_device_handle_t>(1), &dev) == ZE_RESULT_SUCCESS);
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};

		const auto jsonStd = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
		CHECK(jsonStd.at("pl_card_sustain") == 610);
		CHECK(jsonStd.at("pl_card_burst") == 620);
		CHECK(jsonStd.at("pl_card_peak") == 700);
		CHECK(jsonStd.at("power_valid_range") == "1 to 660");

		fakeStandardLimits.clear();
		const auto jsonEmpty = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
		CHECK(jsonEmpty.at("pl_card_sustain") == 0);
		CHECK(jsonEmpty.at("pl_card_burst") == 0);
		CHECK(jsonEmpty.at("pl_card_peak") == 0);
		CHECK(jsonEmpty.at("power_valid_range") == "1 to 660");

		// A fractional minimum rounds up: the CLI only takes whole watts.
		fakeStandardMaxLimitMw = 375000;
		fakeStandardMinLimitMw = 187500;
		const auto jsonMin = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
		CHECK(jsonMin.at("power_valid_range") == "188 to 375");
	}
}

/**
 * @brief Mock: IGSC device iterator creation. With the next two it keeps IGSC off the host: giving a test device its
 *        PCI address makes pci::initFromAddress() look for the device's MEI path among the MEI devices IGSC lists.
 *
 * @param [out] iter The fake iterator
 * @return int Always IGSC_SUCCESS
 */
extern "C" int __wrap_igsc_device_iterator_create(igsc_device_iterator **iter)
{
	*iter = fakeHandle<igsc_device_iterator *>(3);
	return IGSC_SUCCESS;
}

/**
 * @brief Mock: IGSC device iteration on a host without MEI devices
 *
 * @return int Always IGSC_ERROR_DEVICE_NOT_FOUND
 */
extern "C" int __wrap_igsc_device_iterator_next(igsc_device_iterator *, igsc_device_info *)
{
	return IGSC_ERROR_DEVICE_NOT_FOUND;
}

/** @brief Mock: IGSC device iterator release, nothing to release */
extern "C" void __wrap_igsc_device_iterator_destroy(igsc_device_iterator *) {}

namespace {

/** @brief Above the largest pid_max Linux allows, so no process has this ID. */
constexpr uint32_t NO_SUCH_PID = 4194305U;

/** @brief PCI address of the GPU that TestGpu sets up. */
constexpr zes_pci_address_t TEST_GPU_ADDRESS{.domain = 0U, .bus = 7U, .device = 0U, .function = 0U};

/** @brief TEST_GPU_ADDRESS as the BDF that the device reports, which the messages and the lookups get. */
constexpr std::string_view TEST_GPU_BDF = "0000:07:00.0";

/**
 * @brief GPU 3 at TEST_GPU_ADDRESS, without Level Zero handles: its index and its BDF are all that
 *        cmdConfig::checkColdResetPreconditions() reads of a device.
 */
struct TestGpu
{
	device dev;								  ///< Knows nothing but its PCI address
	devInfo info{3U, &dev, nullptr, nullptr}; ///< What cmdConfig::checkColdResetPreconditions() takes

	/**
	 * @brief Gives the device its PCI address.
	 *
	 * pci::initFromAddress() also looks for the device's MEI path, which the wrapped IGSC device iterator leaves
	 * empty.
	 */
	TestGpu() { dev.getPCI()->initFromAddress(TEST_GPU_ADDRESS); }
};

/** @brief What the fake lookups of cmdConfig::checkColdResetPreconditions() return, and how often each was called. */
struct FakeSystemState
{
	SlotPowerInfo slot;				 ///< What the slot lookup returns
	std::vector<uint32_t> processes; ///< What the process lookup returns
	std::vector<std::string> peers;	 ///< What the slot peer lookup returns
	std::size_t slotLookups = 0;	 ///< Calls of the slot lookup
	std::size_t processLookups = 0;	 ///< Calls of the process lookup
	std::size_t peerLookups = 0;	 ///< Calls of the slot peer lookup
};

/**
 * @brief The state the fake lookups read.
 *
 * @return The one FakeSystemState of this test program.
 */
FakeSystemState &fakeSystem()
{
	static FakeSystemState state;
	return state;
}

/**
 * @brief Sets the two overrides of --coldreset the way their command line options do.
 *
 * @param[in] ignoreGpuUserProcesses Whether --ignore-gpu-user-processes is given.
 * @param[in] forceResetGpus         Whether --force-reset-gpus is given.
 */
void setOverrides(bool ignoreGpuUserProcesses, bool forceResetGpus)
{
	cmdConfig::setConfigOption(configCmdType::IGNORE_GPU_USER_PROCESSES, "", ignoreGpuUserProcesses);
	cmdConfig::setConfigOption(configCmdType::FORCE_RESET_GPUS, "", forceResetGpus);
}

/**
 * @brief Starts a test on a system whose GPU slot is in the given state, with no processes, no other devices and no
 *        override given.
 *
 * @param[in] support         Verdict of the slot lookup.
 * @param[in] powerController Slot Capabilities: Power Controller Present.
 * @param[in] hotPlugCapable  Slot Capabilities: Hot-Plug Capable.
 * @return fakeSystem(), for the test to add processes and devices to.
 */
FakeSystemState &resetFakeSystem(SlotPowerSupport support, bool powerController, bool hotPlugCapable)
{
	setOverrides(false, false);
	FakeSystemState &state = fakeSystem();
	state = FakeSystemState{};
	state.slot.rootPortBdf = "0000:00:1b.4";
	state.slot.physicalSlot = 24U;
	state.slot.support = support;
	state.slot.powerController = powerController;
	state.slot.hotPlugCapable = hotPlugCapable;
	return state;
}

/**
 * @brief Fake ColdResetLookups::slotPower.
 *
 * @param[in] gpuBdf The BDF looked up, which must be the test GPU's.
 * @return fakeSystem().slot
 */
SlotPowerInfo fakeSlotPower(const std::string &gpuBdf)
{
	CHECK(gpuBdf == TEST_GPU_BDF);
	++fakeSystem().slotLookups;
	return fakeSystem().slot;
}

/**
 * @brief Fake ColdResetLookups::gpuProcesses.
 *
 * @param[in] gpuBdf The BDF looked up, which must be the test GPU's.
 * @return fakeSystem().processes
 */
std::vector<uint32_t> fakeGpuProcesses(const std::string &gpuBdf)
{
	CHECK(gpuBdf == TEST_GPU_BDF);
	++fakeSystem().processLookups;
	return fakeSystem().processes;
}

/**
 * @brief Fake ColdResetLookups::slotPeers.
 *
 * @param[in] gpuBdf The BDF looked up, which must be the test GPU's.
 * @return fakeSystem().peers
 */
std::vector<std::string> fakeSlotPeers(const std::string &gpuBdf)
{
	CHECK(gpuBdf == TEST_GPU_BDF);
	++fakeSystem().peerLookups;
	return fakeSystem().peers;
}

/** @brief Lookups that read fakeSystem(). */
constexpr ColdResetLookups FAKE_LOOKUPS{
	.slotPower = fakeSlotPower,
	.gpuProcesses = fakeGpuProcesses,
	.slotPeers = fakeSlotPeers,
};

/**
 * @brief Checks that the slot verdict in fakeSystem() stops the cold reset with @p expected and prints exactly
 *        @p message, whatever the overrides, without looking up processes or devices.
 *
 * Gives fakeSystem() a process using the GPU and another device on its slot, so that only the slot verdict can stop
 * the reset, and counts its lookups from zero for each combination of overrides. Leaves no override set.
 *
 * @param[in] expected The result cmdConfig::checkColdResetPreconditions() must return.
 * @param[in] message  The only text it may print.
 */
void checkStopsFirst(ze_result_t expected, const std::string &message)
{
	TestGpu gpu;
	FakeSystemState &fake = fakeSystem();
	fake.processes = {NO_SUCH_PID};
	fake.peers = {"0000:08:00.0"};
	for (const bool ignoreProcesses : {false, true}) {
		for (const bool force : {false, true}) {
			CAPTURE(ignoreProcesses);
			CAPTURE(force);
			setOverrides(ignoreProcesses, force);
			fake.processLookups = 0U;
			fake.peerLookups = 0U;
			const StderrCapture capture;
			CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == expected);
			CHECK(capture.text() == message);
			CHECK(fake.processLookups == 0U);
			CHECK(fake.peerLookups == 0U);
		}
	}
	setOverrides(false, false);
}

} // namespace

TEST_SUITE("cmdConfig::checkColdResetPreconditions")
{
	TEST_CASE("processes using the GPU stop the cold reset unless they are ignored")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		fake.processes = {NO_SUCH_PID};
		fake.peers = {"0000:08:00.0"};
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_ERROR_HANDLE_OBJECT_IN_USE);
		CHECK(capture.text() ==
			  "[Error] Cold reset aborted: 1 process(es) are currently using GPU 3 (0000:07:00.0):\n"
			  "[Error]   PID 4194305 (<unknown>)\n"
			  "[Error] Terminate these processes and re-run, or pass --ignore-gpu-user-processes to\nproceed.\n");
		CHECK(fake.peerLookups == 0U);
	}

	TEST_CASE("other devices on the GPU's slot stop the cold reset unless it is forced")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		fake.processes = {NO_SUCH_PID};
		fake.peers = {"0000:08:00.0"};
		setOverrides(true, false);
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_ERROR_NOT_AVAILABLE);
		CHECK(capture.text() ==
			  "[Error] Cold reset aborted: 1 other PCI device(s) share the PCIe slot with GPU 3 (0000:07:00.0)\n"
			  "and would be reset by this operation:\n"
			  "[Error]   0000:08:00.0\n"
			  "[Error] Pass --force-reset-gpus to proceed and reset all listed devices.\n");
		CHECK(fake.processLookups == 0U);
	}

	TEST_CASE("with both overrides, a slot that can be power-cycled is reset without looking up processes or devices")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		fake.processes = {NO_SUCH_PID};
		fake.peers = {"0000:08:00.0"};
		setOverrides(true, true);
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_SUCCESS);
		CHECK(capture.text().empty());
		CHECK(fake.slotLookups == 1U);
		CHECK(fake.processLookups == 0U);
		CHECK(fake.peerLookups == 0U);
	}

	TEST_CASE("a slot that can be power-cycled is reset when no process uses the GPU and no device shares its slot")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_SUCCESS);
		CHECK(capture.text().empty());
		CHECK(fake.slotLookups == 1U);
		CHECK(fake.processLookups == 1U);
		CHECK(fake.peerLookups == 1U);
	}

	TEST_CASE("with no process on the GPU, another device on its slot still stops the cold reset")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		fake.peers = {"0000:08:00.0"};
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_ERROR_NOT_AVAILABLE);
		CHECK_MESSAGE(
			capture.text().starts_with("[Error] Cold reset aborted: 1 other PCI device(s) share the PCIe slot "),
			capture.text());
		CHECK(fake.processLookups == 1U);
		CHECK(fake.peerLookups == 1U);
	}

	TEST_CASE("forcing the reset of the other devices on the slot does not ignore the processes using the GPU")
	{
		TestGpu gpu;
		FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::Supported, true, true);
		fake.processes = {NO_SUCH_PID};
		fake.peers = {"0000:08:00.0"};
		setOverrides(false, true);
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_ERROR_HANDLE_OBJECT_IN_USE);
		CHECK_MESSAGE(
			capture.text().starts_with("[Error] Cold reset aborted: 1 process(es) are currently using GPU 3 "),
			capture.text());
		CHECK(fake.processLookups == 1U);
		CHECK(fake.peerLookups == 0U);
	}

	// XPUM-1688: on a root port without slot power control, --coldreset listed the card's own functions and told the
	// user to pass --force-reset-gpus, which then failed with "not supported".
	TEST_CASE("a slot without power control is not supported, before processes and devices are looked up")
	{
		TestGpu gpu;
		for (const bool ignoreProcesses : {false, true}) {
			for (const bool force : {false, true}) {
				CAPTURE(ignoreProcesses);
				CAPTURE(force);
				FakeSystemState &fake = resetFakeSystem(SlotPowerSupport::NoPowerController, false, false);
				fake.processes = {NO_SUCH_PID};
				fake.peers = {"0000:08:00.0"};
				setOverrides(ignoreProcesses, force);
				const StderrCapture capture;
				CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) ==
					  ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
				CHECK(capture.text() == "[Error] Cold reset is not supported on GPU 3 (0000:07:00.0): PCIe root port "
										"0000:00:1b.4 cannot power-cycle its slot (SltCap PwrCtrl- HotPlug-).\n");
				CHECK(fake.slotLookups == 1U);
				CHECK(fake.processLookups == 0U);
				CHECK(fake.peerLookups == 0U);
			}
		}
	}

	TEST_CASE("the message names the slot capability the root port lacks")
	{
		TestGpu gpu;
		resetFakeSystem(SlotPowerSupport::NoPowerController, true, false);
		{
			const StderrCapture capture;
			CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) ==
				  ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK_MESSAGE(capture.text().ends_with("(SltCap PwrCtrl+ HotPlug-).\n"), capture.text());
		}
		resetFakeSystem(SlotPowerSupport::NoPowerController, false, true);
		const StderrCapture capture;
		CHECK(cmdConfig::checkColdResetPreconditions(&gpu.info, FAKE_LOOKUPS) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK_MESSAGE(capture.text().ends_with("(SltCap PwrCtrl- HotPlug+).\n"), capture.text());
	}

	TEST_CASE("a slot that xpu-smi has no power control for is not supported either")
	{
		// The root port has a power controller and supports hot-plug, but the kernel offers no power control.
		resetFakeSystem(SlotPowerSupport::NoSlotControl, true, true).slot.powerControl = "/sys/bus/pci/slots/24/power";
		checkStopsFirst(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE,
						"[Error] Cold reset is not supported on GPU 3 (0000:07:00.0): the slot of PCIe root port "
						"0000:00:1b.4 has no power control at /sys/bus/pci/slots/24/power.\n");

		// What the Windows OS layer reports: nothing was looked for.
		resetFakeSystem(SlotPowerSupport::NoSlotControl, false, false).slot.rootPortBdf.clear();
		checkStopsFirst(ZE_RESULT_ERROR_UNSUPPORTED_FEATURE,
						"[Error] Cold reset is not supported on GPU 3 (0000:07:00.0): xpu-smi has no power control for "
						"its PCIe slot on this system.\n");
	}

	TEST_CASE("slot capabilities that cannot be read stop the cold reset as an unknown error")
	{
		// Without root privileges, the root port's config space reads end before its PCI Express capability.
		resetFakeSystem(SlotPowerSupport::Unknown, false, false);
		checkStopsFirst(
			ZE_RESULT_ERROR_UNKNOWN,
			"[Error] Cold reset aborted: could not read the slot capabilities of PCIe root port "
			"0000:00:1b.4 above GPU 3 (0000:07:00.0); reading them needs root privileges (CAP_SYS_ADMIN).\n");

		resetFakeSystem(SlotPowerSupport::Unknown, false, false).slot.rootPortBdf.clear();
		checkStopsFirst(ZE_RESULT_ERROR_UNKNOWN,
						"[Error] Cold reset aborted: could not find the PCIe root port above GPU 3 (0000:07:00.0).\n");
	}
}

// GSD-14344: a device can keep ECC always on. Sysman then says ECC is available but not configurable, reports no
// pending state, and refuses any change as unsupported. Disabling ECC was reported as already done, enabling it
// failed, and config showed a pending state as if ECC could be changed.
TEST_SUITE("cmdConfig::setMemoryEcc")
{
	TEST_CASE("disabling ECC that is always on fails instead of being reported as done")
	{
		// Sysman reports no pending state, or the current state as pending.
		for (const zes_device_ecc_state_t pending : {ZES_DEVICE_ECC_STATE_UNAVAILABLE, ZES_DEVICE_ECC_STATE_ENABLED}) {
			CAPTURE(pending);
			fakeAlwaysOnEcc();
			fakeEcc().pendingState = pending;
			const MemoryEccRun run = runMemoryEcc("0");
			CHECK(run.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK(run.err == FIXED_ENABLED_REFUSED);
			CHECK_MESSAGE(run.out.empty(), run.out);
			CHECK(run.setStateCalls == 0U);
		}
	}

	TEST_CASE("enabling ECC that is always on reports it as already enabled")
	{
		for (const zes_device_ecc_state_t pending : {ZES_DEVICE_ECC_STATE_UNAVAILABLE, ZES_DEVICE_ECC_STATE_ENABLED}) {
			CAPTURE(pending);
			fakeAlwaysOnEcc();
			fakeEcc().pendingState = pending;
			const MemoryEccRun run = runMemoryEcc("1");
			CHECK(run.result == ZE_RESULT_SUCCESS);
			CHECK(run.out == FIXED_ENABLED_KEPT);
			CHECK_MESSAGE(run.err.empty(), run.err);
			CHECK(run.setStateCalls == 0U);
			CHECK(fakeEcc().stateStype == ZES_STRUCTURE_TYPE_DEVICE_ECC_PROPERTIES);
		}
	}

	TEST_CASE("ECC that is always off: disabling reports it as already disabled, enabling fails")
	{
		for (const zes_device_ecc_state_t pending : {ZES_DEVICE_ECC_STATE_UNAVAILABLE, ZES_DEVICE_ECC_STATE_DISABLED}) {
			CAPTURE(pending);
			fakeAlwaysOnEcc();
			fakeEcc().currentState = ZES_DEVICE_ECC_STATE_DISABLED;
			fakeEcc().pendingState = pending;
			const MemoryEccRun disable = runMemoryEcc("0");
			CHECK(disable.result == ZE_RESULT_SUCCESS);
			CHECK(disable.out == FIXED_DISABLED_KEPT);
			CHECK_MESSAGE(disable.err.empty(), disable.err);
			const MemoryEccRun enable = runMemoryEcc("1");
			CHECK(enable.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK(enable.err == FIXED_DISABLED_REFUSED);
			CHECK_MESSAGE(enable.out.empty(), enable.out);
			CHECK(disable.setStateCalls + enable.setStateCalls == 0U);
		}
	}

	TEST_CASE("a device without ECC still takes disabling as done and refuses enabling")
	{
		// Sysman either says ECC is not available or does not implement the query.
		for (const ze_result_t probeResult : {ZE_RESULT_SUCCESS, ZE_RESULT_ERROR_UNSUPPORTED_FEATURE}) {
			CAPTURE(probeResult);
			resetFakeEccState();
			fakeEcc().availableResult = probeResult;
			fakeEcc().available = false;
			fakeEcc().configurableResult = probeResult;
			fakeEcc().configurable = false;
			const MemoryEccRun disable = runMemoryEcc("0");
			CHECK(disable.result == ZE_RESULT_SUCCESS);
			CHECK(disable.out == NO_ECC_KEPT);
			CHECK_MESSAGE(disable.err.empty(), disable.err);
			const MemoryEccRun enable = runMemoryEcc("1");
			CHECK(enable.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK(enable.err == NOT_SUPPORTED);
			CHECK_MESSAGE(enable.out.empty(), enable.out);
			CHECK(disable.setStateCalls + enable.setStateCalls == 0U);
		}
	}

	TEST_CASE("without root privileges a change is refused instead of reported as done")
	{
		for (const std::string value : {"0", "1"}) {
			CAPTURE(value);
			resetFakeEccState();
			fakeEcc().availableResult = ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
			fakeEcc().configurableResult = ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS;
			const MemoryEccRun run = runMemoryEcc(value);
			CHECK(run.result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS);
			// Only the lines of the HAL's two failed checks come before it.
			CHECK_MESSAGE(run.err.ends_with(NEEDS_ROOT), run.err);
			CHECK_MESSAGE(countOf(run.err, "\n") == 3U, run.err);
			CHECK_MESSAGE(run.out.empty(), run.out);
			CHECK(run.setStateCalls == 0U);
		}
	}

	TEST_CASE("an ECC state that cannot be read is not taken as the requested state")
	{
		// Sysman fills in the states even when it fails to read them. An unsupported read on a device that has ECC
		// does not mean the device has no ECC.
		for (const ze_result_t readResult : {ZE_RESULT_ERROR_UNKNOWN, ZE_RESULT_ERROR_UNSUPPORTED_FEATURE}) {
			for (const std::string value : {"0", "1"}) {
				CAPTURE(readResult);
				CAPTURE(value);
				fakeAlwaysOnEcc();
				fakeEcc().stateResult = readResult;
				fakeEcc().currentState = value == "1" ? ZES_DEVICE_ECC_STATE_ENABLED : ZES_DEVICE_ECC_STATE_DISABLED;
				const MemoryEccRun run = runMemoryEcc(value);
				CHECK(run.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
				// Only the line of the HAL's failed read comes before it.
				CHECK_MESSAGE(run.err.ends_with(NOT_SUPPORTED), run.err);
				CHECK_MESSAGE(countOf(run.err, "\n") == 2U, run.err);
				CHECK_MESSAGE(run.out.empty(), run.out);
			}
		}
	}

	TEST_CASE("a change that fails on ECC that can be changed is not reported as done")
	{
		// Sysman also answers unsupported when the change itself fails.
		for (const std::string value : {"0", "1"}) {
			CAPTURE(value);
			resetFakeEccState();
			fakeEcc().setStateResult = ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
			const MemoryEccRun run = runMemoryEcc(value);
			CHECK(run.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK(run.setStateCalls == 1U);
			// Only the line of the HAL's failed change comes before it.
			CHECK_MESSAGE(run.err.ends_with(NOT_SUPPORTED), run.err);
			CHECK_MESSAGE(countOf(run.err, "\n") == 2U, run.err);
			CHECK_MESSAGE(run.out.empty(), run.out);
		}
	}

	TEST_CASE("ECC with another state pending is not reported as already in the requested state")
	{
		// The configurability check fails, so the change is refused, while an earlier change to disabled is pending.
		for (const std::string value : {"0", "1"}) {
			CAPTURE(value);
			resetFakeEccState();
			fakeEcc().configurableResult = ZE_RESULT_ERROR_UNKNOWN;
			fakeEcc().pendingState = ZES_DEVICE_ECC_STATE_DISABLED;
			const MemoryEccRun run = runMemoryEcc(value);
			CHECK(run.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
			CHECK(run.setStateCalls == 0U);
			// Only the line of the HAL's failed check comes before it.
			CHECK_MESSAGE(run.err.ends_with(NOT_SUPPORTED), run.err);
			CHECK_MESSAGE(countOf(run.err, "\n") == 2U, run.err);
			CHECK_MESSAGE(run.out.empty(), run.out);
		}
	}

	TEST_CASE("an ECC state reported as unavailable is not taken as disabled")
	{
		fakeAlwaysOnEcc();
		fakeEcc().currentState = ZES_DEVICE_ECC_STATE_UNAVAILABLE;
		const MemoryEccRun run = runMemoryEcc("0");
		CHECK(run.result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK(run.err == NOT_SUPPORTED);
		CHECK_MESSAGE(run.out.empty(), run.out);
	}

	TEST_CASE("a device that lets ECC be changed still gets the change")
	{
		resetFakeEccState();
		const MemoryEccRun run = runMemoryEcc("0");
		CHECK(run.result == ZE_RESULT_SUCCESS);
		CHECK(run.setStateCalls == 1U);
		CHECK(run.out == CHANGED_TO_DISABLED);
		CHECK_MESSAGE(run.err.empty(), run.err);
	}
}

TEST_SUITE("cmdConfig::buildDeviceConfigJson memory ECC")
{
	TEST_CASE("no pending ECC state is shown when ECC cannot be changed")
	{
		fakeAlwaysOnEcc();
		// Even when Sysman reports one.
		fakeEcc().pendingState = ZES_DEVICE_ECC_STATE_ENABLED;
		device dev;
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};
		const auto json = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
		CHECK(json.at("memory_ecc_current_state") == "enabled");
		CHECK(json.at("memory_ecc_pending_state") == "N/A");
	}

	TEST_CASE("the pending ECC state is shown when ECC can be changed")
	{
		resetFakeEccState();
		fakeEcc().pendingState = ZES_DEVICE_ECC_STATE_DISABLED;
		device dev;
		devInfo info{0, &dev, nullptr, fakeHandle<zes_device_handle_t>(1)};
		const auto json = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
		CHECK(json.at("memory_ecc_current_state") == "enabled");
		CHECK(json.at("memory_ecc_pending_state") == "disabled");
	}

	TEST_CASE("only the current ECC state is shown when it comes from the core device properties")
	{
		for (const bool coreEccFlag : {true, false}) {
			CAPTURE(coreEccFlag);
			resetFakeEccState();
			fakeEcc().availableResult = ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
			fakeEcc().coreEccFlag = coreEccFlag;
			device dev;
			devInfo info{0, &dev, fakeHandle<ze_device_handle_t>(3), fakeHandle<zes_device_handle_t>(1)};
			const auto json = nlohmann::json::parse(cmdConfig::buildDeviceConfigJson(&info, 0));
			CHECK(json.at("memory_ecc_current_state") == (coreEccFlag ? "enabled" : "disabled"));
			CHECK(json.at("memory_ecc_pending_state") == "N/A");
		}
	}
}
