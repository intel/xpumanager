/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef HAL_FWUPD_AMC_PREFETCH_H
#define HAL_FWUPD_AMC_PREFETCH_H

#include <cstdint>
#include <string>

/** What a prefetch reads from a card's AMC ahead of the per-device queries. */
enum class AmcPrefetch : std::uint8_t
{
	Version,	   ///< The AMC firmware version only
	Fru,		   ///< The FRU table only: serial number, part number and TDP
	VersionAndFru, ///< The version and the FRU table
};

/** One card to read ahead. */
struct AmcPrefetchRequest
{
	std::string gpuBdf; ///< PCI BDF string of the GPU the AMC belongs to
	AmcPrefetch what;
};

#endif // HAL_FWUPD_AMC_PREFETCH_H
