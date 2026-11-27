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
 * The SVN is the lowest security revision of firmware the AMC accepts (DSP0267 section 12.19). An
 * update that delays the SVN update, as updatefw does, leaves it pending until it is committed.
 */
enum class amcSvnState
{
	Unsupported, // The AMC, or every component of it, does not support SVN update requests
	Latest,		 // Every component that supports SVN update requests is at the latest level
	Pending		 // At least one component's SVN is not at the latest level and can be committed
};

/**
 * @brief Outcome of committing the pending security revision numbers of an AMC
 */
enum class amcSvnCommit
{
	Committed,		   // UpdateSecurityRevision was accepted for every pending component
	AlreadyLatest,	   // No component had a pending SVN, so nothing was sent
	Unsupported,	   // The AMC does not support SVN update requests
	Busy,			   // The AMC is not in IDLE, e.g. a firmware update is in progress
	PendingActivation, // New firmware waits for the system reset that activates it; nothing was sent
	Failed			   // A command failed, the component table was unreadable, or the SVN stayed pending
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
	// A pending image waits for activation: the entry reports a PendingComponentVersionString or a
	// PendingComponentComparisonStamp, which DSP0267 sets only between ActivateFirmware and the activation
	bool pendingImage = false;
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

/**
 * @brief The package side of one component being updated, for amcPlanSvnDelay()
 */
struct amcSvnImage
{
	uint16_t classification = 0;
	uint16_t identifier = 0;
	bool supportsSvnUpdate = false; // ComponentOptions bit 3 of its image in the package (Table 6)
};

/**
 * @brief Components whose UpdateComponent requests the Security Revision Number Delayed Update
 */
struct amcSvnDelayPlan
{
	std::vector<uint16_t> delayed; // ComponentIdentifiers
	bool tableUnreadable = false;  // The FD's component table could not be read; see amcPlanSvnDelay()
};

[[nodiscard]] amcFwParamTable amcParseFwParamTable(std::span<const uint8_t> payload);
[[nodiscard]] const amcFwParamComp *amcFindFwParamComp(const amcFwParamTable &table, uint16_t classification,
													   uint16_t identifier);
[[nodiscard]] std::vector<amcFwParamComp> amcPendingSvnComps(const amcFwParamTable &table);
[[nodiscard]] amcSvnState amcSvnStateOf(const amcFwParamTable &table);
[[nodiscard]] amcSvnDelayPlan amcPlanSvnDelay(const amcFwParamTable &table, const std::vector<amcSvnImage> &images);
[[nodiscard]] uint32_t amcUpdateOptionFlags(bool forceUpdate, bool delaySvn);

#endif // __AMC_SVN_H
