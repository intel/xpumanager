/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

// How an AMC update handles the UpdateComponent response (DSP0267 Table 31): a component the AMC already has is
// skipped when the update is limited to it, as for a component of a COMPOSITE package, and is a failure otherwise.
// Every case runs pldm::fwupd() on a package file against a scripted AMC.

#include "amc_simulator.h"
#include "pldm.h"
#include "pldm_test_package.h"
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

constexpr uint16_t kAmcId = 0x0004;
constexpr uint16_t kVrConfigId = 0x0006;

// ComponentCompatibilityResponseCode values for an image that is not newer than the installed one (DSP0267
// Table 31): comparison stamp identical (0x01) or lower (0x02), version string identical (0x0A) or lower (0x0B)
constexpr uint8_t kNotNewerCodes[] = {0x01, 0x02, 0x0A, 0x0B};

// Offset of UpdateOptionFlags in the UpdateComponent request: classification, identifier, classification
// index, comparison stamp and image size come first
constexpr size_t kUpdateOptionFlagsAt = 2 + 2 + 1 + 4 + 4;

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

/**
 * @brief Number of PLDM for Firmware Update (DSP0267) requests with this command
 */
size_t fwuCount(const AmcSimulator &amc, uint8_t cmd)
{
	size_t n = 0;
	for (const auto &r : amc.requests()) {
		n += (r.msgType == PLDM_OVER_MCTP && (r.pldmType & 0x3F) == PLDM_FIRMWARE_UPDATE && r.cmd == cmd) ? 1 : 0;
	}
	return n;
}

/**
 * @brief The last UpdateComponent request the AMC received
 */
const AmcSimulator::Request *lastUpdateComponent(const AmcSimulator &amc)
{
	const AmcSimulator::Request *last = nullptr;
	for (const auto &r : amc.requests()) {
		if (r.msgType == PLDM_OVER_MCTP && (r.pldmType & 0x3F) == PLDM_FIRMWARE_UPDATE && r.cmd == UPDATE_COMPONENT) {
			last = &r;
		}
	}
	return last;
}

/**
 * @brief An UpdateComponent response payload, from the completion code on (DSP0267 Table 31)
 *
 * @param [in] compatibility ComponentCompatibilityResponse: 0 the FD will update the component, 1 it will not
 * @param [in] code ComponentCompatibilityResponseCode, why it will not
 * @param [in] flagsEnabled UpdateOptionFlagsEnabled
 */
std::vector<uint8_t> updateComponentResp(uint8_t compatibility, uint8_t code, uint32_t flagsEnabled = 0)
{
	return {PLDM_SUCCESS,
			compatibility,
			code,
			static_cast<uint8_t>(flagsEnabled),
			static_cast<uint8_t>(flagsEnabled >> 8),
			static_cast<uint8_t>(flagsEnabled >> 16),
			static_cast<uint8_t>(flagsEnabled >> 24),
			0,
			0};
}

/** @brief A package with the two components a composite package routes to the AMC */
pldm_test::PackageFile amcPackage()
{
	return pldm_test::PackageFile(pldm_test::makePackage({{kAmcId, "1.2.13"}, {kVrConfigId, "3.0"}}));
}

} // namespace

TEST_CASE("A component the AMC already has is skipped when the update is limited to it")
{
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	for (const uint8_t code : kNotNewerCodes) {
		CAPTURE(code);
		Card c;
		REQUIRE(c.card.initialize() == PLDM_SUCCESS);
		c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, code));

		CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == FWU_COMP_UP_TO_DATE);
		// Only the component asked for is in the session, and the session is cancelled once, so the AMC
		// leaves update mode
		CHECK(fwuCount(*c.amc, PASS_COMPONENT_TABLE) == 1);
		CHECK(fwuCount(*c.amc, UPDATE_COMPONENT) == 1);
		CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
		CHECK(fwuCount(*c.amc, ACTIVATE_FIRMWARE) == 0);
		CHECK(c.amc->problems().empty());
	}
}

TEST_CASE("A skipped component counts as passed only once the AMC has left update mode")
{
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, 0x01));

	SUBCASE("CancelUpdate refused: the AMC may stay in update mode, so the update fails")
	{
		c.amc->setFwuReply(CANCEL_UPDATE, {PLDM_ERROR});
		CHECK(c.card.fwupd(pkg.path.c_str(), kAmcId, false) == PLDM_ERROR);
	}
	SUBCASE("NOT_IN_UPDATE_MODE: the AMC has already left update mode")
	{
		c.amc->setFwuReply(CANCEL_UPDATE, {NOT_IN_UPDATE_MODE});
		CHECK(c.card.fwupd(pkg.path.c_str(), kAmcId, false) == FWU_COMP_UP_TO_DATE);
	}
	// Cancelled once: the failed skip is not cancelled a second time on the way out
	CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
}

TEST_CASE("A component the AMC already has fails a forced update")
{
	// --force asked for the image to be flashed, so an AMC that refuses it anyway has not done what was asked.
	// Each code that means "not newer" is a skip without --force, see above; one of them stands for all here.
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, 0x0A));

	CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, true) == PLDM_ERROR);
	const AmcSimulator::Request *req = lastUpdateComponent(*c.amc);
	REQUIRE(req != nullptr);
	REQUIRE(req->data.size() > kUpdateOptionFlagsAt);
	CHECK((req->data[kUpdateOptionFlagsAt] & FWU_FORCEUPDATE) != 0); // Force Update was requested
	CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
}

TEST_CASE("A component the AMC already has fails an update of the whole package")
{
	// -t AMC flashes every component of the package; only a COMPOSITE update limits it to one
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, 0x02));

	CHECK(c.card.fwupd(pkg.path.c_str(), 0, false) == PLDM_ERROR);
	CHECK(fwuCount(*c.amc, PASS_COMPONENT_TABLE) == 2);
	CHECK(fwuCount(*c.amc, UPDATE_COMPONENT) == 1); // the second component is not tried
	CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
}

TEST_CASE("A component the AMC refuses for any other reason fails the update")
{
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	// Invalid stamp, downgrade blocked by security, table mismatch, a vendor defined and a reserved code
	for (const uint8_t code : std::vector<uint8_t>{0x03, 0x07, 0x09, 0xD0, 0x0C}) {
		CAPTURE(code);
		Card c;
		REQUIRE(c.card.initialize() == PLDM_SUCCESS);
		c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, code));

		CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == PLDM_ERROR);
		CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
	}
}

TEST_CASE("An UpdateComponent response too short to read fails the update, whatever it starts with")
{
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);
	// "Will not update: identical comparison stamp", cut before UpdateOptionFlagsEnabled
	std::vector<uint8_t> resp = updateComponentResp(1, 0x01);
	resp.resize(resp.size() - 1);
	c.amc->setFwuReply(UPDATE_COMPONENT, resp);

	CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == PLDM_ERROR);
	CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
}

TEST_CASE("An UpdateComponent the AMC rejects with an error completion code fails the update")
{
	const pldm_test::PackageFile pkg = amcPackage();
	REQUIRE_FALSE(pkg.path.empty());
	Card c;
	REQUIRE(c.card.initialize() == PLDM_SUCCESS);

	// A first update on the card that skips the component leaves nothing behind for the next one
	c.amc->setFwuReply(UPDATE_COMPONENT, updateComponentResp(1, 0x01));
	REQUIRE(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == FWU_COMP_UP_TO_DATE);

	SUBCASE("INVALID_STATE_FOR_COMMAND")
	{
		c.amc->setFwuReply(UPDATE_COMPONENT, {INVALID_STATE_FOR_COMMAND});
		CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == PLDM_ERROR);
		CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 2);
	}
	SUBCASE("NOT_IN_UPDATE_MODE: the AMC is out of update mode, so it is not cancelled")
	{
		c.amc->setFwuReply(UPDATE_COMPONENT, {NOT_IN_UPDATE_MODE});
		CHECK(c.card.fwupd(pkg.path.c_str(), kVrConfigId, false) == PLDM_ERROR);
		CHECK(fwuCount(*c.amc, CANCEL_UPDATE) == 1);
	}
}
