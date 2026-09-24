/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_smi.h"
#include "absent.h"
#include "cmd_ps.h"
#include "debug.h"
#include "fan.h"
#include "memory.h"
#include "metrics_registry.h"
#include "os.h"
#include "power.h"
#include "privilege.h"
#include "temperature.h"
#include <enginegroup.h>
#include "table_builder.h"
#include <algorithm>
#include <chrono>
#include <future>
#include "utility/compat/format.h"
#include <ranges>
#include <span>
#include <string_view>
#include <thread>
#include <vector>
#include "utility/watchdog/watchdog.h"

// Version fallbacks (XPUM_VERSION_MAJOR/MINOR are set via -D compiler flags)
#ifndef XPUM_VERSION_MAJOR
#define XPUM_VERSION_MAJOR 0
#endif
#ifndef XPUM_VERSION_MINOR
#define XPUM_VERSION_MINOR 0
#endif

// ── Utility formatting helpers ─────────────────────────────────────────────

static std::string fmtPower(double currentW, double tdpW)
{
	const std::string cur = currentW > 0.0 ? xpum::compat::format("{:.0f}W", currentW) : "N/A";
	if (tdpW > 0.0) {
		return xpum::compat::format("{} / {:.0f}W", cur, tdpW);
	}
	if (currentW <= 0.0) {
		return "N/A";
	}
	return cur;
}

static std::string fmtMem(double usedMiB, double totalMiB)
{
	if (totalMiB <= 0.0) {
		return "N/A";
	}
	return xpum::compat::format("{:.0f}MiB / {:.0f}MiB", usedMiB, totalMiB);
}

/**
 * @brief Format fan telemetry string from percent value only.
 *
 * @param[in] pct Fan speed percentage, or negative when unavailable.
 * @return std::string Formatted fan string for the SMI table.
 */
static std::string fmtFan(int32_t pct)
{
	if (pct >= 0) {
		return xpum::compat::format("{}%", pct);
	}
	return "N/A";
}

/**
 * @brief Tell whether a byte starts a UTF-8 code point.
 *
 * @param[in] c Byte of UTF-8 text.
 * @return true unless @p c is a continuation byte (10xxxxxx).
 */
static bool startsCodePoint(char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }

/**
 * @brief Measure UTF-8 text in code points, the unit TableBuilder measures cell width in.
 *
 * @param[in] text UTF-8 text.
 * @return Number of code points in @p text.
 */
static size_t codePointWidth(std::string_view text)
{
	return static_cast<size_t>(std::ranges::count_if(text, startsCodePoint));
}

/**
 * @brief Find the byte offset at which a code point of UTF-8 text starts.
 *
 * @param[in] text  UTF-8 text.
 * @param[in] index Zero-based index of the code point.
 * @return Byte offset of code point @p index, or text.size() when @p text has no such code point.
 */
static size_t codePointOffset(std::string_view text, size_t index)
{
	size_t seen = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		if (startsCodePoint(text[i])) {
			if (seen == index) {
				return i;
			}
			++seen;
		}
	}
	return text.size();
}

/**
 * @brief Measure the word separator at the start of a device name fragment.
 *
 * The space, the no-break space, control characters (ASCII and C1) and the "(R)" and "(TM)"
 * marks separate the words of a device name.
 *
 * @param[in] text Non-empty rest of a device name.
 * @return Length in bytes of the separator @p text starts with, or 0 when it starts a word.
 */
static size_t separatorLength(std::string_view text)
{
	const auto c = static_cast<unsigned char>(text.front());
	if (c <= ' ' || c == 0x7F) {
		return 1;
	}
	// The C1 controls and the no-break space, U+0080-U+00A0, are 0xC2 then 0x80-0xA0 in UTF-8.
	if (c == 0xC2 && text.size() > 1) {
		const auto next = static_cast<unsigned char>(text[1]);
		if (next >= 0x80 && next <= 0xA0) {
			return 2;
		}
	}
	for (const std::string_view mark : {"(R)", "(TM)"}) {
		if (text.starts_with(mark)) {
			return mark.size();
		}
	}
	return 0;
}

namespace {

/** How long power and utilization deltas are measured over. */
constexpr auto SMI_SAMPLE_WINDOW = std::chrono::milliseconds{200};

/** Everything collectAndRender() gathers for one device, on that device's own task. */
struct SmiDeviceSample
{
	SmiDeviceStats stats;
	std::vector<psInfo> procs;
};

} // namespace

// ── Per-device stat collection ─────────────────────────────────────────────

/**
 * @brief Collect device name, BDF address, ECC state, and driver version
 */
void cmdSmi::collectStaticProps(SmiDeviceStats &stats, devInfo *di)
{
	TRACING();
	device *dev = di->dev;

	// Device name — prefer the compute path; fall back to sysman modelName when
	// running in sysman-only mode (null compute handle, e.g. DEPENDENCY_UNAVAILABLE).
	ze_device_properties_t zeDevProp = {};
	if (dev->getDevProps(di->deviceHdl, &zeDevProp) == ZE_RESULT_SUCCESS) {
		stats.name = zeDevProp.name;
	} else {
		zes_device_properties_t zesDevPropFallback = {};
		if (dev->zesGetDevProps(di->zesDeviceHdl, &zesDevPropFallback) == ZE_RESULT_SUCCESS) {
			stats.name = zesDevPropFallback.modelName;
		}
	}

	// Driver version + device index
	stats.devIndex = di->index;

	if (dev->getDriverVersionString(stats.driverVersion) != ZE_RESULT_SUCCESS) {
		stats.driverVersion.clear();
	}

	zes_device_properties_t zesDevProp = {};
	zesDevProp.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (dev->zesGetDevProps(di->zesDeviceHdl, &zesDevProp) == ZE_RESULT_SUCCESS) {
		// The core query above is unavailable where only sysman is initialized — a container
		// without a render node, or the paths that skip zeInit — and leaves the name blank.
		// zes_device_properties_t embeds the same core properties, so use them as a fallback.
		if (stats.name.empty()) {
			stats.name = zesDevProp.core.name;
		}
	}

	// Sysman's ECC state is the truth; the core property flag, which only the compute runtime
	// sets, is the fallback.
	if (zes_device_ecc_properties_t ecc{}; dev->getECC()->getState(di->zesDeviceHdl, &ecc) == ZE_RESULT_SUCCESS &&
										   ecc.currentState != ZES_DEVICE_ECC_STATE_UNAVAILABLE) {
		stats.eccEnabled = ecc.currentState == ZES_DEVICE_ECC_STATE_ENABLED;
	} else {
		ze_device_properties_t flagProps{};
		if (const ze_result_t flagResult = dev->getComputeDevProps(di->deviceHdl, &flagProps);
			flagResult == ZE_RESULT_SUCCESS) {
			stats.eccEnabled = (flagProps.flags & ZE_DEVICE_PROPERTY_FLAG_ECC) != 0;
		} else {
			stats.eccUnknown = forText(absentFor(flagResult));
		}
	}

	// PCI BDF address
	stats.pciBdf = dev->getBDFStr();

	stats.kmdVersion = GETKERNELDRIVERVERSION(stats.pciBdf);
}

/**
 * @brief Read current fan speed (%) if the device has fans.
 */
void cmdSmi::collectFan(SmiDeviceStats &stats, devInfo *di)
{
	TRACING();
	auto *fanHandler = reinterpret_cast<::fan *>(di->dev->getFan());
	if (fanHandler == nullptr) {
		return;
	}

	// Collect fan speed as percentage
	int32_t pct = -1;
	if (fanHandler->getSpeedPercent(pct) == ZE_RESULT_SUCCESS) {
		stats.fanSpeedPct = pct;
		stats.fanValid = true;
	}
}

/**
 * @brief Sample GPU core temperature (uses average across tiles)
 */
void cmdSmi::collectTemperature(SmiDeviceStats &stats, devInfo *di)
{
	TRACING();
	auto *tempHandler = reinterpret_cast<::temperature *>(di->dev->getTemperature());
	if (tempHandler == nullptr) {
		return;
	}

	std::map<uint32_t, double> temps;
	if (tempHandler->getTempPerTile(ZES_TEMP_SENSORS_GPU, temps) == ZE_RESULT_SUCCESS && !temps.empty()) {
		double sum = 0.0;
		int count = 0;
		for (const auto &[tileId, temp] : temps) {
			if (temp > 0.0 && temp < MAX_REASONABLE_TEMP_CELSIUS) {
				sum += temp;
				++count;
			}
		}
		if (count > 0) {
			stats.gpuTempC = sum / static_cast<double>(count);
			stats.tempValid = true;
		}
	}
}

/**
 * @brief Read device memory total and current usage
 */
void cmdSmi::collectMemory(SmiDeviceStats &stats, devInfo *di)
{
	TRACING();
	auto *memHandler = reinterpret_cast<::memory *>(di->dev->getMemory());
	if (memHandler == nullptr) {
		return;
	}

	uint64_t sizeBytes = 0;
	if (memHandler->getMemorySize(&sizeBytes) == ZE_RESULT_SUCCESS && sizeBytes > 0) {
		stats.memTotalMiB = static_cast<double>(sizeBytes) / (1024.0 * 1024.0);
	}

	uint64_t usedBytes = 0;
	double utilPct = 0.0;
	if (memHandler->getMemoryUsed(&usedBytes, &utilPct) == ZE_RESULT_SUCCESS) {
		stats.memUsedMiB = static_cast<double>(usedBytes) / (1024.0 * 1024.0);
		stats.memValid = (stats.memTotalMiB > 0.0);
	}
}

/**
 * @brief Read the sustained power limit (TDP) for the device.
 *
 * The card domain's sustained limit, otherwise its burst limit, as power.limit
 * reports it; see power::findReportedLimit().
 */
void cmdSmi::collectPowerTdp(SmiDeviceStats &stats, devInfo *di)
{
	TRACING();
	auto *powerHandler = reinterpret_cast<::power *>(di->dev->getPower());
	if (powerHandler == nullptr) {
		return;
	}

	PowerLimitExt limit{};
	if (powerHandler->getReportedLimit(std::nullopt, limit) == ZE_RESULT_SUCCESS) {
		stats.powerTdpW = static_cast<double>(limit.limitMw) / 1000.0;
	}
}

/**
 * @brief Capture baseline energy counters and engine activity snapshots for delta calculation
 *
 * @param[out] baseline  Readings taken at the start of the sample window.
 * @param[in]  di        Device to sample.
 */
void cmdSmi::captureBaseline(SmiBaseline &baseline, devInfo *di)
{
	TRACING();
	device *dev = di->dev;

	// Energy baseline
	auto *powerHandler = reinterpret_cast<::power *>(dev->getPower());
	if (powerHandler != nullptr) {
		std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileEnergy;
		if (powerHandler->getEnergyPerTile(tileEnergy) == ZE_RESULT_SUCCESS) {
			baseline.tileEnergy = std::move(tileEnergy);
		}
	}

	// Engine activity baseline: from fdinfo where the platform does not allow the sysman
	// engine counters (sysmanEngineCountersAllowed), otherwise from every engine group, so
	// utilization can be taken from the busiest engine rather than from the device-wide
	// average (see computeFromBaseline). collectAndRender() takes the fdinfo snapshots
	// once for all devices.
	if (!sysmanEngineCountersAllowed()) {
		baseline.useFdinfo = true;
		return;
	}
	auto *engGroup = reinterpret_cast<enginegroup *>(dev->getEngineGroup());
	if (engGroup != nullptr) {
		std::vector<EngineActivitySample> engineActivity;
		if (engGroup->getAllEngineActivity(engineActivity) == ZE_RESULT_SUCCESS) {
			baseline.engineActivity = std::move(engineActivity);
		}
	}
}

/**
 * @brief Sets GPU utilization from fdinfo engine utilization: the busiest engine class
 *
 * @param[out] stats  gpuUtilPercent and utilValid are set when @p util has any engine class.
 * @param[in]  util   Device-wide fdinfo utilization, from fdinfo::aggregateDeviceUtil().
 */
void cmdSmi::applyFdinfoUtil(SmiDeviceStats &stats, const ProcUtil &util)
{
	if (const auto busiest = metrics::busiestEngineClass(util.compute, util.render, util.media, util.copy)) {
		stats.gpuUtilPercent = static_cast<double>(*busiest);
		stats.utilValid = true;
	}
}

/**
 * @brief Compute power (W) and GPU utilization (%) from baseline vs. current readings
 *
 * @param[out] stats        Receives power and utilization, with their valid flags.
 * @param[in]  baseline     Readings captureBaseline() took at the start of the window.
 * @param[in]  di           Device being sampled.
 */
void cmdSmi::computeFromBaseline(SmiDeviceStats &stats, const SmiBaseline &baseline, devInfo *di)
{
	TRACING();
	device *dev = di->dev;

	// Power: deltaEnergy (µJ) / deltaTime (µs) = Watts
	auto *powerHandler = reinterpret_cast<::power *>(dev->getPower());
	if (powerHandler != nullptr && !baseline.tileEnergy.empty()) {
		std::map<uint32_t, std::pair<uint64_t, uint64_t>> tileEnergy;
		if (powerHandler->getEnergyPerTile(tileEnergy) == ZE_RESULT_SUCCESS) {
			double totalPowerW = 0.0;
			int tileCount = 0;
			for (const auto &[tid, cur] : tileEnergy) {
				auto it = baseline.tileEnergy.find(tid);
				if (it == baseline.tileEnergy.end()) {
					continue;
				}
				uint64_t prevEnergy = it->second.first;
				uint64_t prevTs = it->second.second;
				uint64_t curEnergy = cur.first;
				uint64_t curTs = cur.second;
				if (curTs > prevTs && curEnergy >= prevEnergy) {
					double w = static_cast<double>(curEnergy - prevEnergy) / static_cast<double>(curTs - prevTs);
					totalPowerW += w;
					++tileCount;
				}
			}
			if (tileCount > 0) {
				stats.powerCurrentW = totalPowerW;
				stats.powerValid = true;
			}
		}
	}

	// GPU utilization: busiest engine per tile, averaged across tiles. Sysman's
	// ZES_ENGINE_GROUP_ALL cannot be used here: it averages the busyness of every engine on
	// the device, so a compute-only workload saturating one of nine engines reads as 11%.
	if (baseline.useFdinfo) {
		return; // applyFdinfoUtil() fills it from the shared fdinfo snapshots
	}
	auto *engGroup = reinterpret_cast<enginegroup *>(dev->getEngineGroup());
	if (engGroup != nullptr && !baseline.engineActivity.empty()) {
		std::vector<EngineActivitySample> engineActivity;
		if (engGroup->getAllEngineActivity(engineActivity) == ZE_RESULT_SUCCESS) {
			const auto utilPerTile = enginegroup::computeGpuUtilPerTile(baseline.engineActivity, engineActivity);
			if (const auto deviceUtil = enginegroup::deviceUtilFromTiles(utilPerTile)) {
				stats.gpuUtilPercent = *deviceUtil;
				stats.utilValid = true;
			}
		}
	}
}

// ── Table rendering ──────────────────────────────────────────────────────────

/**
 * @brief Shorten a device name to the words that tell devices apart.
 *
 * Every Intel device name shares words that identify nothing and push the model number out
 * of the Name slot. Drops the "(R)" and "(TM)" marks, a leading "Intel" (kept when only
 * "Graphics" or "GPU" would be left), a "Data Center GPU" prefix and a trailing "Graphics" or
 * "GPU" after a model number: "Intel(R) Arc(TM) Pro B60 Graphics" becomes "Arc Pro B60".
 * The name a driver gives a device it has no product name for keeps the PCI device ID:
 * "Intel(R) Graphics [0xe223]" becomes "Graphics [0xe223]". The space, the no-break space
 * and control characters only separate words, and the words are joined by single spaces, so
 * no control character or no-break space reaches the terminal.
 *
 * @param[in] deviceName Device name as the driver reports it.
 * @return The remaining words joined by single spaces; empty when @p deviceName has no words.
 */
std::string cmdSmi::shortDeviceName(std::string_view deviceName)
{
	std::vector<std::string_view> words;
	size_t wordStart = 0;
	for (size_t i = 0; i < deviceName.size();) {
		const size_t sepLen = separatorLength(deviceName.substr(i));
		if (sepLen == 0) {
			++i;
			continue;
		}
		if (i > wordStart) {
			words.push_back(deviceName.substr(wordStart, i - wordStart));
		}
		i += sepLen;
		wordStart = i;
	}
	if (deviceName.size() > wordStart) {
		words.push_back(deviceName.substr(wordStart));
	}

	const auto isClassWord = [](std::string_view word) { return word == "Graphics" || word == "GPU"; };
	const auto hasDigit = [](std::string_view word) {
		return std::ranges::any_of(word, [](char c) { return c >= '0' && c <= '9'; });
	};

	std::span<const std::string_view> kept(words);
	if (!kept.empty() && kept.front() == "Intel" && !std::ranges::all_of(kept.subspan(1), isClassWord)) {
		kept = kept.subspan(1);
	}
	if (kept.size() > 3 && kept[0] == "Data" && kept[1] == "Center" && kept[2] == "GPU") {
		kept = kept.subspan(3);
	}
	if (kept.size() >= 2 && isClassWord(kept.back()) && std::ranges::any_of(kept.first(kept.size() - 1), hasDigit)) {
		kept = kept.first(kept.size() - 1);
	}

	std::string shortName;
	for (const std::string_view word : kept) {
		if (!shortName.empty()) {
			shortName += ' ';
		}
		shortName += word;
	}
	return shortName;
}

/**
 * @brief Wrap a device name into lines of the Name slot.
 *
 * Breaks lines at spaces, so a model number or device ID is never cut. Only a word wider
 * than a whole line is split, at a code point boundary. Width is counted in code points.
 *
 * @param[in] deviceName Words separated by spaces, as shortDeviceName() returns them.
 * @param[in] width      Maximum line width in code points; 0 is treated as 1.
 * @return The lines, none wider than @p width; a single empty line when @p deviceName has no words.
 */
std::vector<std::string> cmdSmi::wrapDeviceName(std::string_view deviceName, size_t width)
{
	width = std::max<size_t>(width, 1);
	std::vector<std::string> lines(1);
	size_t lineWidth = 0;
	for (size_t pos = 0; pos < deviceName.size();) {
		const size_t end = std::min(deviceName.find(' ', pos), deviceName.size());
		std::string_view word = deviceName.substr(pos, end - pos);
		pos = end + 1;
		if (word.empty()) {
			continue;
		}
		size_t wordWidth = codePointWidth(word);
		if (!lines.back().empty()) {
			if (lineWidth + 1 + wordWidth <= width) {
				lines.back() += ' ';
				lines.back() += word;
				lineWidth += 1 + wordWidth;
				continue;
			}
			lines.emplace_back();
		}
		while (wordWidth > width) {
			const size_t cut = codePointOffset(word, width);
			lines.back() = word.substr(0, cut);
			lines.emplace_back();
			word.remove_prefix(cut);
			wordWidth -= width;
		}
		lines.back() = word;
		lineWidth = wordWidth;
	}
	return lines;
}

/**
 * @brief Picks the KMD version shown in the dashboard banner
 *
 * A mixed host can pair an iGPU on the in-tree module, reported by kernel version
 * (e.g. "6.8.0-45 (in-tree)"), with a dGPU on the DKMS one, reported by release
 * (e.g. "xeb_v7.1.4.31_260728.26"). The banner names one version, and an
 * out-of-tree release is preferred whichever device carries it: it names the driver
 * package, so it is the one a reader can act on.
 *
 * @param[in] devStats Per-device stats, in device order
 * @return The first out-of-tree release, else the first in-tree version, else an
 *         empty string when no device reports one
 */
std::string cmdSmi::bannerKmdVersion(const std::vector<SmiDeviceStats> &devStats)
{
	std::string kmd;
	for (const auto &s : devStats) {
		if (s.kmdVersion.empty()) {
			continue;
		}
		if (kmd.empty() || (kmd.ends_with(KMD_IN_TREE_SUFFIX) && !s.kmdVersion.ends_with(KMD_IN_TREE_SUFFIX))) {
			kmd = s.kmdVersion;
		}
	}
	return kmd;
}

/**
 * @brief Build and return the GPU summary table.
 *
 * Three-column layout with multi-line column headers (via setColumnExtraHeaders):
 *   Col 1: GPU#  Name  /  Fan  Temp  Pwr:Usage/Cap
 *   Col 2: Bus-Id  Disp.A  /  Memory-Usage
 *   Col 3: Volatile Uncorr. ECC  /  GPU-Util  Compute M.
 * Each device name is shortened by shortDeviceName() and wrapped at spaces by
 * wrapDeviceName() to fit the 22-column Name slot.
 *
 * @param[in] devStats  Per-device stats, one table row each, in display order.
 * @param[in] lzVersion Level Zero loader version shown in the banner.
 * @return The GPU summary table, not yet rendered.
 */
TableBuilder cmdSmi::buildGpuTable(const std::vector<SmiDeviceStats> &devStats, const std::string &lzVersion)
{
	// Keep fan/temp columns aligned for strings like "100% (20000RPM)" and "N/A".
	constexpr int fanDisplayWidth = static_cast<int>(sizeof("100% (20000RPM)") - 1);
	constexpr int tempDisplayWidth = 4;
	constexpr size_t kNameWidth = 22;

	TableBuilder table = TableBuilder::bordered();
	// Header text spacing mirrors the data format strings:
	//   col2 line1: "{:<16}  Off"         → "Disp.A"         must start at offset 16+2=18
	table.addColumn("GPU  Name", Align::Left)
		.addColumn("Bus-Id            Disp.A", Align::Left)
		.addColumn("Volatile Uncorr. ECC", Align::Right);

	// Multi-line column headers (second header line per column)
	table.setColumnExtraHeaders(0, {xpum::compat::format("{:<{}}  {:>{}}  {}", "Fan", fanDisplayWidth, "Temp",
														 tempDisplayWidth, "Pwr:Usage/Cap")});
	table.setColumnExtraHeaders(1, {"Memory-Usage"});
	table.setColumnExtraHeaders(2, {"GPU-Util  Compute M."});

	// Banner rows: inside the table border, above column headers. The four versions are
	// split over two lines because one line of them is wider than the columns need,
	// which would stretch the whole table to fit the banner.
	const std::string shortVer = xpum::compat::format("v{}.{}", XPUM_VERSION_MAJOR, XPUM_VERSION_MINOR);

	// Take the first device that reports a version rather than device 0, whose value
	// may be absent. The banner summarises, so it names one version; discovery reports
	// each device's own.
	const auto firstReported = [&devStats](std::string SmiDeviceStats::*field) -> std::string {
		for (const auto &s : devStats) {
			if (!(s.*field).empty()) {
				return s.*field;
			}
		}
		return {};
	};

	const std::string umd = firstReported(&SmiDeviceStats::driverVersion);
	const std::string umdVersion = umd.empty() ? "N/A" : umd;

	const std::string kmd = bannerKmdVersion(devStats);
	const std::string kmdSegment = kmd.empty() ? "" : xpum::compat::format("    KMD Version: {}", kmd);

	table.addPreHeaderSpanRow(xpum::compat::format("Intel XPU-SMI {}{}", shortVer, kmdSegment), BorderStyle::None);
	table.addPreHeaderSpanRow(xpum::compat::format("UMD Version: {}    Level Zero: {}", umdVersion, lzVersion));

	for (const auto &s : devStats) {
		// Build col-0 lines: the short name, wrapped at spaces rather than cut mid-word.
		const std::vector<std::string> nameLines = wrapDeviceName(shortDeviceName(s.name), kNameWidth);
		std::vector<std::string> col0Lines;
		col0Lines.push_back(xpum::compat::format("{:>3}  {}", s.devIndex, nameLines.front()));
		for (const auto &line : nameLines | std::views::drop(1)) {
			col0Lines.push_back(xpum::compat::format("     {}", line));
		}

		std::string bdfLine = xpum::compat::format("{:<16}  Off", s.pciBdf);
		std::string eccLine = s.eccEnabled ? (*s.eccEnabled ? "Enabled" : "Disabled") : s.eccUnknown;

		// Row 2: live telemetry per column
		std::string tempStr = s.tempValid ? xpum::compat::format("{:.0f}C", s.gpuTempC) : "N/A";
		std::string fanStr = s.fanValid ? fmtFan(s.fanSpeedPct) : "N/A";
		std::string pwrStr = fmtPower(s.powerValid ? s.powerCurrentW : 0.0, s.powerTdpW);
		std::string fanTempPwrLine =
			xpum::compat::format("{:<{}}  {:>{}}  {}", fanStr, fanDisplayWidth, tempStr, tempDisplayWidth, pwrStr);
		col0Lines.push_back(fanTempPwrLine);

		// Align memory/util on the same line as fan/temp/pwr by padding cols 1 & 2
		// with empty strings for each name-overflow line.
		const size_t numWraps = col0Lines.size() - 2;
		std::string memLine = s.memValid ? fmtMem(s.memUsedMiB, s.memTotalMiB) : "N/A";
		// Left-pad util% to 10 chars so "Default" aligns under "Compute M." in the header
		// Header extra: "GPU-Util  Compute M." → "Compute M." starts at col 10
		// Data:          "{:<10}Default"        → "Default"    starts at col 10
		std::string utilStr = s.utilValid ? xpum::compat::format("{:.0f}%", s.gpuUtilPercent) : "N/A";
		std::string utilComputeLine = xpum::compat::format("{:<10}{}", utilStr, "Default");
		std::vector<std::string> col1Lines = {bdfLine};
		col1Lines.insert(col1Lines.end(), numWraps, "");
		col1Lines.push_back(memLine);
		std::vector<std::string> col2Lines = {eccLine};
		col2Lines.insert(col2Lines.end(), numWraps, "");
		col2Lines.push_back(utilComputeLine);

		table.addMultiLineRow({
			col0Lines,
			col1Lines,
			col2Lines,
		});

		if (&s != &devStats.back()) {
			table.addSeparator(BorderStyle::Normal);
		}
	}

	return table;
}

/**
 * @brief Build and return the process listing table.
 *
 * @param[in] deviceList      Devices, in display order.
 * @param[in] procsPerDevice  Processes for each entry of @p deviceList; empty where the
 *                            device's process list could not be read.
 */
TableBuilder cmdSmi::buildProcessTable(const std::vector<devInfo> &deviceList,
									   const std::vector<std::vector<psInfo>> &procsPerDevice)
{
	TableBuilder procTable = TableBuilder::bordered();
	procTable.addColumn("GPU", Align::Right)
		.addColumn("PID", Align::Right)
		.addColumn("Type", Align::Center)
		.addColumn("Process Name", Align::Left)
		.addColumn("GPU Memory Usage", Align::Right);

	// "Processes:" banner: left-aligned, no separator before column headers.
	procTable.addPreHeaderSpanRow("Processes:", BorderStyle::None, Align::Left);
	procTable.suppressHeaderColumnSeparators();
	procTable.suppressDataColumnSeparators();

	bool anyProcess = false;
	for (auto i : std::views::iota(size_t{0}, deviceList.size())) {
		const devInfo &di = deviceList[i];
		for (const auto &p : procsPerDevice[i]) {
			// memSize is in KiB (already divided by 1024 in getProcessList)
			double memMiB = static_cast<double>(p.memSize) / 1024.0;
			std::string memStr = xpum::compat::format("{:.0f} MiB", memMiB);
			const std::string procType{processTypeFromEngines(p.engines, p.memSize, p.sharedSize)};
			procTable.addRow(di.index, p.processId, procType, p.commandName, memStr);
			anyProcess = true;
		}
	}

	if (!anyProcess) {
		// No running processes found
		procTable.addSpanRow("No running GPU processes found.", BorderStyle::None);
	}

	return procTable;
}

// ── cmds interface ───────────────────────────────────────────────────────────

/**
 * @brief The one line telling an unprivileged user why readings are missing.
 *
 * Root-only telemetry sources are unreadable for every device alike, so this is said once
 * for the whole view rather than once per device. Fan is left out: many cards have none.
 *
 * @param devStats   Stats of every device shown.
 * @param privileged Whether xpu-smi runs with Privilege::Admin (root or the 'xpum' group).
 * @return The note, newline-terminated; empty when @p privileged or nothing reads N/A.
 */
std::string cmdSmi::privilegeNote(const std::vector<SmiDeviceStats> &devStats, bool privileged)
{
	if (privileged) {
		return {};
	}
	const bool anyNa = std::ranges::any_of(
		devStats, [](const SmiDeviceStats &s) { return !s.tempValid || !s.powerValid || !s.memValid || !s.utilValid; });
	if (!anyNa) {
		return {};
	}
	return "Note: Some readings may be unavailable (N/A) without root privileges. Run xpu-smi as root for full "
		   "information.\n";
}

void cmdSmi::help(HELP helpType)
{
	// cmdSmi is not listed as a subcommand — it runs automatically when no args are given.
	// Provide a minimal entry in case of future introspection.
	std::vector<helpCmd> helpList;
	helpList.push_back(helpCmd(HEADING, "Show GPU status summary (default, no-args behavior)"));
	printHelp(helpList, helpType);
}

/**
 * @brief Collect GPU telemetry and render it to a string.
 *
 * Enumerates all available GPU devices, then samples each one on its own
 * task: static properties, temperature, memory, power, utilization (via a
 * 200 ms delta window, SMI_SAMPLE_WINDOW) and its process list, with the
 * window-independent queries running inside the window. Unless showAll is
 * set, idle runtime contexts are dropped from the process list, as "ps" does.
 * Formats the result as a printable table string in device order.
 *
 * @param args  CLI arguments used for device enumeration and formatting.
 *
 * @return A pair of the Level Zero result code and the rendered output
 *         string.  The string is empty when the result is not
 *         ZE_RESULT_SUCCESS.
 */
std::pair<ze_result_t, std::string> cmdSmi::collectAndRender(arg_struct *args)
{
	// ── 1. Enumerate all devices ────────────────────────────────────────
	std::vector<devInfo> deviceList;
	ze_result_t result = args->sm.findDevice("", &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to enumerate GPU devices (error 0x{:x}).\n", result);
		return {result, {}};
	}
	if (deviceList.empty()) {
		return {ZE_RESULT_ERROR_DEVICE_LOST, {}};
	}

	// ── 2. Sample every device on its own task ──────────────────────────
	// Each device takes its baseline first and does its window-independent queries (static
	// properties, process list) while its window runs, so with many processes those queries
	// no longer add to the window, and with many GPUs devices no longer add to each other.
	// fdinfo is the exception: one /proc walk per time point serves every device, because each
	// walk reads every process's fds, and per-device walks repeat that per GPU. It is the util
	// source where sysman engine counters aren't allowed, and tells processes working on a
	// device from idle runtime contexts unless --all keeps them all; not taken when neither.
	const bool useFdinfo = !sysmanEngineCountersAllowed();
	const bool captureFdinfo = useFdinfo || !showAll;
	const ProcessFacts processFacts{devPciAddrs(deviceList)};
	fdinfo::DeviceSnapshots fdBefore;
	if (captureFdinfo) {
		// Without the compute runtime's own client, an idle GPU would have no fdinfo at all.
		for (const devInfo &di : deviceList) {
			fdinfo::registerClient(devPciAddr(di));
		}
		fdBefore = fdinfo::captureAll();
	}
	const auto fdWindowEnd = std::chrono::steady_clock::now() + SMI_SAMPLE_WINDOW;

	std::vector<std::future<SmiDeviceSample>> samples;
	samples.reserve(deviceList.size());
	for (auto &di : deviceList) {
		samples.push_back(std::async(std::launch::async, [&di] {
			SmiDeviceSample sample;
			SmiBaseline baseline;
			captureBaseline(baseline, &di);
			const auto windowEnd = std::chrono::steady_clock::now() + SMI_SAMPLE_WINDOW;

			collectStaticProps(sample.stats, &di);
			collectFan(sample.stats, &di);
			collectTemperature(sample.stats, &di);
			collectMemory(sample.stats, &di);
			collectPowerTdp(sample.stats, &di);
			if (cmdPs::getProcessList(&di, sample.procs) != ZE_RESULT_SUCCESS) {
				sample.procs.clear();
			}

			xpum::watchdog::sleepUntil(windowEnd);
			computeFromBaseline(sample.stats, baseline, &di);
			return sample;
		}));
	}

	// ── 3. Get Level Zero version, while the devices sample ─────────────
	const std::string lzVersion = args->sm.getLoaderVersion().value_or("");

	fdinfo::DeviceSnapshots fdAfter;
	if (captureFdinfo) {
		xpum::watchdog::sleepUntil(fdWindowEnd);
		fdAfter = fdinfo::captureAll();
	}

	std::vector<SmiDeviceStats> devStats;
	std::vector<std::vector<psInfo>> procsPerDevice;
	devStats.reserve(deviceList.size());
	procsPerDevice.reserve(deviceList.size());
	for (std::size_t i = 0; i < samples.size(); ++i) {
		auto [stats, procs] = samples[i].get();
		if (captureFdinfo) {
			const std::string pci = devPciAddr(deviceList[i]);
			const auto &before = fdinfo::snapshotsFor(fdBefore, pci);
			const auto &after = fdinfo::snapshotsFor(fdAfter, pci);
			if (useFdinfo) {
				applyFdinfoUtil(stats, fdinfo::aggregateDeviceUtil(before, after));
			}
			if (!showAll) {
				cmdPs::dropIdleRuntimeContexts(procs, 0, before, after, processFacts,
											   static_cast<uint64_t>(stats.memTotalMiB * 1024.0));
			}
		}
		devStats.push_back(std::move(stats));
		procsPerDevice.push_back(std::move(procs));
	}

	// ── 4. Render to string ─────────────────────────────────────────────
	TableBuilder gpuTable = buildGpuTable(devStats, lzVersion);
	TableBuilder procTable = buildProcessTable(deviceList, procsPerDevice);
	procTable.padToWidth(gpuTable.getTotalWidth());
	return {result, gpuTable.toString() + "\n" + procTable.toString() + "\n" +
						privilegeNote(devStats, hasAny(currentPrivileges(), Privilege::Admin))};
}

/**
 * @brief Run a single-shot SMI summary and print it to stdout.
 *
 * Calls collectAndRender() once, prints the result, and returns the
 * Level Zero result code.  Prints "No GPU devices found." when no
 * devices are enumerated.
 *
 * @param args  CLI arguments used for device enumeration and formatting.
 *
 * @retval 0                          Success.
 * @retval ZE_RESULT_ERROR_DEVICE_LOST No GPU devices found.
 * @retval ZE_RESULT_ERROR_*          Propagated from collectAndRender.
 */
int cmdSmi::run(arg_struct *args)
{
	TRACING();
	auto [result, output] = collectAndRender(args);
	if (result != ZE_RESULT_SUCCESS) {
		if (result == ZE_RESULT_ERROR_DEVICE_LOST) {
			PRINT("No GPU devices found.\n");
		}
		return result;
	}
	PRINT("{}", output.c_str());
	return result;
}
