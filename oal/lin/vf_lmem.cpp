/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "vf_lmem.h"

#include <file_io.h>
#include <limits>
#include <sstream>

#define BYTES_PER_MIB (1024ULL * 1024ULL)

uint64_t parseVramMgrBuddyFree(const std::string &vramMgrText)
{
	std::istringstream lines(vramMgrText);
	std::string line;

	while (std::getline(lines, line)) {
		if (line.find("chunk_size") == std::string::npos) {
			continue;
		}
		const size_t freePos = line.find("free:");
		if (freePos == std::string::npos) {
			continue;
		}
		const size_t valueStart = line.find_first_of("0123456789", freePos);
		if (valueStart == std::string::npos) {
			return 0;
		}
		const size_t valueEnd = line.find_first_not_of("0123456789", valueStart);
		uint64_t value = 0;
		try {
			value = std::stoull(line.substr(valueStart, valueEnd - valueStart));
		} catch (const std::exception &) {
			return 0;
		}
		// drm_buddy_print() reports the free figure in MiB
		if (value > std::numeric_limits<uint64_t>::max() / BYTES_PER_MIB) {
			return 0;
		}
		return value * BYTES_PER_MIB;
	}
	return 0;
}

uint64_t vfLmemBudget(uint64_t freeVram, uint64_t reclaimable, uint64_t pfSpare, uint64_t alignment)
{
	const uint64_t spare = pfSpare > VF_LMEM_MIN_PF_SPARE_BYTES ? pfSpare : VF_LMEM_MIN_PF_SPARE_BYTES;
	const uint64_t free = freeVram > std::numeric_limits<uint64_t>::max() - reclaimable
							  ? std::numeric_limits<uint64_t>::max()
							  : freeVram + reclaimable;
	uint64_t avail = free > spare ? free - spare : 0;
	if (alignment != 0) {
		avail -= avail % alignment;
	}
	return avail;
}

bool checkVfLmemBudget(const std::vector<uint64_t> &sizes, uint64_t budget, std::string &error)
{
	std::ostringstream msg;
	uint64_t total = 0;
	bool overflow = false;

	if (budget == 0) {
		error = "No device memory is available for virtual GPUs.";
		return false;
	}

	for (size_t index = 0; index < sizes.size(); index++) {
		if (sizes[index] > budget) {
			msg << "Virtual GPU " << index + 1 << " requests " << sizes[index] / BYTES_PER_MIB << " MiB but only "
				<< budget / BYTES_PER_MIB << " MiB is available for virtual GPUs.";
			error = msg.str();
			return false;
		}
		if (total > std::numeric_limits<uint64_t>::max() - sizes[index]) {
			overflow = true;
		} else {
			total += sizes[index];
		}
	}

	if (overflow || total > budget) {
		msg << "Total requested memory ";
		if (overflow) {
			msg << "is too large";
		} else {
			msg << total / BYTES_PER_MIB << " MiB";
			if (sizes.size() > 1) {
				msg << " (";
				for (size_t index = 0; index < sizes.size(); index++) {
					msg << (index == 0 ? "" : " + ") << sizes[index] / BYTES_PER_MIB;
				}
				msg << ")";
			}
			msg << " exceeds the " << budget / BYTES_PER_MIB << " MiB available for virtual GPUs by "
				<< (total - budget) / BYTES_PER_MIB << " MiB";
		}
		msg << ".";
		if (!sizes.empty()) {
			const uint64_t maxEqual = budget / sizes.size() / (2 * BYTES_PER_MIB) * 2;
			msg << " The largest equal size for " << sizes.size() << " virtual GPUs is " << maxEqual << " MiB each.";
		}
		error = msg.str();
		return false;
	}
	return true;
}

bool SriovConfigTransaction::set(const std::string &path, const std::string &value)
{
	std::string original;
	int error = readFile(path, original);
	if (error == 0 && original == value) {
		return true;
	}
	if (error == 0) {
		error = writeFile(path, value);
	}
	if (error != 0) {
		lastFailedPath = path;
		lastFailedValue = value;
		lastFailedErrno = error;
		return false;
	}
	changed.push_back({path, original});
	return true;
}

bool SriovConfigTransaction::rollbackTo(size_t mark)
{
	notRestored.clear();
	while (changed.size() > mark) {
		const Entry &entry = changed.back();
		if (writeFile(entry.path, entry.originalValue) != 0) {
			notRestored.push_back(entry.path);
		}
		changed.pop_back();
	}
	return notRestored.empty();
}

std::vector<size_t> vfLmemWriteOrder(const std::vector<uint64_t> &current, const std::vector<uint64_t> &requested)
{
	// A VF missing from current holds nothing, so any request for it is growth
	const auto grows = [&](size_t index) { return requested[index] > (index < current.size() ? current[index] : 0); };
	std::vector<size_t> order;
	order.reserve(requested.size());
	for (size_t index = 0; index < requested.size(); index++) {
		if (!grows(index)) {
			order.push_back(index);
		}
	}
	for (size_t index = 0; index < requested.size(); index++) {
		if (grows(index)) {
			order.push_back(index);
		}
	}
	return order;
}
