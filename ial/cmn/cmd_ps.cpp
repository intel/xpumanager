/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_ps.h"
#include "debug.h"
#include "proc_fdinfo.h"
#include "process_platform.h"
#include <CLI/CLI.hpp>
#include "table_builder.h"
#include <assert.h>
#include <sysprocess.h>
#include <metric.h>
#include <algorithm>
#include <array>
#include <ranges>
#include <chrono>
#include <functional>
#include <future>
#include <iterator>
#include <numeric>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include "utility/watchdog/watchdog.h"

static std::unordered_map<psCmdType, psCmdStruct> psCmds = {
	{psCmdType::PS_HELP, {}}, {psCmdType::PS_JSON, {}},		 {psCmdType::PS_DEVICE, {}},
	{psCmdType::PS_ALL, {}},  {psCmdType::PS_TIMESTAMP, {}}, {psCmdType::PS_METRICS, {}},
};

// Measurement window for fdinfo engine-utilisation deltas.
static constexpr auto PS_SAMPLE_WINDOW = std::chrono::milliseconds{200};

// Text-table column widths
static constexpr int COL_PID = 9;
static constexpr int COL_COMMAND = 19;
static constexpr int COL_TYPE = 10;
static constexpr int COL_DEVICE = 14;
static constexpr int COL_MEMORY = 14;
static constexpr int COL_ENGINE_PCT = 7;
static constexpr int COL_EU_PCT = 8;

/**
 * @brief Adds help commands to the provided help list.
 *
 * @param helpType Selects full or brief help layout.
 */
void cmdPs::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.push_back(helpCmd(TITLE, "List status of processes"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Usage: %s ps [Options]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s ps", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s ps -d [deviceId]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s ps -d [deviceId] -j", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s ps --timestamp [-j]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s ps --metrics mem,engines", progName.c_str()));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "PID:      Process ID"));
	helpList.push_back(helpCmd(TITLE, "Command:  Process command name"));
	helpList.push_back(
		helpCmd(TITLE, "Type:     Engine type (Compute/Graphic/Media/Copy/Mixed) derived from active engine contexts"));
	helpList.push_back(helpCmd(TITLE, "DeviceID: Device ID"));
	helpList.push_back(helpCmd(TITLE, "SHR:      The size of shared device memory mapped into this process (may not "
									  "necessarily be resident on the device at the time of reading) (KiB)"));
	helpList.push_back(helpCmd(TITLE, "MEM:      Device memory size allocated by this process (may not "
									  "necessarily be resident on the device at the time of reading) (KiB)"));
	helpList.push_back(helpCmd(TITLE, "Cmp%:     Compute engine utilisation % (from fdinfo; no root required)"));
	helpList.push_back(helpCmd(TITLE, "Rnd%:     Render engine utilisation % (from fdinfo; no root required)"));
	helpList.push_back(
		helpCmd(TITLE, "EncDec%:  Video encode and decode utilisation %, one engine (from fdinfo; no root required)"));
	helpList.push_back(helpCmd(
		TITLE,
		"VPP%:     Video post-processing utilisation %: scaling, color conversion (from fdinfo; no root required)"));
	helpList.push_back(helpCmd(TITLE, "Cpy%:     Copy/blitter engine utilisation % (from fdinfo; no root required)"));
	helpList.push_back(helpCmd(TITLE, "EUAct%:   EU shader execution % (proportional; requires CAP_PERFMON/root)"));
	helpList.push_back(helpCmd(TITLE, "EUStl%:   EU shader stall % (proportional; requires CAP_PERFMON/root)"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Options:"));
	helpList.push_back(helpCmd(HEADING, "-h,--help                   Print this help message and exit"));
	helpList.push_back(helpCmd(HEADING, "-j,--json                   Print result in JSON format"));
	helpList.push_back(helpCmd(HEADING,
							   "-a,--all                    Also list idle runtime contexts a multi-GPU process "
							   "holds on GPUs it is not using"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(HEADING, "--device,--id               The device ID or PCI BDF address"));
	helpList.push_back(helpCmd(HEADING, "--timestamp                 Prepend ISO-8601 UTC timestamp to the output"));
	helpList.push_back(
		helpCmd(HEADING, "--metrics <groups>          Comma-separated column groups to show (default: all):"));
	helpList.push_back(helpCmd(HEADING, "                              mem     - SHR and MEM"));
	helpList.push_back(helpCmd(HEADING, "                              engines - per-engine utilisation"));
	helpList.push_back(helpCmd(HEADING, "                              eu      - EUAct%% and EUStl%%"));

	printHelp(helpList, helpType);
	helpList.clear();
}

PsTextPrinter::PsTextPrinter(PsMetricGroup shown) : TextPrinter(), groups(shown) {}

/**
 * @brief Prints per-process GPU information in a formatted text layout.
 *
 * Emits columns: PID, Command, Type, DeviceID, SHR, MEM, Cmp%, Rnd%, EncDec%, VPP%, Cpy%.
 * EUAct% and EUStl% columns are appended when any process has EU data available.
 *
 * @param jsonObj JSON object containing a "device_util_by_proc_list" array.
 */
void PsTextPrinter::printDeviceInfo(nlohmann::ordered_json *jsonObj)
{
	if (!jsonObj->contains("device_util_by_proc_list")) {
		return;
	}

	// Show EU columns when collection succeeded for any device (CAP_PERFMON/root
	// was available), even if no process got non-zero attribution that sample.
	const auto &procList = (*jsonObj)["device_util_by_proc_list"];
	const bool showMem = hasGroup(groups, PsMetricGroup::Mem);
	const bool showEngines = hasGroup(groups, PsMetricGroup::Engines);
	const bool hasEu = hasGroup(groups, PsMetricGroup::Eu) && std::ranges::any_of(procList, [](const auto &item) {
						   return item.value("eu_available", false);
					   });

	TableBuilder table;
	table.addColumn("PID", COL_PID)
		.addColumn("Command", COL_COMMAND)
		.addColumn("Type", COL_TYPE)
		.addColumn("DeviceID", COL_DEVICE);
	if (showMem) {
		table.addColumn("SHR (KiB)", COL_MEMORY).addColumn("MEM (KiB)", COL_MEMORY);
	}
	if (showEngines) {
		table.addColumn("Cmp%", COL_ENGINE_PCT)
			.addColumn("Rnd%", COL_ENGINE_PCT)
			.addColumn("EncDec%", COL_ENGINE_PCT)
			.addColumn("VPP%", COL_ENGINE_PCT)
			.addColumn("Cpy%", COL_ENGINE_PCT);
	}
	if (hasEu) {
		table.addColumn("EUAct%", COL_EU_PCT).addColumn("EUStl%", COL_EU_PCT);
	}

	const auto fmtEu = [](const nlohmann::ordered_json &j) -> std::string {
		if (j.is_null()) {
			return "N/A";
		}
		return xpum::compat::format("{:.1f}", j.get<float>());
	};

	for (const auto &item : procList) {
		std::vector<std::string> cells{std::to_string(item["process_id"].get<uint32_t>()),
									   item["process_name"].get<std::string>(), item["type"].get<std::string>(),
									   std::to_string(item["device_id"].get<uint32_t>())};
		if (showMem) {
			cells.push_back(std::to_string(item["shared_mem_size"].get<uint64_t>()));
			cells.push_back(std::to_string(item["mem_size"].get<uint64_t>()));
		}
		if (showEngines) {
			for (const char *key : {"compute_pct", "render_pct", "video_pct", "video_enhancement_pct", "copy_pct"}) {
				cells.push_back(fmtEu(item[key]));
			}
		}
		if (hasEu) {
			cells.push_back(fmtEu(item["eu_active_pct"]));
			cells.push_back(fmtEu(item["eu_stall_pct"]));
		}
		table.addRowFromContainer(cells);
	}

	PRINT("{}", table.toString().c_str());
}

/**
 * @brief Prints process information, delegating to printDeviceInfo.
 *
 * @param jsonObj JSON object containing device process information or an "error" key.
 */
void PsTextPrinter::print(nlohmann::ordered_json *jsonObj)
{
	if (jsonObj->contains("error")) {
		PRINT("Error: {}\n", (*jsonObj)["error"].get<std::string>().c_str());
	} else {
		printDeviceInfo(jsonObj);
	}
}

/**
 * @brief Converts a psInfo structure into a JSON object.
 *
 * Used by nlohmann::json for automatic conversion via to_json() ADL.
 *
 * @param jsonObj JSON object to fill.
 * @param procInfo Source psInfo structure.
 */
// NOLINTNEXTLINE (readability-identifier-naming) // nlohmann_json requires to_json for ADL
void to_json(nlohmann::ordered_json &jsonObj, const psInfo &procInfo)
{
	const auto euOrNull = [](std::optional<float> v) -> nlohmann::ordered_json {
		return v ? nlohmann::ordered_json(*v) : nlohmann::ordered_json(nullptr);
	};

	jsonObj = nlohmann::ordered_json{{"process_id", procInfo.processId},
									 {"process_name", procInfo.commandName},
									 {"type", std::string(engineType(procInfo.engines))},
									 {"device_id", procInfo.devId},
									 {"engines", static_cast<uint64_t>(procInfo.engines)},
									 {"shared_mem_size", procInfo.sharedSize},
									 {"mem_size", procInfo.memSize},
									 {"compute_pct", euOrNull(procInfo.util.compute)},
									 {"render_pct", euOrNull(procInfo.util.render)},
									 {"media_pct", euOrNull(procInfo.util.media)},
									 {"video_pct", euOrNull(procInfo.util.video)},
									 {"video_enhancement_pct", euOrNull(procInfo.util.videoEnhance)},
									 {"copy_pct", euOrNull(procInfo.util.copy)},
									 {"eu_available", procInfo.euAvailable},
									 {"eu_active_pct", euOrNull(procInfo.util.euActive)},
									 {"eu_stall_pct", euOrNull(procInfo.util.euStall)}};
}

/**
 * @brief Converts raw Level Zero process states into psInfo entries.
 *
 * Skips the calling process (selfPid) so xpu-smi never lists itself, reduces the
 * command line to a base name, and converts memory sizes from bytes to KiB.
 *
 * @param psInfoList  Destination list; entries are appended.
 * @param processList Raw process states returned by the driver.
 * @param devIndex    Device index recorded on each entry.
 * @param selfPid     PID of the calling process, which is excluded.
 */
void cmdPs::buildPsInfoList(std::vector<psInfo> &psInfoList, const std::vector<zes_process_state_t> &processList,
							uint32_t devIndex, uint32_t selfPid)
{
	for (const auto &p : processList) {
		if (p.processId == selfPid) {
			continue;
		}
		std::string procName = GETPROCESSNAME(p.processId);
		if (const auto pos = procName.find('\0'); pos != std::string::npos) {
			procName.resize(pos);
		}
		if (const auto pos = procName.rfind('/'); pos != std::string::npos) {
			procName = procName.substr(pos + 1);
		}
		if (procName == progName) {
			continue;
		}
		psInfoList.push_back({p.processId, procName, devIndex, p.engines, p.sharedSize / 1024, p.memSize / 1024, {}});
	}
}

/**
 * @brief Creates an empty cache of per-PID /proc facts.
 *
 * @param[in] gpuPciAddrs  PCI addresses of every GPU xpu-smi lists, not only the ones
 *                         selected, since the runtime sets up all of them.
 * @param[in] procRoot     Defaults to "/proc"; override in tests.
 */
ProcessFacts::ProcessFacts(std::unordered_set<std::string> gpuPciAddrs, std::string procRoot)
	: gpuPciAddrs_{std::move(gpuPciAddrs)}, procRoot_{std::move(procRoot)}
{}

/**
 * @brief Looks @p pid up in @p cache, calling @p read only on the first lookup.
 *
 * The read runs outside the lock, so smi's device tasks do not wait on each other's
 * /proc reads; two tasks asking for a new PID at once may both read, with one result kept.
 *
 * @param[in,out] cache  One of the per-fact maps.
 * @param[in]     pid    Process to look up.
 * @param[in]     read   Reads the fact from /proc for @p pid.
 * @return The cached or freshly read fact.
 */
template <typename T, typename Read>
T ProcessFacts::cached(std::unordered_map<uint32_t, T> &cache, uint32_t pid, Read read) const
{
	{
		const std::lock_guard lock{mutex_};
		if (const auto it = cache.find(pid); it != cache.end()) {
			return it->second;
		}
	}
	T value = read(pid);
	const std::lock_guard lock{mutex_};
	return cache.try_emplace(pid, std::move(value)).first->second;
}

/**
 * @brief fdinfo::drmDeviceCount() for @p pid, walking its fds only on the first call.
 *
 * @param[in] pid  Process to look up.
 * @return Number of the listed GPUs the process holds a DRM client on.
 */
uint32_t ProcessFacts::drmDeviceCount(uint32_t pid) const
{
	return cached(drmDeviceCounts_, pid,
				  [this](uint32_t p) { return fdinfo::drmDeviceCount(p, gpuPciAddrs_, procRoot_); });
}

/**
 * @brief fdinfo::processAgeNs() for @p pid, read only on the first call.
 *
 * @param[in] pid  Process to look up.
 * @return How long the process has been running, in ns; nullopt when /proc cannot tell.
 */
std::optional<uint64_t> ProcessFacts::ageNs(uint32_t pid) const
{
	return cached(agesNs_, pid, [this](uint32_t p) { return fdinfo::processAgeNs(p, procRoot_); });
}

/**
 * @brief Removes the runtime contexts a multi-GPU process holds on GPUs it is not using.
 *
 * The compute runtime opens every GPU it can see and, while setting each one up,
 * reserves about 20 MiB there and submits a few small jobs.  Those jobs leave the
 * fdinfo busy counters non-zero for good, so the "never ran work here" filter in
 * applyFdinfoCorrections() keeps the process listed on every GPU.  An entry is
 * dropped only when all of these hold, whatever device memory it holds there:
 * setup can allocate well beyond 20 MiB, so memory does not tell an idle context
 * from a working one:
 *  - fdinfo saw the process on this device both before and after the window and
 *    no engine was busy for more than IDLE_CONTEXT_MAX_BUSY_FRACTION of it.  A
 *    share rather than any rise, because next to another busy client xe charges
 *    an idle context a little busy time;
 *  - its busy time on this device since it opened it is no more than
 *    IDLE_CONTEXT_MAX_BUSY_FRACTION of its age: no activity over a short window
 *    does not by itself mean a workload is idle, and a share rather than a fixed
 *    amount, because that background charge grows with the process's age;
 *  - it holds DRM clients on at least two of the GPUs @p processFacts counts.
 * The last condition keeps idle clients of a single-GPU system listed, which
 * process::getState() deliberately does.  Clients on devices xpu-smi does not
 * list, such as an iGPU or another vendor's GPU a desktop process also holds,
 * do not count towards it.  A process fdinfo cannot see is kept.
 *
 * A process holding at least ALWAYS_LIST_MIN_MEM_FRACTION of @p deviceMemKiB on this
 * device is kept however idle it is: that much VRAM matters to the user whether or
 * not the process computes, such as an idle model server next to a busy workload.
 *
 * A process that opened the device during the window is kept as well, so a job
 * starting while ps samples shows on every GPU in that run and only where it
 * works in the next.  With no before snapshot its setup on every GPU falls inside
 * the window and cannot be told from work; it has not started its real work on
 * any GPU yet either, so filtering it would hide it everywhere.
 *
 * When every entry of the device would be dropped, the one holding the most device
 * memory among those that did work here is kept: a model server that has gone idle
 * for long enough falls below the lifetime share on its own GPU too, along with the
 * idle contexts its peers hold there.  Work here means FALLBACK_MIN_LIFETIME_BUSY_NS,
 * or FALLBACK_MIN_LIFETIME_BUSY_FRACTION of the process's age when that is more, so
 * the background charge a long-lived idle context gathers does not count.  A GPU that
 * only holds setup-only or long-idle contexts still shows none of them.
 *
 * @param[in,out] psInfoList  Entries from index @p first onward all belong to one device.
 * @param[in]     first       Index of that device's first entry.
 * @param[in]     before      fdinfo snapshot of the device at the start of the window.
 * @param[in]     after       fdinfo snapshot of the device at its end.
 * @param[in]     processFacts  GPUs each process holds, out of every GPU xpu-smi lists, and
 *                              its age; shared by all devices' calls so /proc is read once
 *                              per PID.
 * @param[in]     deviceMemKiB  Device memory of the device, in KiB; 0 when unknown, which
 *                              keeps no process for the memory it holds.
 */
void cmdPs::dropIdleRuntimeContexts(std::vector<psInfo> &psInfoList, std::size_t first,
									const std::vector<fdinfo::ProcessSnapshot> &before,
									const std::vector<fdinfo::ProcessSnapshot> &after, const ProcessFacts &processFacts,
									uint64_t deviceMemKiB)
{
	const auto ranWork = fdinfo::ranWorkBetween(before, after, IDLE_CONTEXT_MAX_BUSY_FRACTION);
	const auto busyNs = fdinfo::lifetimeBusyNs(before, after);
	const auto idleContext = [&](const psInfo &p) {
		if (deviceMemKiB > 0 &&
			static_cast<double>(p.memSize) >= ALWAYS_LIST_MIN_MEM_FRACTION * static_cast<double>(deviceMemKiB)) {
			DBG("  - PID {} kept on device {}: holds {} KiB of {} KiB device memory\n", p.processId, p.devId, p.memSize,
				deviceMemKiB);
			return false;
		}
		const auto it = ranWork.find(p.processId);
		if (it == ranWork.end() || it->second) {
			DBG("  - PID {} kept on device {}: {}\n", p.processId, p.devId,
				it == ranWork.end() ? "activity unknown" : "ran work during the window");
			return false;
		}
		const auto bit = busyNs.find(p.processId);
		const auto age = processFacts.ageNs(p.processId);
		if (bit == busyNs.end() || age.value_or(0) == 0 ||
			static_cast<double>(bit->second) > IDLE_CONTEXT_MAX_BUSY_FRACTION * static_cast<double>(*age)) {
			DBG("  - PID {} kept on device {}: lifetime busy {} ns over age {} ns\n", p.processId, p.devId,
				bit == busyNs.end() ? std::string{"unknown"} : std::to_string(bit->second),
				age ? std::to_string(*age) : std::string{"unknown"});
			return false;
		}
		if (const uint32_t gpus = processFacts.drmDeviceCount(p.processId); gpus < 2) {
			DBG("  - PID {} kept on device {}: holds {} listed GPU(s)\n", p.processId, p.devId, gpus);
			return false;
		}
		DBG("  - PID {} hidden on device {}: idle runtime context ({} KiB)\n", p.processId, p.devId, p.memSize);
		return true;
	};
	if (first >= psInfoList.size()) {
		return;
	}
	const auto begin = psInfoList.begin() + static_cast<std::ptrdiff_t>(first);
	std::vector<bool> drop;
	drop.reserve(psInfoList.size() - first);
	std::transform(begin, psInfoList.end(), std::back_inserter(drop), idleContext);
	if (std::ranges::all_of(drop, std::identity{})) {
		// Every process here looks idle: keep the largest one that did real work here.
		const psInfo *largest = nullptr;
		for (auto it = begin; it != psInfoList.end(); ++it) {
			const auto bit = busyNs.find(it->processId);
			const double minBusyNs = std::max(static_cast<double>(FALLBACK_MIN_LIFETIME_BUSY_NS),
											  FALLBACK_MIN_LIFETIME_BUSY_FRACTION *
												  static_cast<double>(processFacts.ageNs(it->processId).value_or(0)));
			if (bit != busyNs.end() && static_cast<double>(bit->second) >= minBusyNs &&
				(largest == nullptr || it->memSize > largest->memSize)) {
				largest = &*it;
			}
		}
		if (largest != nullptr) {
			DBG("  - PID {} kept on device {}: every process here looks idle, keeping the largest that did work "
				"here ({} KiB)\n",
				largest->processId, largest->devId, largest->memSize);
			drop[static_cast<std::size_t>(largest - &*begin)] = false;
		}
	}
	std::size_t kept = first;
	for (std::size_t i = first; i < psInfoList.size(); ++i) {
		if (!drop[i - first]) {
			if (kept != i) {
				psInfoList[kept] = std::move(psInfoList[i]);
			}
			++kept;
		}
	}
	psInfoList.erase(psInfoList.begin() + static_cast<std::ptrdiff_t>(kept), psInfoList.end());
}

/**
 * @brief Device memory of a device, for dropIdleRuntimeContexts().
 *
 * @param dev  Device to query.
 * @return Its device memory in KiB; 0 when it cannot be read.
 */
uint64_t cmdPs::deviceMemKiB(const devInfo *dev)
{
	uint64_t sizeBytes = 0;
	if (dev->dev->getMemory()->getMemorySize(&sizeBytes) != ZE_RESULT_SUCCESS) {
		return 0;
	}
	return sizeBytes / 1024;
}

/**
 * @brief Gets the process information status for the given device.
 *
 * @param dev       Device to query.
 * @param psInfoList Destination list; entries are appended.
 * @return ZE_RESULT_SUCCESS if process information was retrieved successfully.
 */
ze_result_t cmdPs::getProcessList(const devInfo *dev, std::vector<psInfo> &psInfoList)
{
	TRACING();
	ze_result_t result = ZE_RESULT_SUCCESS;
	std::vector<zes_process_state_t> processList;
	DBG("Running ps command on device {}\n", dev->index);
	process *ps = dev->dev->getProcess();
	if (ps == nullptr) {
		ERR("Error: Process pointer not found.\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}
	result = ps->getState(dev->zesDeviceHdl, &processList);
	buildPsInfoList(psInfoList, processList, dev->index, getCurrentProcessId());
	return result;
}

// ── EU proportional attribution ───────────────────────────────────────────────

/**
 * @brief Converts a scaled EU metric value to a 0–100 % float.
 *
 * @param raw         Raw value (euActive * scaleFactor).
 * @param scaleFactor Divisor; returns nullopt when zero or negative.
 * @return Clamped percentage, or nullopt when the metric is unavailable.
 */
static std::optional<float> euToPct(uint64_t raw, int scaleFactor) noexcept
{
	if (scaleFactor <= 0) {
		return std::nullopt;
	}
	return std::clamp(static_cast<float>(raw) / static_cast<float>(scaleFactor), 0.0F, 100.0F);
}

/**
 * @brief Sums all compute and render engine utilisation values from a raw engine map.
 *
 * Iterates the raw EngineUtilMap directly so that multiple compute or render
 * engine instances (e.g. "ccs" + "compute", or "compute/0" + "compute/1") are
 * summed rather than capped at the max — giving an accurate EU attribution
 * weight for processes that drive more than one EU-capable engine.
 *
 * @param engMap Raw per-engine utilisation from fdinfo::delta() for one process.
 * @return Total compute+render utilisation, or 0 when neither is present.
 */
static float euCapableSum(const fdinfo::EngineUtilMap &engMap) noexcept
{
	float sum = 0.0F;
	for (const auto &[name, pct] : engMap) {
		// Strip instance suffix (e.g. "compute/0" -> "compute") before classifying.
		const std::string_view base{name.data(), std::min(name.find('/'), name.size())};
		if (base == "ccs" || base == "compute" || base == "rcs" || base == "render") {
			sum += pct;
		}
	}
	return sum;
}

/**
 * @brief Returns the compute+render EU attribution weight for one process.
 *
 * @param pid     Process ID to look up.
 * @param utilMap Per-process engine utilisation from fdinfo::delta().
 * @return Sum of compute+render utilisation in percent, or 0 if not found.
 */
static float euCapableActivity(uint32_t pid, const fdinfo::PidUtilMap &utilMap) noexcept
{
	const auto it = utilMap.find(pid);
	return it != utilMap.end() ? euCapableSum(it->second) : 0.0F;
}

/**
 * @brief Applies device-level EU active/stall % to processes proportionally.
 *
 * Attribution weight is the process's share of compute+render engine activity
 * (from fdinfo) relative to the device-wide total. Processes with no visible
 * fdinfo data retain euActive/euStall = nullopt (shown as N/A).
 *
 * @param procs   Processes to annotate in-place.
 * @param utilMap Per-process engine utilisation from fdinfo::delta().
 * @param eu      Device-level EU metrics from L0 ZET.
 */
static void applyEuProportional(std::span<psInfo> procs, const fdinfo::PidUtilMap &utilMap, const EuMetricsData &eu)
{
	const auto devActive = euToPct(eu.euActive, eu.scaleFactor);
	const auto devStall = euToPct(eu.euStall, eu.scaleFactor);

	// Total compute+render activity across all processes visible in fdinfo.
	// Summed from raw engine entries so multi-instance engines are not capped.
	// Copy/media engines excluded — they do not drive EU execution.
	const float totalActivity = std::accumulate(utilMap.begin(), utilMap.end(), 0.0F,
												[](float s, const auto &kv) { return s + euCapableSum(kv.second); });
	if (totalActivity <= 0.0F) {
		return;
	}

	for (auto &proc : procs) {
		const float procActivity = euCapableActivity(proc.processId, utilMap);
		if (procActivity <= 0.0F) {
			continue;
		}

		const float share = procActivity / totalActivity;
		if (devActive) {
			proc.util.euActive = *devActive * share;
		}
		if (devStall) {
			proc.util.euStall = *devStall * share;
		}
	}
}

/**
 * @brief Marks processes as EU-available and distributes device EU metrics.
 *
 * Sets euAvailable on every entry in @p procs, then proportionally attributes
 * the device-level EU metrics.  No-op when @p maybeEu is empty.
 *
 * @param procs   Device-bounded process span to annotate.
 * @param maybeEu Device EU metrics, or empty if collection failed.
 * @param utilMap Per-process engine utilisation for attribution weights.
 */
void applyDeviceEu(std::span<psInfo> procs, const std::optional<EuMetricsData> &maybeEu,
				   const fdinfo::PidUtilMap &utilMap)
{
	if (!maybeEu) {
		return;
	}
	for (auto &proc : procs) {
		proc.euAvailable = true;
	}
	applyEuProportional(procs, utilMap, *maybeEu);
}

/**
 * @brief Collects device-level EU active/stall metrics via L0 ZET.
 *
 * On multi-tile devices the per-tile samples are averaged so the result
 * represents whole-device EU utilization rather than tile 0 only.
 *
 * @param dev Device to sample.
 * @return Aggregated EU metrics, or nullopt when unavailable (no root, etc.).
 */
static std::optional<EuMetricsData> collectEuMetrics(const devInfo &dev)
{
	metric *m = dev.dev->getMetric();
	if (m == nullptr || dev.deviceHdl == nullptr) {
		return std::nullopt;
	}

	std::vector<EuMetricsData> vec;
	if (m->getEuActiveStallIdle(dev.deviceHdl, dev.dev->getDriverHandle(), vec) != ZE_RESULT_SUCCESS || vec.empty()) {
		return std::nullopt;
	}
	if (vec.size() == 1) {
		return vec[0];
	}
	// Multi-tile: average EU% across tiles (each entry is that tile's utilisation fraction).
	EuMetricsData agg = vec[0];
	for (std::size_t i = 1; i < vec.size(); ++i) {
		agg.euActive += vec[i].euActive;
		agg.euStall += vec[i].euStall;
		agg.euIdle += vec[i].euIdle;
	}
	const auto n = static_cast<uint64_t>(vec.size());
	agg.euActive /= n;
	agg.euStall /= n;
	agg.euIdle /= n;
	return agg;
}

namespace {

using PsCmdMap = std::unordered_map<psCmdType, psCmdStruct>;

/// Clears @p cmds and declares ps' options on @p sub, bound into it. run() and needs() share it.
void declareOptions(CLI::App &sub, PsCmdMap &cmds)
{
	for (auto &[k, v] : cmds) {
		v.enabled = false;
		v.val.clear();
	}
	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", cmds[psCmdType::PS_JSON].enabled, "Print result in JSON format");
	sub.add_flag("-a,--all", cmds[psCmdType::PS_ALL].enabled,
				 "Also list idle runtime contexts a multi-GPU process holds on GPUs it is not using");
	sub.add_option("-d,--device,--id", cmds[psCmdType::PS_DEVICE].val,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1)")
		->each([&cmds](const std::string &) { cmds[psCmdType::PS_DEVICE].enabled = true; });
	sub.add_flag("--timestamp", cmds[psCmdType::PS_TIMESTAMP].enabled, "Prepend ISO-8601 UTC timestamp to the output");
	sub.add_option("--metrics", cmds[psCmdType::PS_METRICS].val, "Metric groups to show: mem,engines,eu (default: all)")
		->each([&cmds](const std::string &) { cmds[psCmdType::PS_METRICS].enabled = true; });
}

} // namespace

/**
 * @brief ps reads the EU metrics of every device for its EU columns, unless --metrics leaves them out.
 *
 * @param[in] cmdArgs  argv tokens after the subcommand name.
 *
 * @retval {.driver = DriverMode::None}  @p cmdArgs does not parse, or --metrics is invalid; run() reports why.
 * @retval {}  --metrics leaves out eu: Sysman alone lists the processes.
 * @retval {.driver = DriverMode::NoEngines}  Otherwise.
 */
CommandPlan cmdPs::needs(std::span<char *const> cmdArgs) const
{
	PsCmdMap parsed = psCmds;
	CLI::App sub;
	declareOptions(sub, parsed);
	if (!parsesCleanly(sub, cmdArgs)) {
		return {.driver = DriverMode::None};
	}
	if (parsed[psCmdType::PS_METRICS].enabled) {
		const auto groups = parseMetricGroups(parsed[psCmdType::PS_METRICS].val);
		if (!groups) {
			return {.driver = DriverMode::None};
		}
		if (!hasGroup(*groups, PsMetricGroup::Eu)) {
			return {};
		}
	}
	return {.driver = DriverMode::NoEngines};
}

namespace {

/** One sample of the processes on the selected devices. */
struct ProcessSample
{
	ze_result_t status{};
	nlohmann::ordered_json procs = nlohmann::ordered_json::array(); ///< device_util_by_proc_list, narrowed
};

/**
 * @brief Samples the processes of @p deviceList over one PS_SAMPLE_WINDOW.
 *
 * @param[in] deviceList  The devices to list processes of.
 * @param[in] gpuPciAddrs Every GPU listed, to tell idle runtime contexts apart.
 * @param[in] showAll     Keep idle runtime contexts (--all).
 * @param[in] groups      The column groups shown; EU is sampled only when they include eu.
 *
 * @retval {ZE_RESULT_SUCCESS, procs} The processes, each narrowed to @p groups.
 * @retval {error, {}}                The first error listing a device's processes.
 */
[[nodiscard]] ProcessSample collectProcesses(const std::vector<devInfo> &deviceList,
											 const std::unordered_set<std::string> &gpuPciAddrs, bool showAll,
											 PsMetricGroup groups)
{
	std::vector<psInfo> psInfoList;
	const bool sampleEu = hasGroup(groups, PsMetricGroup::Eu);
	// -- Phase 1: take the fdinfo before-snapshot --
	// One /proc walk serves every device: each walk reads every process's fds, so a
	// walk per device would repeat that for each GPU.
	const fdinfo::DeviceSnapshots fdBefore = fdinfo::captureAll();

	const ProcessFacts processFacts{gpuPciAddrs};

	// -- Phase 2: measurement window --
	xpum::watchdog::sleepFor(PS_SAMPLE_WINDOW);
	const fdinfo::DeviceSnapshots fdAfterAll = fdinfo::captureAll();

	// -- Phase 3a: collect processes, apply fdinfo deltas (sequential) --
	// Only startIdx/count/utilMap are carried forward to Phase 3c.
	struct DevData
	{
		std::size_t startIdx;
		std::size_t count; ///< Number of psInfo entries added for this device.
		fdinfo::PidUtilMap utilMap;
	};
	std::vector<DevData> devData;
	devData.reserve(deviceList.size());

	ze_result_t firstError = ZE_RESULT_SUCCESS;
	for (std::size_t i = 0; i < deviceList.size(); ++i) {
		const auto &dev = deviceList[i];

		const std::size_t startIdx = psInfoList.size();
		const auto devResult = cmdPs::getProcessList(&dev, psInfoList);
		if (isFatalPsError(devResult) && firstError == ZE_RESULT_SUCCESS) {
			firstError = devResult;
		}

		const std::string pci = devPciAddr(dev);
		const auto &fdBeforeDev = fdinfo::snapshotsFor(fdBefore, pci);
		const auto &fdAfter = fdinfo::snapshotsFor(fdAfterAll, pci);
		if (!showAll) {
			cmdPs::dropIdleRuntimeContexts(psInfoList, startIdx, fdBeforeDev, fdAfter, processFacts,
										   cmdPs::deviceMemKiB(&dev));
		}
		const std::size_t count = psInfoList.size() - startIdx;
		auto utilMap = fdinfo::delta(fdBeforeDev, fdAfter);

		// Store per-process engine utilisation and fill missing engines bitmask.
		std::span<psInfo> devProcs = std::span{psInfoList}.subspan(startIdx, count);
		for (auto &proc : devProcs) {
			if (const auto it = utilMap.find(proc.processId); it != utilMap.end()) {
				proc.util = fdinfo::toProcUtil(it->second);
			}
			if (proc.engines == 0) {
				for (const auto &snap : fdAfter) {
					if (snap.pid == proc.processId) {
						proc.engines = fdinfo::enginesFromSnapshot(snap);
						break;
					}
				}
			}
		}

		devData.push_back({startIdx, count, std::move(utilMap)});
	}

	// -- Phase 3b: EU collection in parallel across devices --
	// HAL serialises same-device access via per-device mutexes and the
	// global metricMutex guards euMetricDisabledDevices, so different devices
	// can collect concurrently.  Total wall-clock cost is
	// max(EU_MONITOR_PERIOD) about 100 ms regardless of device count.
	// Skipped when --metrics leaves out eu: the OA stream is opened only for what is shown.
	std::vector<std::future<std::optional<EuMetricsData>>> euFutures;
	euFutures.reserve(deviceList.size());
	for (const auto &dev : deviceList) {
		if (sampleEu) {
			euFutures.push_back(std::async(std::launch::async, collectEuMetrics, std::cref(dev)));
		}
	}

	// -- Phase 3c: apply EU proportional attribution --
	for (std::size_t i = 0; i < euFutures.size(); ++i) {
		const auto maybeEu = euFutures[i].get();
		// Span is bounded to this device's entries only; an unbounded subspan
		// would let the same-PID cross-device overwrite a later device's rows.
		std::span<psInfo> devProcs = std::span{psInfoList}.subspan(devData[i].startIdx, devData[i].count);
		applyDeviceEu(devProcs, maybeEu, devData[i].utilMap);
	}

	if (firstError != ZE_RESULT_SUCCESS) {
		DBG("Failed to get process information. Returned with error: {}\n", firstError);
		return {.status = firstError, .procs = {}};
	}
	ProcessSample sample{};
	for (const auto &proc : psInfoList) {
		sample.procs.push_back(cmdPs::selectMetricGroups(proc, groups));
	}
	return sample;
}

} // namespace

/**
 * @brief Executes the ps run.
 *
 * @return int Returns 0 on success.
 */
int cmdPs::run(arg_struct *args)
{
	TRACING();
	std::vector<devInfo> deviceList;

	CLI::App sub{"List running GPU processes", "ps"};
	declareOptions(sub, psCmds);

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

	PsMetricGroup groups = PsMetricGroup::All;
	if (psCmds[psCmdType::PS_METRICS].enabled) {
		const auto parsed = parseMetricGroups(psCmds[psCmdType::PS_METRICS].val);
		if (!parsed) {
			ERR("Invalid --metrics '{}': give one or more of mem, engines, eu, separated by commas\n",
				psCmds[psCmdType::PS_METRICS].val);
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		groups = *parsed;
	}

	auto result = args->sm.findDevice(psCmds[psCmdType::PS_DEVICE].val.c_str(), &deviceList);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'.\n", psCmds[psCmdType::PS_DEVICE].val.c_str());
		return result;
	}

	// Idle runtime contexts are told apart by the other GPUs a process holds, so
	// count every GPU listed, not only the ones --device selected.
	std::vector<devInfo> allDevices;
	if (psCmds[psCmdType::PS_DEVICE].enabled && args->sm.findDevice("", &allDevices) != ZE_RESULT_SUCCESS) {
		allDevices.clear();
	}
	const std::unordered_set<std::string> gpuPciAddrs =
		devPciAddrs(psCmds[psCmdType::PS_DEVICE].enabled ? allDevices : deviceList);

	// Captured before the first fdinfo walk, so it marks when sampling started, not the end of
	// the 200 ms window.
	std::optional<std::string> ts;
	if (psCmds[psCmdType::PS_TIMESTAMP].enabled) {
		ts = formatTimestamp(std::chrono::system_clock::now());
	}

	nlohmann::ordered_json jsonObj;
	if (deviceList.empty()) {
		jsonObj["error"] = "device not found";
		jsonObj["errno"] = ZE_RESULT_ERROR_UNINITIALIZED;
	} else {
		auto sample = collectProcesses(deviceList, gpuPciAddrs, psCmds[psCmdType::PS_ALL].enabled, groups);
		if (sample.status != ZE_RESULT_SUCCESS) {
			return sample.status;
		}
		jsonObj["device_util_by_proc_list"] = std::move(sample.procs);
	}

	printOutput(jsonObj, psCmds[psCmdType::PS_JSON].enabled, ts, groups);

	return result;
}

/**
 * @brief Formats a time point as an ISO-8601 UTC timestamp with millisecond precision.
 *
 * @param[in] timePoint Time to format.
 *
 * @retval std::string Timestamp such as "2026-09-10T14:32:01.123Z".
 */
std::string cmdPs::formatTimestamp(std::chrono::system_clock::time_point timePoint)
{
	return xpum::compat::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::floor<std::chrono::milliseconds>(timePoint));
}

/**
 * @brief Prints the ps result, optionally prefixed with a timestamp.
 *
 * In text mode the timestamp is a standalone line before the table; in JSON
 * mode it is the leading "timestamp" key and no text line is printed.
 *
 * @param[in] jsonObj   Collected process list or error object.
 * @param[in] json      Print JSON instead of the text table.
 * @param[in] timestamp Timestamp to emit, or std::nullopt for none.
 */
void cmdPs::printOutput(const nlohmann::ordered_json &jsonObj, bool json, const std::optional<std::string> &timestamp,
						PsMetricGroup groups)
{
	nlohmann::ordered_json out;
	if (timestamp && json) {
		out["timestamp"] = *timestamp;
		out.update(jsonObj);
	} else {
		out = jsonObj;
	}

	if (timestamp && !json) {
		PRINT("{}\n", *timestamp);
	}

	std::unique_ptr<Printer> printer;
	if (json) {
		printer = std::make_unique<JsonPrinter>();
	} else {
		printer = std::make_unique<PsTextPrinter>(groups);
	}
	printer->print(&out);
}

/**
 * @brief Reads a --metrics list.
 *
 * @param[in] list Comma-separated group names: mem, engines, eu.
 *
 * @retval groups  The groups named.
 * @retval nullopt A name is unknown, or none is given.
 */
std::optional<PsMetricGroup> cmdPs::parseMetricGroups(std::string_view list)
{
	PsMetricGroup groups = PsMetricGroup::None;
	for (const auto part : list | std::views::split(',')) {
		const std::string_view name{part.begin(), part.end()};
		if (name == "mem") {
			groups = groups | PsMetricGroup::Mem;
		} else if (name == "engines") {
			groups = groups | PsMetricGroup::Engines;
		} else if (name == "eu") {
			groups = groups | PsMetricGroup::Eu;
		} else {
			return std::nullopt;
		}
	}
	if (groups == PsMetricGroup::None) {
		return std::nullopt;
	}
	return groups;
}

/**
 * @brief Keeps the fields of one process's JSON entry that belong to the selected groups.
 *
 * The identity fields (process_id, process_name, type, device_id, engines) are always kept.
 *
 * @param[in] proc   One entry of device_util_by_proc_list.
 * @param[in] groups The groups to keep.
 *
 * @retval object The entry without the fields of the groups not selected.
 */
nlohmann::ordered_json cmdPs::selectMetricGroups(const nlohmann::ordered_json &proc, PsMetricGroup groups)
{
	static constexpr std::array<std::pair<std::string_view, PsMetricGroup>, 11> groupOfKey{{
		{"shared_mem_size", PsMetricGroup::Mem},
		{"mem_size", PsMetricGroup::Mem},
		{"compute_pct", PsMetricGroup::Engines},
		{"render_pct", PsMetricGroup::Engines},
		{"media_pct", PsMetricGroup::Engines},
		{"video_pct", PsMetricGroup::Engines},
		{"video_enhancement_pct", PsMetricGroup::Engines},
		{"copy_pct", PsMetricGroup::Engines},
		{"eu_available", PsMetricGroup::Eu},
		{"eu_active_pct", PsMetricGroup::Eu},
		{"eu_stall_pct", PsMetricGroup::Eu},
	}};
	nlohmann::ordered_json out = proc;
	for (const auto &[key, group] : groupOfKey) {
		if (!hasGroup(groups, group)) {
			out.erase(std::string{key});
		}
	}
	return out;
}
