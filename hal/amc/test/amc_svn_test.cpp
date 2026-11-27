/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

// Security revision number (SVN) state, delayed update and commit of an AMC (DSP0267), against a scripted AMC

#include "amc_simulator.h"
#include "pldm.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// debug.h (through pldm.h) defines INFO for logging, and doctest defines its own INFO(expr); the tests
// use neither, so the logging one is dropped before doctest is included
#undef INFO
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

namespace {

/**
 * @brief A card on a simulated AMC; the simulator stays reachable after the card takes ownership of it
 */
struct Card
{
	Card() : Card(std::make_unique<AmcSimulator>()) {}

	AmcSimulator *amc;
	pldm card;

private:
	explicit Card(std::unique_ptr<AmcSimulator> sim) : amc(sim.get()), card(std::move(sim), "0000:03:00.0")
	{
		// amclib's card lease starts this when it locks the bus; requests are refused without it
		card.mLeaseLimits.start();
		amcCollisionBudget().reset();
	}
};

} // namespace

namespace {

/**
 * @brief Number of PLDM for Firmware Update (DSP0267) requests with this command; GetFirmwareParameters
 *        shares its command code with GetTID of PLDM base, so the PLDM type is matched too
 */
size_t fwuCount(const AmcSimulator &amc, uint8_t cmd)
{
	size_t n = 0;
	for (const auto &r : amc.requests()) {
		n += (r.msgType == PLDM_OVER_MCTP && (r.pldmType & 0x3F) == PLDM_FIRMWARE_UPDATE && r.cmd == cmd) ? 1 : 0;
	}
	return n;
}

// CapabilitiesDuringUpdate of an AMC with SVN control (bit 9), and of components that support SVN update
// requests (bit 3) with the SVN at the latest level or pending (bit 4)
constexpr uint32_t kFdSvn = 0x21F;
constexpr uint32_t kFdNoSvn = 0x1F;
constexpr uint32_t kCompLatest = 0x9;
constexpr uint32_t kCompPending = 0x19;
constexpr uint32_t kCompNoSvn = 0x1;

} // namespace

TEST_CASE("The SVN state of an AMC is read from its GetFirmwareParameters response")
{
	struct Case
	{
		const char *name;
		uint32_t fdCaps;
		std::vector<AmcSimulator::FwComp> comps;
		amcSvnState expected;
	};
	const std::vector<Case> cases = {
		{"no SVN control (as AMC 1.2.8)", kFdNoSvn, {{4, kCompNoSvn}, {6, kCompNoSvn}}, amcSvnState::Unsupported},
		{"SVN control, nothing pending (as AMC 1.2.10)",
		 kFdSvn,
		 {{4, kCompLatest}, {8, kCompNoSvn}},
		 amcSvnState::Latest},
		{"one component pending", kFdSvn, {{4, kCompLatest}, {6, kCompPending}}, amcSvnState::Pending},
		{"FD bit set but no component supports it", kFdSvn, {{4, kCompNoSvn}}, amcSvnState::Unsupported},
		{"bit 4 without bit 3 is not pending", kFdSvn, {{4, kCompLatest}, {6, 0x11}}, amcSvnState::Latest},
	};
	for (const Case &tc : cases) {
		CAPTURE(tc.name);
		Card c;
		REQUIRE(c.card.initialize() == PLDM_SUCCESS);
		c.amc->setFirmwareParameters(tc.fdCaps, tc.comps);
		amcSvnState state = amcSvnState::Pending;
		REQUIRE(c.card.getSvnState(state) == PLDM_SUCCESS);
		CHECK(state == tc.expected);
		CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0); // reading the state changes nothing
		CHECK(c.amc->problems().empty());
	}
}

namespace {

/**
 * @brief A GetFirmwareParameters payload, from the completion code on (DSP0267 Tables 18 and 19)
 *
 * Each component is written with an active version string of the given bytes and type, and no pending one.
 */
struct PayloadComp
{
	uint16_t identifier = 0;
	uint32_t capabilities = 0;
	std::vector<uint8_t> version = {'1', '.', '2'};
	uint16_t classification = 0x000A;
	uint8_t versionType = 1; // ASCII
};

std::vector<uint8_t> fwParamsPayload(uint32_t fdCaps, const std::vector<PayloadComp> &comps, uint16_t count = 0xFFFF)
{
	std::vector<uint8_t> p = {PLDM_SUCCESS};
	for (int i = 0; i < 4; i++) {
		p.push_back(static_cast<uint8_t>(fdCaps >> (8 * i)));
	}
	const uint16_t n = count == 0xFFFF ? static_cast<uint16_t>(comps.size()) : count;
	p.push_back(static_cast<uint8_t>(n & 0xFF));
	p.push_back(static_cast<uint8_t>(n >> 8));
	p.insert(p.end(), {1, 3, 1, 0, 'S', 'E', 'T'}); // image set: active "SET", no pending
	for (const PayloadComp &c : comps) {
		std::vector<uint8_t> e(39, 0);
		e[0] = static_cast<uint8_t>(c.classification & 0xFF);
		e[1] = static_cast<uint8_t>(c.classification >> 8);
		e[2] = static_cast<uint8_t>(c.identifier & 0xFF);
		e[3] = static_cast<uint8_t>(c.identifier >> 8);
		e[9] = c.versionType;
		e[10] = static_cast<uint8_t>(c.version.size());
		for (int i = 0; i < 4; i++) {
			e[35 + i] = static_cast<uint8_t>(c.capabilities >> (8 * i));
		}
		p.insert(p.end(), e.begin(), e.end());
		p.insert(p.end(), c.version.begin(), c.version.end());
	}
	return p;
}

amcSvnImage image(uint16_t identifier, bool supportsSvnUpdate = true)
{
	return {COMP_CLASS_FIRMWARE, identifier, supportsSvnUpdate};
}

} // namespace

TEST_CASE("The component table is read whatever the version strings hold")
{
	struct Case
	{
		const char *name;
		PayloadComp comp;
	};
	const std::vector<Case> cases = {
		{"ASCII version", {4, kCompPending}},
		{"empty version string", {4, kCompPending, {}}},
		{"version that is not printable ASCII", {4, kCompPending, {0x01, 0xFF, 0x80}}},
		{"UTF-16LE version", {4, kCompPending, {'1', 0, '.', 0, '2', 0}, 0x000A, 4}},
		{"no firmware-class component", {4, kCompPending, {'1'}, 0x0006}},
	};
	for (const Case &tc : cases) {
		CAPTURE(tc.name);
		const amcFwParamTable t = amcParseFwParamTable(fwParamsPayload(kFdSvn, {tc.comp, {6, kCompLatest}}));
		CHECK(t.headerValid);
		CHECK(t.complete);
		CHECK(t.fdCapabilities == kFdSvn);
		REQUIRE(t.comps.size() == 2);
		CHECK(t.comps[0].identifier == 4);
		CHECK(t.comps[0].classification == tc.comp.classification);
		CHECK(t.comps[0].capabilities == kCompPending);
		CHECK(t.comps[1].identifier == 6);
		CHECK(amcSvnStateOf(t) == amcSvnState::Pending);
	}
}

TEST_CASE("A component table cut off before its last component is not complete")
{
	const std::vector<uint8_t> whole = fwParamsPayload(kFdSvn, {{4, kCompLatest}, {6, kCompPending}});
	// Cut in the second entry's fixed part, then in its version string
	for (const size_t cut : {whole.size() - 10, whole.size() - 1}) {
		CAPTURE(cut);
		const std::vector<uint8_t> part(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(cut));
		const amcFwParamTable t = amcParseFwParamTable(part);
		CHECK(t.headerValid);
		CHECK_FALSE(t.complete);
		CHECK(t.componentCount == 2);
		CHECK(t.comps.size() == 1); // the pending component is the one missing
	}
	// An FD that reports more components than it sends
	CHECK_FALSE(amcParseFwParamTable(fwParamsPayload(kFdSvn, {{4, kCompLatest}}, 2)).complete);
	// No components, cut off in the image set version string ("SET")
	const std::vector<uint8_t> noComps = fwParamsPayload(kFdSvn, {});
	CHECK_FALSE(amcParseFwParamTable(std::vector<uint8_t>(noComps.begin(), noComps.end() - 2)).complete);
	// An error completion code or a short header has no table at all
	std::vector<uint8_t> error = whole;
	error[0] = PLDM_ERROR_INVALID_DATA;
	CHECK_FALSE(amcParseFwParamTable(error).headerValid);
	CHECK_FALSE(amcParseFwParamTable(std::vector<uint8_t>(whole.begin(), whole.begin() + 10)).headerValid);
	// No components is a complete, empty table
	const amcFwParamTable none = amcParseFwParamTable(fwParamsPayload(kFdSvn, {}));
	CHECK(none.complete);
	CHECK(amcSvnStateOf(none) == amcSvnState::Unsupported);
}

TEST_CASE("The SVN update is delayed only where the FD, its component and the new image all support it")
{
	const amcFwParamTable table = amcParseFwParamTable(
		fwParamsPayload(kFdSvn, {{4, kCompLatest}, {6, kCompPending}, {8, kCompNoSvn}, {0xA, kCompNoSvn}}));
	REQUIRE(table.complete);
	struct Case
	{
		const char *name;
		amcFwParamTable table;
		std::vector<amcSvnImage> images;
		std::vector<uint16_t> delayed;
	};
	amcFwParamTable noFdBit = table;
	noFdBit.fdCapabilities = kFdNoSvn;
	const std::vector<Case> cases = {
		{"every gate open", table, {image(4), image(6)}, {4, 6}},
		{"FD bit 9 clear (as AMC 1.2.8 running the update)", noFdBit, {image(4), image(6)}, {}},
		{"component bit 3 clear", table, {image(8), image(0xA)}, {}},
		{"package image without ComponentOptions bit 3 (as the 1.2.13 package)", table, {image(4, false)}, {}},
		{"component the FD does not report", table, {image(0x55)}, {}},
		{"mixed", table, {image(4), image(8), image(6, false)}, {4}},
	};
	for (const Case &tc : cases) {
		CAPTURE(tc.name);
		const amcSvnDelayPlan plan = amcPlanSvnDelay(tc.table, tc.images);
		CHECK(plan.delayed == tc.delayed);
		CHECK_FALSE(plan.tableUnreadable);
	}
}

TEST_CASE("An unreadable component table does not let the AMC raise its SVN: the delay is requested anyway")
{
	const std::vector<uint8_t> whole = fwParamsPayload(kFdSvn, {{4, kCompLatest}, {6, kCompPending}});
	const std::vector<amcSvnImage> images = {image(4), image(6), image(8, false)};

	// FD bit 9 set, table cut off: every component whose image supports it
	const amcFwParamTable cut = amcParseFwParamTable(std::vector<uint8_t>(whole.begin(), whole.end() - 10));
	amcSvnDelayPlan plan = amcPlanSvnDelay(cut, images);
	CHECK(plan.tableUnreadable);
	CHECK(plan.delayed == std::vector<uint16_t>{4, 6});

	// Response not readable at all, so FD bit 9 is unknown: the same
	std::vector<uint8_t> error = whole;
	error[0] = PLDM_ERROR_INVALID_DATA;
	plan = amcPlanSvnDelay(amcParseFwParamTable(error), images);
	CHECK(plan.tableUnreadable);
	CHECK(plan.delayed == std::vector<uint16_t>{4, 6});
	plan = amcPlanSvnDelay(amcParseFwParamTable({}), images);
	CHECK(plan.delayed == std::vector<uint16_t>{4, 6});
}

TEST_CASE("UpdateComponent carries the SVN delay in bit 2 of UpdateOptionFlags, next to Force Update in bit 0")
{
	CHECK(amcUpdateOptionFlags(false, false) == 0x0);
	CHECK(amcUpdateOptionFlags(true, false) == 0x1);
	CHECK(amcUpdateOptionFlags(false, true) == 0x4);
	CHECK(amcUpdateOptionFlags(true, true) == 0x5); // --force keeps the delay
}

TEST_CASE("An incomplete component table is reported as an unreadable SVN state, and nothing is committed")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompLatest}, {6, kCompPending}});
	// Header (11 bytes) and the first entry (39 bytes and an 8-byte version) only
	c.amc->cutFirmwareParameters(11 + 39 + 8);
	amcSvnState state = amcSvnState::Pending;
	CHECK(c.card.getSvnState(state) == PLDM_ERROR);

	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
	CHECK(committed.empty());
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0);
}

TEST_CASE("An SVN commit sends UpdateSecurityRevision for each pending component, in DSP0267 Table 47 order")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{0x0004, kCompPending, "1.2.10.0", 0x000A, 1},
										  {0x0006, kCompLatest},
										  {0x0008, kCompPending, "1.2.10.0", 0x000B, 2},
										  {0x000A, kCompNoSvn}});
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Committed);
	CHECK(committed == std::vector<uint16_t>{0x0004, 0x0008});
	CHECK(c.amc->problems().empty());

	// The AMC must be idle first, then GetFirmwareParameters before the commits and again to confirm them
	CHECK(fwuCount(*c.amc, GET_STATUS) == 1);
	CHECK(fwuCount(*c.amc, GET_FIRMWARE_PARAMETERS) == 2);

	// ComponentClassification, ComponentIdentifier, ComponentClassificationIndex, as the AMC reports them
	std::vector<std::vector<uint8_t>> sent;
	for (const auto &r : c.amc->requests()) {
		if (r.msgType == PLDM_OVER_MCTP && (r.pldmType & 0x3F) == PLDM_FIRMWARE_UPDATE &&
			r.cmd == UPDATE_SECURITY_REVISION) {
			sent.push_back(r.data);
		}
	}
	REQUIRE(sent.size() == 2);
	CHECK(sent[0] == std::vector<uint8_t>{0x0A, 0x00, 0x04, 0x00, 0x01});
	CHECK(sent[1] == std::vector<uint8_t>{0x0B, 0x00, 0x08, 0x00, 0x02});

	// Afterwards the AMC reports nothing pending
	amcSvnState state = amcSvnState::Pending;
	REQUIRE(c.card.getSvnState(state) == PLDM_SUCCESS);
	CHECK(state == amcSvnState::Latest);
}

TEST_CASE("An SVN commit with nothing pending sends no UpdateSecurityRevision")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompLatest}, {6, kCompLatest}});
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::AlreadyLatest);
	CHECK(committed.empty());
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0);
}

TEST_CASE("An SVN commit on an AMC without SVN control sends no UpdateSecurityRevision")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdNoSvn, {{4, kCompPending}}); // bit 4 means nothing without FD bit 9
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Unsupported);
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0);
}

TEST_CASE("An SVN commit leaves an AMC that is not idle alone")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}});
	c.amc->setFwuState(GETSTATUS_DOWNLOAD); // another process is updating the AMC
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Busy);
	CHECK(fwuCount(*c.amc, GET_FIRMWARE_PARAMETERS) == 0);
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0);
}

TEST_CASE("An SVN commit the AMC refuses is reported as failed and stops at the refused component")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}, {6, kCompPending}});
	c.amc->setSvnCompletionCode(UPDATE_SECURITY_REVISION_NOT_PERMITTED);
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
	CHECK(committed.empty());
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 1);
}

TEST_CASE("An SVN commit fails when the AMC accepts it but still reports the SVN as pending")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}});
	c.amc->keepSvnPending(true);
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
	CHECK(fwuCount(*c.amc, GET_FIRMWARE_PARAMETERS) == 2);
}

TEST_CASE("An SVN commit whose UpdateSecurityRevision gets no response is sent again, then reported as failed")
{
	// The AMC may have committed before its response was lost, so the component is reported for the warning
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}});
	c.amc->dropNext(PLDM_OVER_MCTP, UPDATE_SECURITY_REVISION, PLDM_PN1_RETRIES + 1);
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
	CHECK(committed == std::vector<uint16_t>{4});
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == PLDM_PN1_RETRIES + 1);
}

TEST_CASE("An SVN commit does not depend on the version strings")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	// The version display refuses this version; the commit still reads the table
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending, "\x01\x02"}, {6, kCompPending, "", 0x0006}});
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Committed);
	CHECK(committed == std::vector<uint16_t>{4, 6});
}

TEST_CASE("The component table records an image waiting for activation")
{
	// A pending version string, then a pending comparison stamp only
	std::vector<uint8_t> p = fwParamsPayload(kFdSvn, {{4, kCompLatest}});
	amcFwParamTable t = amcParseFwParamTable(p);
	REQUIRE(t.complete);
	CHECK_FALSE(t.comps[0].pendingImage);
	constexpr size_t kEntry = 11 + 3; // header, then the image set version string "SET"
	p[kEntry + 19] = 0x01;			  // PendingComponentComparisonStamp
	t = amcParseFwParamTable(p);
	REQUIRE(t.complete);
	CHECK(t.comps[0].pendingImage);
}

TEST_CASE("An SVN commit while new firmware waits for activation sends nothing")
{
	// After an update, before the system reset: UpdateSecurityRevision would act on the old running image
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending, "1.2.13.0", 0x000A, 0, "1.2.14.0"}, {6, kCompLatest}});
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::PendingActivation);
	CHECK(committed.empty());
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 0);

	// After the reset the new image runs and nothing is pending activation any more
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending, "1.2.14.0"}, {6, kCompLatest}});
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Committed);
	CHECK(committed == std::vector<uint16_t>{4});
}

TEST_CASE("Discovery reads the AMC firmware version and SVN state with one GetFirmwareParameters")
{
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}});
	char version[64] = {};
	size_t size = sizeof(version);
	REQUIRE(c.card.getAmcVersion(version, &size) == PLDM_SUCCESS);
	amcSvnState state = amcSvnState::Latest;
	REQUIRE(c.card.getSvnState(state) == PLDM_SUCCESS);
	CHECK(state == amcSvnState::Pending);
	CHECK(fwuCount(*c.amc, GET_FIRMWARE_PARAMETERS) == 1);
}

TEST_CASE("The SVN state read on its own sends its own GetFirmwareParameters")
{
	// discovery --dump 54: no version read before it
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompLatest}});
	amcSvnState state = amcSvnState::Pending;
	REQUIRE(c.card.getSvnState(state) == PLDM_SUCCESS);
	CHECK(state == amcSvnState::Latest);
	CHECK(fwuCount(*c.amc, GET_FIRMWARE_PARAMETERS) == 1);
}

TEST_CASE("An SVN commit that fails after the AMC accepted a component reports the accepted one")
{
	// The first component is committed, the second refused: the commit fails, but the first one is permanent
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}, {6, kCompPending}});
	c.amc->refuseSvnFor(6);
	std::vector<uint16_t> committed;
	CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
	CHECK(committed == std::vector<uint16_t>{4});
	CHECK(fwuCount(*c.amc, UPDATE_SECURITY_REVISION) == 2);
}

TEST_CASE("An SVN commit is confirmed for each accepted component, which must still be reported with SVN support")
{
	struct Case
	{
		const char *name;
		std::vector<AmcSimulator::FwComp> after; // what the AMC reports on the confirming read
	};
	const std::vector<Case> cases = {
		{"the component is no longer reported", {{6, kCompLatest}}},
		{"the component is reported without SVN update request support", {{4, kCompNoSvn}, {6, kCompLatest}}},
		{"no components at all", {}},
		// the same identifier, at the latest level, under another classification or index is not this component
		{"only another classification is reported", {{4, kCompLatest, "1.2.10.0", 0x0001}, {6, kCompLatest}}},
		{"only another classification index is reported", {{4, kCompLatest, "1.2.10.0", 0x000A, 1}, {6, kCompLatest}}},
	};
	for (const Case &tc : cases) {
		CAPTURE(tc.name);
		Card c;
		REQUIRE(c.card.initialize() == PLDM_SUCCESS);
		c.amc->setFirmwareParameters(kFdSvn, {{4, kCompPending}, {6, kCompLatest}});
		c.amc->reportAfterSvnCommit(tc.after);
		std::vector<uint16_t> committed;
		CHECK(c.card.commitSvn(committed) == amcSvnCommit::Failed);
		CHECK(committed == std::vector<uint16_t>{4}); // accepted, not confirmed
	}
}
