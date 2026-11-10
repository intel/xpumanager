/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * VF LMEM budgeting and all-or-nothing SR-IOV provisioning helpers. Kept free of
 * device dependencies so the rules can be unit-tested against a scratch
 * directory standing in for sysfs/debugfs.
 */

#ifndef _VF_LMEM_H
#define _VF_LMEM_H

#include <cstdint>
#include <string>
#include <vector>

// Minimum LMEM the xe driver keeps back for the PF (pf_get_min_spare_lmem()).
#define VF_LMEM_MIN_PF_SPARE_BYTES (128ULL * 1024ULL * 1024ULL)

/**
 * @brief Parse the free VRAM figure the xe driver budgets VF LMEM against.
 *
 * The driver sizes VF quotas against the VRAM buddy allocator's free space
 * (xe_ttm_vram_get_avail()), printed in the VRAM manager debugfs entry as
 * "chunk_size: 4KiB, total: 28568MiB, free: 25447MiB, ...".
 *
 * @param[in] vramMgrText Contents of the VRAM manager debugfs entry
 * @return uint64_t Free VRAM in bytes, or 0 if the line is not present
 */
uint64_t parseVramMgrBuddyFree(const std::string &vramMgrText);

/**
 * @brief Compute the LMEM the driver will let VFs be provisioned with.
 *
 * Mirrors pf_query_max_lmem(): free VRAM less the PF spare (never less than the
 * driver minimum), aligned down. LMEM currently held by the VFs about to be
 * reprovisioned is added back, since the driver releases it before allocating.
 *
 * @param[in] freeVram Free VRAM in bytes
 * @param[in] reclaimable LMEM currently provisioned to the VFs being reprovisioned
 * @param[in] pfSpare PF spare LMEM as configured in the driver
 * @param[in] alignment VF LMEM quota alignment
 * @return uint64_t Bytes available for VF LMEM quotas
 */
uint64_t vfLmemBudget(uint64_t freeVram, uint64_t reclaimable, uint64_t pfSpare, uint64_t alignment);

/**
 * @brief Check requested per-VF LMEM sizes against the available budget.
 *
 * @param[in] sizes Requested LMEM per VF in bytes, index 0 is VF1
 * @param[in] budget Bytes available for VF LMEM quotas
 * @param[out] error User-facing explanation when the check fails
 * @return bool true if every VF and the total fit in the budget
 */
bool checkVfLmemBudget(const std::vector<uint64_t> &sizes, uint64_t budget, std::string &error);

/**
 * @brief Order in which to write VF LMEM quotas so a redistribution never runs
 * out of memory midway.
 *
 * The driver releases a VF's old quota before allocating its new one, but only
 * for that VF. Writing VFs whose quota shrinks (or stays the same) first frees
 * their memory before any VF that grows asks for more.
 *
 * @param[in] current LMEM each VF holds now in bytes, index 0 is VF1
 * @param[in] requested LMEM each VF should hold in bytes, same length as @p current
 * @return std::vector<size_t> Indices into @p requested: shrinking VFs first, then
 *         growing ones, each group in VF order
 */
std::vector<size_t> vfLmemWriteOrder(const std::vector<uint64_t> &current, const std::vector<uint64_t> &requested);

/**
 * @brief Records sysfs/debugfs writes so that a failed provisioning attempt can
 * restore every file it changed.
 */
class SriovConfigTransaction
{
public:
	/**
	 * @brief Save the current value of @p path, then write @p value to it.
	 *
	 * Nothing is written or recorded if @p path already holds @p value.
	 *
	 * @return bool true on success; on failure nothing was written to @p path
	 */
	bool set(const std::string &path, const std::string &value);

	/**
	 * @brief Restore every changed file, most recent first.
	 * @return bool true if every file was restored
	 */
	bool rollback() { return rollbackTo(0); }

	/** @brief A point to roll back to with rollbackTo(): the number of changes so far. */
	[[nodiscard]] size_t mark() const { return changed.size(); }

	/**
	 * @brief Restore the files changed since @p mark, most recent first, keeping earlier changes.
	 * @return bool true if every file was restored
	 */
	bool rollbackTo(size_t mark);

	/** @brief Path of the most recent set() that failed, empty if none did. */
	[[nodiscard]] const std::string &failedPath() const { return lastFailedPath; }

	/** @brief Value the most recent failed set() tried to write. */
	[[nodiscard]] const std::string &failedValue() const { return lastFailedValue; }

	/** @brief errno of the most recent set() that failed, 0 if unknown. */
	[[nodiscard]] int failedErrno() const { return lastFailedErrno; }

	/** @brief Paths that could not be restored by the last rollback(). */
	[[nodiscard]] const std::vector<std::string> &unrestoredPaths() const { return notRestored; }

private:
	struct Entry
	{
		std::string path;
		std::string originalValue;
	};
	std::vector<Entry> changed;
	std::string lastFailedPath;
	std::string lastFailedValue;
	int lastFailedErrno{0};
	std::vector<std::string> notRestored;
};

#endif
