/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CMD_PS_H
#define _CMD_PS_H

#include "cmds.h"
#include "printer.h"
#include "proc_fdinfo.h"
#include <metric.h>
#include <os.h>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

/// Column groups ps shows, chosen with --metrics. PID, command, type and device are always shown.
enum class PsMetricGroup : uint8_t
{
	None = 0x00,
	Mem = 0x01,		///< SHR and MEM
	Engines = 0x02, ///< Per-engine utilisation
	Eu = 0x04,		///< EU active and stall
	All = 0x07,
};

constexpr PsMetricGroup operator|(PsMetricGroup a, PsMetricGroup b) noexcept
{
	return static_cast<PsMetricGroup>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

constexpr bool hasGroup(PsMetricGroup groups, PsMetricGroup group) noexcept
{
	return (static_cast<uint8_t>(groups) & static_cast<uint8_t>(group)) != 0;
}

class PsTextPrinter : public TextPrinter
{
public:
	explicit PsTextPrinter(PsMetricGroup shown = PsMetricGroup::All);
	void print(nlohmann::ordered_json *jsonObj) override;
	void printDeviceInfo(nlohmann::ordered_json *jsonObj);

private:
	PsMetricGroup groups;
};

enum psCmdType
{
	PS_HELP,
	PS_JSON,
	PS_DEVICE,
	PS_ALL,
	PS_TIMESTAMP,
	PS_METRICS,
};

struct psInfo;

/// Per-PID facts dropIdleRuntimeContexts() reads from /proc, read once per run and shared
/// by every device's call.  Safe to share across smi's per-device tasks.
class ProcessFacts
{
public:
	explicit ProcessFacts(std::unordered_set<std::string> gpuPciAddrs, std::string procRoot = "/proc");
	[[nodiscard]] uint32_t drmDeviceCount(uint32_t pid) const;
	[[nodiscard]] std::optional<uint64_t> ageNs(uint32_t pid) const;

private:
	template <typename T, typename Read>
	T cached(std::unordered_map<uint32_t, T> &cache, uint32_t pid, Read read) const;

	std::unordered_set<std::string> gpuPciAddrs_;
	std::string procRoot_;
	mutable std::mutex mutex_;
	mutable std::unordered_map<uint32_t, uint32_t> drmDeviceCounts_;
	mutable std::unordered_map<uint32_t, std::optional<uint64_t>> agesNs_;
};

class cmdPs : public cmds
{

public:
	cmdPs() { name = "ps"; };
	~cmdPs(){};
	void help(HELP helpType = FULL_HELP);
	int run(arg_struct *args);
	static ze_result_t getProcessList(const devInfo *dev, std::vector<psInfo> &psInfoList);
	static void buildPsInfoList(std::vector<psInfo> &psInfoList, const std::vector<zes_process_state_t> &processList,
								uint32_t devIndex, uint32_t selfPid);
	static void dropIdleRuntimeContexts(std::vector<psInfo> &psInfoList, std::size_t first,
										const std::vector<fdinfo::ProcessSnapshot> &before,
										const std::vector<fdinfo::ProcessSnapshot> &after,
										const ProcessFacts &processFacts, uint64_t deviceMemKiB);
	[[nodiscard]] static uint64_t deviceMemKiB(const devInfo *dev);
	[[nodiscard]] static std::string formatTimestamp(std::chrono::system_clock::time_point timePoint);
	static void printOutput(const nlohmann::ordered_json &jsonObj, bool json,
							const std::optional<std::string> &timestamp, PsMetricGroup groups = PsMetricGroup::All);
	[[nodiscard]] static std::optional<PsMetricGroup> parseMetricGroups(std::string_view list);
	[[nodiscard]] static nlohmann::ordered_json selectMetricGroups(const nlohmann::ordered_json &proc,
																   PsMetricGroup groups);

protected:
	[[nodiscard]] CommandPlan needs(std::span<char *const> cmdArgs) const override;
};

/// Most an idle runtime context keeps a GPU's engines busy, as a share of time: during
/// the sampling window, and over the process's life (busy time over its age).  Next to
/// another busy client, xe charges an idle context about 0.05% (measured on 0x674f
/// beside vLLM), and setup leaves about 2 ms; a light workload that did not submit
/// during the short window still shows its earlier work as a higher lifetime share.
inline constexpr double IDLE_CONTEXT_MAX_BUSY_FRACTION = 0.01;

/// Least lifetime busy time on a device for dropIdleRuntimeContexts() to keep a process
/// there when every process on that device looks idle, so an idle model server stays
/// listed.  Far above the ~2 ms of setup an idle runtime context does (measured on
/// 0x674f), so a GPU holding only setup-only contexts still lists none of them.
inline constexpr uint64_t FALLBACK_MIN_LIFETIME_BUSY_NS = 1'000'000'000;

/// Least lifetime busy time on a device for that fallback, as a share of the process's age,
/// when that is more than FALLBACK_MIN_LIFETIME_BUSY_NS.  Twice the ~0.05% xe charges an
/// idle context next to a busy client, which grows with age: about 1.8 s an hour, so a
/// long-lived idle context would otherwise pass the fixed minimum once the GPU's worker exits.
inline constexpr double FALLBACK_MIN_LIFETIME_BUSY_FRACTION = 0.001;

/// Least share of a GPU's device memory a process holds there for dropIdleRuntimeContexts()
/// to keep it listed however idle it is: a process holding that much VRAM matters to the
/// user, as an idle model server loaded next to another workload does.  Far above the
/// ~20 MiB an idle runtime context reserves on each GPU.
inline constexpr double ALWAYS_LIST_MIN_MEM_FRACTION = 0.10;

using psSubCmdFunc = ze_result_t (cmdPs::*)(devInfo *d, nlohmann::ordered_json *jsonObj);

struct psCmdStruct
{
	psSubCmdFunc func{nullptr};
	bool enabled{false};
	std::string val{};
};

struct psSubCmdStruct
{
	int type;
	psCmdStruct func;
};

struct psInfo
{
	uint32_t processId;
	std::string commandName;
	uint32_t devId;
	uint64_t engines;
	uint64_t sharedSize;
	uint64_t memSize;
	ProcUtil util;		///< Per-engine % from fdinfo; euActive/euStall filled separately
	bool euAvailable{}; ///< True when collectEuMetrics succeeded for this device
};

void to_json(nlohmann::ordered_json &jsonObj, const psInfo &procInfo);

/// Marks every entry in @p procs as EU-available and distributes device EU metrics
/// proportionally across them.  No-op when @p maybeEu is empty (collection failed).
void applyDeviceEu(std::span<psInfo> procs, const std::optional<EuMetricsData> &maybeEu,
				   const fdinfo::PidUtilMap &utilMap);

/// Returns true when @p r is a real failure that should abort ps enumeration.
/// ZE_RESULT_ERROR_UNSUPPORTED_FEATURE is not fatal: sysman-only devices return
/// it for process enumeration and should not suppress results from other devices.
[[nodiscard]] inline bool isFatalPsError(ze_result_t r) noexcept
{
	return r != ZE_RESULT_SUCCESS && r != ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/// Classify the engines bitmask into a display type string, matching nvtop's
/// "Compute" / "Graphic" / "Media" / "Copy" terminology.
[[nodiscard]] inline std::string_view engineType(uint64_t engines) noexcept
{
	const bool gfx = (engines & (static_cast<uint64_t>(ZES_ENGINE_TYPE_FLAG_3D) |
								 static_cast<uint64_t>(ZES_ENGINE_TYPE_FLAG_RENDER))) != 0ULL;
	const bool cmp = (engines & static_cast<uint64_t>(ZES_ENGINE_TYPE_FLAG_COMPUTE)) != 0ULL;
	const bool med = (engines & static_cast<uint64_t>(ZES_ENGINE_TYPE_FLAG_MEDIA)) != 0ULL;
	const bool dma = (engines & static_cast<uint64_t>(ZES_ENGINE_TYPE_FLAG_DMA)) != 0ULL;
	const int n = static_cast<int>(gfx) + static_cast<int>(cmp) + static_cast<int>(med) + static_cast<int>(dma);
	if (n > 1) {
		return "Mixed";
	}
	if (cmp) {
		return "Compute";
	}
	if (gfx) {
		return "Graphic";
	}
	if (med) {
		return "Media";
	}
	if (dma) {
		return "Copy";
	}
	return "-";
}

/**
 * @brief Classify a process for display as a single-letter or short type code.
 *
 * Engines are checked in the order compute, graphics, media, copy, other, so a process
 * that uses several is reported as the first that matches. A process that names no
 * engine but holds device or shared memory is reported as compute.
 *
 * @param[in] engines       Engine-type flag mask from the driver.
 * @param[in] memSizeKiB    Device memory held by the process, in KiB.
 * @param[in] sharedSizeKiB Shared memory held by the process, in KiB.
 *
 * @retval "C"     Compute engine in use, or memory held with no engine named.
 * @retval "G"     Render or 3D engine in use.
 * @retval "M"     Media engine in use.
 * @retval "DMA"   Copy engine in use.
 * @retval "Other" Only an engine of another kind in use.
 * @retval "N/A"   No engine named and no memory held.
 */
[[nodiscard]] inline std::string_view processTypeFromEngines(uint64_t engines, uint64_t memSizeKiB,
															 uint64_t sharedSizeKiB) noexcept
{
	const auto uses = [engines](zes_engine_type_flag_t flag) {
		return (engines & static_cast<uint64_t>(flag)) != 0ULL;
	};
	if (uses(ZES_ENGINE_TYPE_FLAG_COMPUTE)) {
		return "C";
	}
	if (uses(ZES_ENGINE_TYPE_FLAG_RENDER) || uses(ZES_ENGINE_TYPE_FLAG_3D)) {
		return "G";
	}
	if (uses(ZES_ENGINE_TYPE_FLAG_MEDIA)) {
		return "M";
	}
	if (uses(ZES_ENGINE_TYPE_FLAG_DMA)) {
		return "DMA";
	}
	if (uses(ZES_ENGINE_TYPE_FLAG_OTHER)) {
		return "Other";
	}
	if (memSizeKiB > 0 || sharedSizeKiB > 0) {
		return "C";
	}
	return "N/A";
}

#endif
