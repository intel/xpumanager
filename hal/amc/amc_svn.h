/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef __AMC_SVN_H
#define __AMC_SVN_H

#include <cstdint>
#include <span>
#include <vector>

/**
 * @brief Security revision number (SVN) state of an AMC, from its GetFirmwareParameters response
 *
 * The SVN is the lowest security revision of firmware the AMC accepts (DSP0267 section 12.19). It is
 * pending when the AMC reports it as not yet at the level of the firmware it runs.
 */
enum class amcSvnState
{
	Unsupported, // The AMC, or every component of it, does not support SVN update requests
	Latest,		 // Every component that supports SVN update requests is at the latest level
	Pending		 // At least one component's SVN is not at the latest level
};

/**
 * @brief One ComponentParameterTable entry of a GetFirmwareParameters response (DSP0267 Table 19)
 */
struct amcFwParamComp
{
	uint16_t classification = 0;
	uint16_t identifier = 0;
	uint8_t classificationIndex = 0;
	uint32_t capabilities = 0; // CapabilitiesDuringUpdate of the component
};

/**
 * @brief The capabilities and components of a GetFirmwareParameters response (DSP0267 Tables 18 and 19)
 *
 * Read for the SVN decisions only, independently of the version strings: a component's version string may
 * be empty, of any string type, or the FD may report no firmware-class component at all, and its SVN
 * capabilities still count.
 */
struct amcFwParamTable
{
	bool headerValid = false;	 // Success completion code and a whole fixed header
	uint32_t fdCapabilities = 0; // FD CapabilitiesDuringUpdate (Table 18), when headerValid
	uint16_t componentCount = 0; // ComponentCount the FD reported
	std::vector<amcFwParamComp> comps;
	bool complete = false; // Every one of componentCount entries was read whole
};

[[nodiscard]] amcFwParamTable amcParseFwParamTable(std::span<const uint8_t> payload);
[[nodiscard]] std::vector<amcFwParamComp> amcPendingSvnComps(const amcFwParamTable &table);
[[nodiscard]] amcSvnState amcSvnStateOf(const amcFwParamTable &table);

#endif // __AMC_SVN_H
