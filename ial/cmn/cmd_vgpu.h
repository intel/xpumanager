/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _CMD_VGPU_H
#define _CMD_VGPU_H

#include "cmds.h"
#include <os.h>
#include <osvf.h>
#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

enum vgpuCmdType
{
	VGPU_HELP,
	VGPU_JSON,
	VGPU_DEVICE,
	VGPU_PRECHECK,
	VGPU_CREATE,
	VGPU_REMOVE,
	VGPU_LIST,
	VGPU_NUMBER,
	VGPU_STATS,
	VGPU_LMEM,
	TOTAL_VGPU,
};

struct vgpuCmdStruct;

class cmdVgpu : public cmds
{
private:
	uint32_t requestedVfCount{0};
	std::vector<uint64_t> requestedVfLmem; // Bytes per VF, one entry per VF; empty if --lmem was not given

	static std::string trimWhitespace(const std::string &value);
	static bool parseDecimal(const std::string &digits, uint64_t max, uint64_t &value);
	static bool parseVgpuMemorySize(const std::string &token, const std::string &label, uint64_t &bytes,
									std::string &error);

public:
	cmdVgpu() { name = "vgpu"; };
	~cmdVgpu() {}
	void help(HELP helpType = FULL_HELP);
	ze_result_t precheck(devInfo *d);
	ze_result_t create(devInfo *d);
	ze_result_t remove(devInfo *d);
	ze_result_t listGpus(devInfo *d);
	ze_result_t stats(devInfo *d);
	int run(arg_struct *args);

	/**
	 * @brief Parses the -n value of `vgpu --create`.
	 *
	 * Accepts a positive whole number only; anything else (signs, decimals,
	 * trailing text, zero, overflow) is rejected with a message saying why.
	 *
	 * @param[in] arg The -n value as typed by the user.
	 * @param[out] count The number of virtual GPUs, set only on success.
	 * @param[out] error User-facing reason, set only on failure.
	 * @return true if @p arg is a valid virtual GPU count.
	 */
	static bool parseVgpuCount(const std::string &arg, uint32_t &count, std::string &error);

	/**
	 * @brief Parses the --lmem value of `vgpu --create` into per-VF sizes.
	 *
	 * @p arg is a comma-separated list of sizes in MiB, optionally suffixed with
	 * "M" or "MiB". A single value applies to every virtual GPU; otherwise there
	 * must be exactly @p vfCount values, the first for VF1. Every size must be a
	 * positive multiple of 2 MiB - sizes are never rounded.
	 *
	 * @param[in] arg The --lmem value as typed by the user.
	 * @param[in] vfCount The number of virtual GPUs being created.
	 * @param[out] sizes @p vfCount sizes in bytes, set only on success.
	 * @param[out] error User-facing reason, set only on failure.
	 * @return true if @p arg is valid for @p vfCount virtual GPUs.
	 */
	static bool parseVgpuMemoryList(const std::string &arg, uint32_t vfCount, std::vector<uint64_t> &sizes,
									std::string &error);

protected:
	[[nodiscard]] CommandPlan needs(std::span<char *const> cmdArgs) const override;
};

using vgpuSubCmdFunc = ze_result_t (cmdVgpu::*)(devInfo *d);

/**
 * @brief Builds the JSON representation of a vGPU (VF) list.
 *
 * Pure, hardware-independent serialization used by `vgpu -l --json`. Kept as a
 * free function so the JSON contract can be unit-tested without a live device.
 *
 * @param vfList List of virtual/physical function descriptors to serialize.
 * @return Ordered JSON object of shape {"vgpu_list": [ ... ]}.
 */
nlohmann::ordered_json buildVgpuListJson(const std::vector<DeviceSriovInfo> &vfList);

struct vgpuCmdStruct
{
	vgpuSubCmdFunc func{nullptr};
	bool enabled{false};
	std::string val{}; // NOLINT(readability-redundant-member-init)
	bool canRunOnIGPU{false};
	Privilege required{Privilege::NONE}; ///< What the option needs; see planFromOptions()
	DriverMode driver{DriverMode::None}; ///< Driver mode the option needs beyond the plan's
};

constexpr std::string_view vgpuCmdName(vgpuCmdType t) noexcept
{
	switch (t) {
	case vgpuCmdType::VGPU_PRECHECK:
		return "precheck";
	case vgpuCmdType::VGPU_CREATE:
		return "create";
	case vgpuCmdType::VGPU_REMOVE:
		return "remove";
	case vgpuCmdType::VGPU_LIST:
		return "list";
	case vgpuCmdType::VGPU_STATS:
		return "stats";
	default:
		return "";
	}
}

#endif
