/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "cmds.h"
#include "metrics_registry.h"
#include "metrics/temperature_metrics.h"
#include "metrics/utilization.h"
#include "metrics/clock.h"
#include "metrics/ecc.h"
#include "metrics/eu_array.h"
#include "metrics/fan.h"
#include "metrics/identity.h"
#include "metrics/memory.h"
#include "metrics/mode.h"
#include "metrics/pci.h"
#include "metrics/power.h"
#include "utility/watchdog/watchdog.h"
#include "ze_api.h"
#include "zes_api.h"
#include <bit>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace metrics; // NOLINT(google-build-using-namespace)

// ── parseGroupMask / formatGroups ─────────────────────────────────────────────
// These functions operate only on the compile-time GROUP_TABLE — no registered
// metrics are needed.

TEST_CASE("parseGroupMask parses canonical names case-insensitively")
{
	CHECK(hasGroup(parseGroupMask("MEMORY"), MetricGroup::MEMORY));
	CHECK(hasGroup(parseGroupMask("memory"), MetricGroup::MEMORY));
	CHECK(hasGroup(parseGroupMask("Memory"), MetricGroup::MEMORY));
}

TEST_CASE("parseGroupMask parses single-letter aliases")
{
	CHECK(hasGroup(parseGroupMask("m"), MetricGroup::MEMORY));
	CHECK(hasGroup(parseGroupMask("u"), MetricGroup::UTILIZATION));
	CHECK(hasGroup(parseGroupMask("c"), MetricGroup::CLOCK));
	CHECK(hasGroup(parseGroupMask("e"), MetricGroup::ECC));
	CHECK(hasGroup(parseGroupMask("f"), MetricGroup::FAN));
	CHECK(hasGroup(parseGroupMask("t"), MetricGroup::PCI));
	CHECK(hasGroup(parseGroupMask("x"), MetricGroup::EU_ARRAY));
}

TEST_CASE("parseGroupMask: alias 'p' matches both POWER and TEMPERATURE")
{
	const MetricGroup mask = parseGroupMask("p");
	CHECK(hasGroup(mask, MetricGroup::POWER));
	CHECK(hasGroup(mask, MetricGroup::TEMPERATURE));
}

TEST_CASE("parseGroupMask handles comma-separated tokens and unknown tokens")
{
	const MetricGroup mask = parseGroupMask("memory, UTILIZATION, unknown");
	CHECK(hasGroup(mask, MetricGroup::MEMORY));
	CHECK(hasGroup(mask, MetricGroup::UTILIZATION));
	CHECK_FALSE(hasGroup(mask, MetricGroup::CLOCK));

	CHECK(parseGroupMask("unknown_only") == MetricGroup::NONE);
}

TEST_CASE("parseGroupMask expands multi-character alias shorthands")
{
	const MetricGroup mask = parseGroupMask("pu");
	CHECK(hasGroup(mask, MetricGroup::POWER));
	CHECK(hasGroup(mask, MetricGroup::TEMPERATURE));
	CHECK(hasGroup(mask, MetricGroup::UTILIZATION));
	// Groups not named by 'p' or 'u' must be absent.
	CHECK_FALSE(hasGroup(mask, MetricGroup::CLOCK));
	CHECK_FALSE(hasGroup(mask, MetricGroup::ECC));
	CHECK_FALSE(hasGroup(mask, MetricGroup::FAN));
	CHECK_FALSE(hasGroup(mask, MetricGroup::MEMORY));
	CHECK_FALSE(hasGroup(mask, MetricGroup::PCI));
	CHECK_FALSE(hasGroup(mask, MetricGroup::EU_ARRAY));
}

TEST_CASE("formatGroups emits canonical group names")
{
	const std::string names = formatGroups(MetricGroup::POWER | MetricGroup::TEMPERATURE);
	CHECK(names.find("POWER") != std::string::npos);
	CHECK(names.find("TEMPERATURE") != std::string::npos);
}

TEST_CASE("formatGroups returns empty string for NONE") { CHECK(formatGroups(MetricGroup::NONE).empty()); }

// ── sectionNames / formatSectionNames ─────────────────────────────────────────
// These back the --display help text and its error message. The invariant they exist to
// protect is that neither can advertise a section name that parseGroupMask rejects — the
// XPUM-1480 defect, where hand-written help offered COMPUTE and PIDS.

TEST_CASE("sectionNames lists every GROUP_TABLE entry")
{
	const auto names = sectionNames();
	// metrics::detail must be spelled out — doctest::detail is also in scope here.
	REQUIRE(names.size() == metrics::detail::GROUP_TABLE.size());
	for (const auto &entry : metrics::detail::GROUP_TABLE) {
		CHECK_MESSAGE(std::ranges::find(names, entry.name) != names.end(), entry.name, " missing from sectionNames()");
	}
}

TEST_CASE("every advertised section name is accepted by parseGroupMask")
{
	// The regression guard for XPUM-1480: help text is generated from this list, so anything
	// it contains must round-trip back to a real group mask.
	for (const std::string_view name : sectionNames()) {
		CHECK_MESSAGE(parseGroupMask(name) != MetricGroup::NONE, name, " is advertised but not parseable");
	}
}

TEST_CASE("XPUM-1480: PIDS is not a display section")
{
	// It was advertised by the top-level --display help text but never existed in GROUP_TABLE,
	// so --display=PIDS failed. The query command accepts it as a section of its own, but the
	// registry still has no process fields; if it is ever implemented as a real section, it must
	// appear in sectionNames() too. COMPUTE was in the same position until scheduler.mode gave it
	// a field, and it now round-trips like every other advertised section.
	for (const std::string_view bogus : std::to_array<std::string_view>({"PIDS"})) {
		CHECK_MESSAGE(parseGroupMask(bogus) == MetricGroup::NONE, bogus, " unexpectedly parses as a group");
		CHECK_MESSAGE(std::ranges::find(sectionNames(), bogus) == sectionNames().end(), bogus,
					  " is advertised but parseGroupMask rejects it");
	}
}

TEST_CASE("XPUM-1480: COMPUTE is a display section because a field implements it")
{
	CHECK(std::ranges::find(sectionNames(), std::string_view{"COMPUTE"}) != sectionNames().end());
	CHECK(hasGroup(parseGroupMask("COMPUTE"), MetricGroup::COMPUTE));
	CHECK_FALSE(getMetricsByGroup(MetricGroup::COMPUTE).empty());
}

TEST_CASE("XPUM-1480: --display resolves individual field names, as its help text claims")
{
	// The help text reads "--display=TYPE[,TYPE]  Query whole metric sections, or individual
	// fields", and the rejection guidance likewise offers 'temperature.gpu'. Both promises rest on
	// runQuery() handing --display's value to resolveQuery(), which takes dotted field names as
	// well as section names. Were that to stop holding, the help would again be advertising a
	// syntax the flag rejects, which is the drift XPUM-1480 was filed for.
	const auto field = resolveQuery("temperature.gpu");
	CHECK_FALSE(field.empty());

	// A section and a field in one value must both contribute, so mixing the two is really
	// supported rather than the first token silently winning.
	const auto section = resolveQuery("POWER");
	REQUIRE_FALSE(section.empty());
	CHECK(resolveQuery("POWER,temperature.gpu").size() > section.size());
}

TEST_CASE("formatSectionNames wraps to the requested width without losing names")
{
	// Rejoining the wrapped lines must reproduce the comma-separated list exactly.
	std::string expected;
	for (const std::string_view name : sectionNames()) {
		if (!expected.empty()) {
			expected += ", ";
		}
		expected.append(name);
	}

	for (const std::size_t width : std::to_array<std::size_t>({20, 40, 70, 1000})) {
		const auto lines = formatSectionNames(width);
		REQUIRE_FALSE(lines.empty());

		std::string joined;
		for (const auto &line : lines) {
			if (!joined.empty()) {
				joined += ' ';
			}
			joined += line;
		}
		CHECK_MESSAGE(joined == expected, "width ", width, ": got '", joined, "'");
	}
}

TEST_CASE("formatSectionNames honours the width budget where a name allows it")
{
	// Every line must fit the budget, except a line holding a single name longer than it.
	constexpr std::size_t WIDTH = 40;
	for (const auto &line : formatSectionNames(WIDTH)) {
		// Extra parens: doctest cannot decompose an expression containing '||'.
		const bool fits = (line.size() <= WIDTH) || (line.find(' ') == std::string::npos);
		CHECK_MESSAGE(fits, "over-long line: '", line, "'");
	}
}

TEST_CASE("formatSectionNames actually packs names onto shared lines")
{
	// Guards the other direction from the width-budget check above: without this, a wrapper
	// that emitted every name on its own line would still satisfy "no line is too long" and
	// "no name is lost", and the help text would silently grow to one section per line.
	const auto names = sectionNames();
	REQUIRE(names.size() > 2);

	// Wide enough for the whole list: it must collapse to a single line.
	std::size_t total = 0;
	for (const std::string_view name : names) {
		total += name.size() + 2; // ", "
	}
	CHECK(formatSectionNames(total + 1).size() == 1);

	// At the width the help text actually renders, at least one line must hold two names.
	// Phrased against names.size() rather than a fixed line count so that adding, removing or
	// renaming a section cannot make this unsatisfiable.
	const auto helpLines = formatSectionNames(SECTION_LIST_HELP_WIDTH);
	CHECK(helpLines.size() < names.size());

	// Each line except the last must be too full to accept the first name off the next line.
	for (std::size_t i = 0; i + 1 < helpLines.size(); ++i) {
		const auto nextName = helpLines[i + 1].substr(0, helpLines[i + 1].find(' '));
		CHECK_MESSAGE(helpLines[i].size() + 1 + nextName.size() > SECTION_LIST_HELP_WIDTH, "line ", i,
					  " left room for '", nextName, "'");
	}
}

TEST_CASE("formatSectionNames emits one name per line at a tiny width")
{
	const auto lines = formatSectionNames(1);
	CHECK(lines.size() == sectionNames().size());
}

// ── Shared fixture ────────────────────────────────────────────────────────────
// A zero-initialised device has default-constructed HAL sub-objects.
// All HAL calls fail gracefully and write zeros, so availability flags stay false.

struct ZeroDeviceFixture
{
	device dev; // default-constructed; safe without calling device::init()
	devInfo di{0, &dev, nullptr, nullptr};
};

// ── Registry API ──────────────────────────────────────────────────────────────

TEST_CASE("every advertised section resolves to at least one metric")
{
	// Stronger than the parseGroupMask round-trip: a section that parses but selects no
	// columns would still leave `--display=<that section>` looking broken to a user.
	for (const std::string_view name : sectionNames()) {
		CHECK_MESSAGE(!resolveQuery(name).empty(), name, " is advertised but selects no metrics");
	}
}

TEST_CASE("getQueryMetrics equals getMetricsByGroup ALL")
{
	// getQueryMetrics() is the flat backing array; getMetricsByGroup(ALL) should point into it.
	const auto all = getQueryMetrics();
	CHECK_FALSE(all.empty());
	const auto byAll = getMetricsByGroup(MetricGroup::ALL);
	REQUIRE(all.size() == byAll.size());
	for (std::size_t i = 0; i < all.size(); ++i) {
		CHECK(&all[i] == byAll[i]);
	}
}

TEST_CASE("getMetricsByGroup ALL returns non-empty, NONE returns empty")
{
	CHECK_FALSE(getMetricsByGroup(MetricGroup::ALL).empty());
	CHECK(getMetricsByGroup(MetricGroup::NONE).empty());
}

TEST_CASE("getMetricsByGroup UTILIZATION returns all utilization metrics")
{
	CHECK(getMetricsByGroup(MetricGroup::UTILIZATION).size() ==
		  metrics::utilization::getUtilizationMetrics().size() + metrics::eu_array::getEuArrayMetrics().size());
}

TEST_CASE("findMetric resolves identity metric names")
{
	CHECK(findMetric("name").has_value());
	CHECK(findMetric("index").has_value());
	CHECK(findMetric("uuid").has_value());
	CHECK(findMetric("serial").has_value());
	CHECK(findMetric("timestamp").has_value());
	CHECK(findMetric("driver_version").has_value());
	CHECK(findMetric("kernel_driver_version").has_value());
	CHECK(findMetric("vbios_version").has_value());
	CHECK(findMetric("pci.bus_id").has_value());
	CHECK(findMetric("pci.device_id").has_value());
	CHECK(findMetric("pci.sub_device_id").has_value());
}

TEST_CASE("IDENTITY group contains every getIdentityMetrics entry")
{
	// Other files may add identity-section fields of their own (health.status), so the group can
	// be larger than the identity file but must never miss one of its entries.
	const auto byIdentity = getMetricsByGroup(MetricGroup::IDENTITY);
	for (const auto &field : metrics::identity::getIdentityMetrics()) {
		CHECK_MESSAGE(std::ranges::any_of(byIdentity, [&field](const auto *m) { return m->name == field.name; }),
					  field.name, " missing from the IDENTITY group");
	}
	CHECK(byIdentity.size() >= metrics::identity::getIdentityMetrics().size());
}

TEST_CASE("findMetric resolves PCI metric names")
{
	CHECK(findMetric("pcie.link.gen.max").has_value());
	CHECK(findMetric("pcie.link.width.max").has_value());
	CHECK(findMetric("pcie.link.gen.current").has_value());
	CHECK(findMetric("pcie.link.width.current").has_value());
	CHECK(findMetric("pcie.tx.throughput").has_value());
	CHECK(findMetric("pcie.rx.throughput").has_value());
	CHECK(findMetric("pcie.replay.counter").has_value());
	CHECK(findMetric("pcie.rx.throughput.kbs").has_value());
	CHECK(findMetric("pcie.tx.throughput.kbs").has_value());
}

TEST_CASE("PCI group contains all pci.cpp metrics plus identity metrics tagged PCI")
{
	const auto byPci = getMetricsByGroup(MetricGroup::PCI);
	const auto identPciCount = static_cast<std::size_t>(
		std::ranges::count_if(metrics::identity::getIdentityMetrics(),
							  [](const QueryMetric &m) { return hasGroup(m.groups, MetricGroup::PCI); }));
	CHECK(byPci.size() == metrics::pci::getPciMetrics().size() + identPciCount);
	for (const auto name : std::to_array<std::string_view>({"pci.bus_id", "pci.device_id", "pci.sub_device_id"})) {
		CHECK_MESSAGE(std::ranges::any_of(byPci, [name](const auto *m) { return m->name == name; }), name,
					  " missing from PCI group");
	}
}

#ifdef __linux__
// fdinfo exists on Linux only: the Windows stubs of snapshotsFor() and aggregateDeviceUtil()
// report nothing, so these expectations hold on Linux alone.

// One process on the fixture's device whose ccs engine was busy @p busy of @p total cycles.
static fdinfo::DeviceSnapshots sharedSnapshot(const std::string &pci, uint64_t wallNs, uint64_t busy, uint64_t total)
{
	fdinfo::ProcessSnapshot snap;
	snap.pid = 4242;
	snap.wallNs = wallNs;
	snap.engines["ccs"] = fdinfo::EngineCounters{.cycles = busy, .totalCycles = total, .capacity = 0};
	return fdinfo::DeviceSnapshots{{pci, {snap}}};
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheBegin/End take fdinfo from the shared snapshots")
{
	const std::string pci = devPciAddr(di);
	const auto before = sharedSnapshot(pci, 1'000, 100, 1'000);
	const auto after = sharedSnapshot(pci, 2'000, 600, 2'000);

	auto cache = populateMetricCacheBegin(di, MetricInput::FDINFO, &before);
	REQUIRE(cache.fdinfoSnap.size() == 1);
	CHECK(cache.fdinfoSnap[0].pid == 4242);

	populateMetricCacheEnd(di, cache, &after);
	REQUIRE(cache.fdinfoCompute.has_value());
	CHECK(*cache.fdinfoCompute == doctest::Approx(50.0F)); // 500 of 1000 cycles
	CHECK(cache.fdinfoSnap[0].engines.at("ccs").cycles == 600);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous takes the new end from the shared snapshot")
{
	const std::string pci = devPciAddr(di);
	const auto first = sharedSnapshot(pci, 1'000, 0, 1'000);
	const auto second = sharedSnapshot(pci, 2'000, 250, 2'000);

	auto prev = populateMetricCacheBegin(di, MetricInput::FDINFO, &first);
	populateMetricCacheEnd(di, prev, &first);
	const auto next = populateMetricCacheContinuous(di, prev, MetricInput::FDINFO, &second);
	REQUIRE(next.fdinfoCompute.has_value());
	CHECK(*next.fdinfoCompute == doctest::Approx(25.0F)); // 250 of 1000 cycles
}
#endif

TEST_CASE("captureFdinfo walks /proc only for fields that read fdinfo")
{
	CHECK(captureFdinfo({}, MetricInput::POWER | MetricInput::ENGINE).empty());
	CHECK(captureFdinfo({}, MetricInput::NONE).empty());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "pci.sub_device_id getter: UNSUPPORTED when the device has no PCI address")
{
	MetricValue out;
	const MetricCache c{};
	CHECK(findMetric("pci.sub_device_id").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE("findMetric resolves Power metric names")
{
	CHECK(findMetric("power.draw").has_value());
	CHECK(findMetric("power.draw.gpu").has_value());
	CHECK(findMetric("energy.consumed").has_value());
	CHECK(findMetric("energy.consumed.gpu").has_value());
	CHECK(findMetric("power.limit").has_value());
	CHECK(findMetric("power.max_limit").has_value());
}

TEST_CASE("Power group contains all expected metric names")
{
	const auto byPow = getMetricsByGroup(MetricGroup::POWER);
	const std::vector<std::string_view> expected = {"power.draw",		   "power.draw.gpu", "energy.consumed",
													"energy.consumed.gpu", "power.limit",	 "power.max_limit"};
	for (const auto name : expected) {
		CHECK_MESSAGE(std::ranges::any_of(byPow, [name](const auto *m) { return m->name == name; }), name,
					  " not found in POWER group");
	}
	// Relative order: the two draw fields, then the two energy counters, card domain first in
	// each pair so '-d POWER' columns pair each .gpu field with the card field it qualifies.
	const auto pos = [&](std::string_view n) {
		return std::ranges::find_if(byPow, [n](const auto *m) { return m->name == n; }) - byPow.begin();
	};
	CHECK(pos("power.draw") < pos("power.draw.gpu"));
	CHECK(pos("power.draw.gpu") < pos("energy.consumed"));
	CHECK(pos("energy.consumed") < pos("energy.consumed.gpu"));
}

TEST_CASE("getMetricsByGroup UTILIZATION returns only canonical names, no aliases")
{
	// Aliases (.single / .group / .decode.single etc.) must be excluded so that
	// '-d UTILIZATION' does not produce duplicate columns.
	// EU Array metrics also carry UTILIZATION so they appear here too.
	static constexpr std::array canonicalNames{
		std::string_view{"utilization.gpu"},
		std::string_view{"utilization.compute"},
		std::string_view{"utilization.render"},
		std::string_view{"utilization.media"},
		std::string_view{"utilization.video"},
		std::string_view{"utilization.video_enhancement"},
		std::string_view{"utilization.copy"},
		std::string_view{"utilization.memory"},
		std::string_view{"eu.active"},
		std::string_view{"eu.stall"},
		std::string_view{"eu.idle"},
	};
	const auto byUtil = getMetricsByGroup(MetricGroup::UTILIZATION);
	REQUIRE(byUtil.size() == canonicalNames.size());
	for (std::size_t i = 0; i < canonicalNames.size(); ++i) {
		CHECK(byUtil[i]->name == canonicalNames[i]);
	}
}

TEST_CASE("MEMORY group contains utilization.memory first, then the memory.cpp metrics that belong to it")
{
	const auto byMem = getMetricsByGroup(MetricGroup::MEMORY);
	REQUIRE_FALSE(byMem.empty());
	CHECK(byMem[0]->name == "utilization.memory"); // registered before memory.cpp metrics
	const auto memoryEntries = metrics::memory::getMemoryMetrics();
	const auto inMemoryGroup = std::ranges::count_if(
		memoryEntries, [](const QueryMetric &m) { return hasGroup(m.groups, MetricGroup::MEMORY); });
	CHECK(byMem.size() == static_cast<std::size_t>(inMemoryGroup) + 1);
}

TEST_CASE("findMetric resolves Temperature metric names")
{
	CHECK(findMetric("temperature.gpu").has_value());
	CHECK(findMetric("temperature.memory").has_value());
	CHECK(findMetric("temperature.composite").has_value());
}

TEST_CASE("getMetricsByGroup TEMPERATURE matches getTemperatureMetrics")
{
	const auto byTemp = getMetricsByGroup(MetricGroup::TEMPERATURE);
	REQUIRE(byTemp.size() == metrics::temperature::getTemperatureMetrics().size());
	CHECK(byTemp[0]->name == "temperature.gpu");
	CHECK(byTemp[1]->name == "temperature.memory");
	CHECK(byTemp[2]->name == "temperature.composite");
}

TEST_CASE("findMetric resolves clock metric names")
{
	CHECK(findMetric("clocks.current.graphics").has_value());
	CHECK(findMetric("clocks.current.media").has_value());
	CHECK(findMetric("clocks.throttle.reason").has_value());
	CHECK(findMetric("clocks.max.graphics").has_value());
	CHECK(findMetric("clocks.max.media").has_value());
	CHECK(findMetric("clocks.max.memory").has_value());
}

TEST_CASE("findMetric resolves clock aliases")
{
	CHECK(findMetric("clocks.current.sm").has_value());
	CHECK(findMetric("clocks.current.video").has_value());
	CHECK(findMetric("clocks.max.sm").has_value());
	CHECK(findMetric("clocks.max.video").has_value());
	CHECK(findMetric("clocks.max.mem").has_value());
}

TEST_CASE("clock aliases do not appear as separate entries in group expansion")
{
	const auto byClock = getMetricsByGroup(MetricGroup::CLOCK);
	const auto clockEntries = metrics::clock::getClockMetrics();
	CHECK(byClock.size() == static_cast<std::size_t>(std::ranges::count_if(clockEntries, [](const QueryMetric &m) {
			  return hasGroup(m.groups, MetricGroup::CLOCK);
		  })));
	// Aliases (sm/video/max.sm/max.video) resolve to canonical entries; they must not produce duplicate rows.
	const auto present = [&](std::string_view n) {
		return std::ranges::any_of(byClock, [n](const auto *m) { return m->name == n; });
	};
	CHECK_FALSE(present("clocks.current.sm"));
	CHECK_FALSE(present("clocks.current.video"));
	CHECK_FALSE(present("clocks.max.sm"));
	CHECK_FALSE(present("clocks.max.video"));
	CHECK_FALSE(present("clocks.max.mem"));
}

TEST_CASE("findMetric resolves Utilization canonical names")
{
	CHECK(findMetric("utilization.gpu").has_value());
	CHECK(findMetric("utilization.compute").has_value());
	CHECK(findMetric("utilization.render").has_value());
	CHECK(findMetric("utilization.media").has_value());
	CHECK(findMetric("utilization.copy").has_value());
	CHECK(findMetric("utilization.memory").has_value());
}

TEST_CASE("findMetric resolves Utilization aliases")
{
	// compute
	CHECK(findMetric("utilization.compute.single").has_value());
	CHECK(findMetric("utilization.compute.group").has_value());
	// render
	CHECK(findMetric("utilization.render.single").has_value());
	CHECK(findMetric("utilization.render.group").has_value());
	// media (sub-engine forms)
	CHECK(findMetric("utilization.media.decode.single").has_value());
	CHECK(findMetric("utilization.media.encode.single").has_value());
	CHECK(findMetric("utilization.media.enhancement.single").has_value());
	CHECK(findMetric("utilization.media.group").has_value());
	// copy
	CHECK(findMetric("utilization.copy.single").has_value());
	CHECK(findMetric("utilization.copy.group").has_value());
}

TEST_CASE("findMetric resolves EU Array metric names")
{
	CHECK(findMetric("eu.active").has_value());
	CHECK(findMetric("eu.stall").has_value());
	CHECK(findMetric("eu.idle").has_value());
}

TEST_CASE("EU Array group size matches getEuArrayMetrics")
{
	const auto byEu = getMetricsByGroup(MetricGroup::EU_ARRAY);
	CHECK(byEu.size() == metrics::eu_array::getEuArrayMetrics().size());
}

TEST_CASE("findMetric resolves Fan metric names") { CHECK(findMetric("fan.speed").has_value()); }

TEST_CASE("Fan group size matches getFanMetrics")
{
	const auto byFan = getMetricsByGroup(MetricGroup::FAN);
	CHECK(byFan.size() == metrics::fan::getFanMetrics().size());
}

TEST_CASE("findMetric resolves Memory metric names")
{
	CHECK(findMetric("memory.total").has_value());
	CHECK(findMetric("memory.used").has_value());
	CHECK(findMetric("memory.free").has_value());
	CHECK(findMetric("memory.read.bandwidth").has_value());
	CHECK(findMetric("memory.write.bandwidth").has_value());
	CHECK(findMetric("memory.bandwidth.utilization").has_value());
}

TEST_CASE("findMetric resolves ECC metric names")
{
	CHECK(findMetric("ecc.mode.current").has_value());
	CHECK(findMetric("ecc.errors.corrected.aggregate.total").has_value());
	CHECK(findMetric("ecc.errors.uncorrected.aggregate.total").has_value());
	CHECK(findMetric("ecc.errors.aggregate.total").has_value());
	CHECK(findMetric("ras.reset").has_value());
	CHECK(findMetric("ras.programming.errors").has_value());
	CHECK(findMetric("ras.driver.errors").has_value());
	CHECK(findMetric("ras.cache.errors.correctable").has_value());
	CHECK(findMetric("ras.cache.errors.uncorrectable").has_value());
	CHECK(findMetric("ras.non_compute.errors.correctable").has_value());
	CHECK(findMetric("ras.non_compute.errors.uncorrectable").has_value());
	CHECK(findMetric("ras.non_compute.errors.total").has_value());
}

TEST_CASE("ECC group size matches getEccMetrics")
{
	const auto byEcc = getMetricsByGroup(MetricGroup::ECC);
	CHECK(byEcc.size() == metrics::ecc::getEccMetrics().size());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "ECC/RAS error counters: UNSUPPORTED, not 0, when the device has no RAS error sets")
{
	// Nothing is counted without an error set, so a 0 would claim an error-free device.
	const MetricCache c{};
	for (const auto name : std::to_array<std::string_view>(
			 {"ecc.errors.corrected.aggregate.total", "ecc.errors.uncorrected.aggregate.total",
			  "ecc.errors.aggregate.total", "ras.reset", "ras.programming.errors", "ras.driver.errors",
			  "ras.cache.errors.correctable", "ras.cache.errors.uncorrectable", "ras.non_compute.errors.correctable",
			  "ras.non_compute.errors.uncorrectable", "ras.non_compute.errors.total"})) {
		CAPTURE(name);
		MetricValue out;
		CHECK(findMetric(name).value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
		CHECK(out.empty());
	}
}

namespace {

// Spelled out because a bare ecc:: also matches the HAL's global ecc class.
using metrics::ecc::eccModeName;
using metrics::ecc::isHardwareRasCategory;
using metrics::ecc::RasCategoryFilter;
using metrics::ecc::RasStates;
using metrics::ecc::RasTypes;
using metrics::ecc::sumRasErrors;

/** @brief Category filter selecting cache errors only, for the sumRasErrors tests */
constexpr RasCategoryFilter CACHE_ONLY = [](zes_ras_error_category_exp_t category) noexcept {
	return category == ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS;
};

} // namespace

TEST_CASE("sumRasErrors: nullopt when no selected error set reports a selected category")
{
	// A device whose stats -r lists no cache category.
	const RasStates states{
		{ZES_RAS_ERROR_TYPE_CORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_MEMORY_ERRORS, 0, 0}}},
		{ZES_RAS_ERROR_TYPE_UNCORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 0, 0}}},
	};
	CHECK_FALSE(sumRasErrors(states, RasTypes::CORRECTABLE, CACHE_ONLY).has_value());
	CHECK_FALSE(sumRasErrors({}, RasTypes::BOTH, isHardwareRasCategory).has_value());
}

TEST_CASE("sumRasErrors: adds the selected error sets' counts for the selected category over every tile")
{
	const RasStates states{
		{ZES_RAS_ERROR_TYPE_CORRECTABLE,
		 {{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 2, 0},
		  {ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 3, 1},
		  {ZES_RAS_ERROR_CATEGORY_EXP_MEMORY_ERRORS, 5, 0}}},
		{ZES_RAS_ERROR_TYPE_UNCORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 7, 0}}},
	};
	CHECK(sumRasErrors(states, RasTypes::CORRECTABLE, CACHE_ONLY) == uint64_t{5});
	CHECK(sumRasErrors(states, RasTypes::UNCORRECTABLE, CACHE_ONLY) == uint64_t{7});
	CHECK(sumRasErrors(states, RasTypes::BOTH, CACHE_ONLY) == uint64_t{12});
}

TEST_CASE("sumRasErrors: hardware totals leave out resets, programming and driver errors")
{
	const RasStates states{
		{ZES_RAS_ERROR_TYPE_CORRECTABLE,
		 {{ZES_RAS_ERROR_CATEGORY_EXP_RESET, 1, 0},
		  {ZES_RAS_ERROR_CATEGORY_EXP_DRIVER_ERRORS, 1, 0},
		  {ZES_RAS_ERROR_CATEGORY_EXP_MEMORY_ERRORS, 4, 0}}},
		{ZES_RAS_ERROR_TYPE_UNCORRECTABLE,
		 {{ZES_RAS_ERROR_CATEGORY_EXP_PROGRAMMING_ERRORS, 2, 0},
		  {ZES_RAS_ERROR_CATEGORY_EXP_SOC_INTERNAL_ERRORS, 3, 0}}},
	};
	CHECK(sumRasErrors(states, RasTypes::CORRECTABLE, isHardwareRasCategory) == uint64_t{4});
	CHECK(sumRasErrors(states, RasTypes::UNCORRECTABLE, isHardwareRasCategory) == uint64_t{3});
	CHECK(sumRasErrors(states, RasTypes::BOTH, isHardwareRasCategory) == uint64_t{7});
}

TEST_CASE("sumRasErrors: a reported category with no errors sums to 0, not nullopt")
{
	const RasStates states{
		{ZES_RAS_ERROR_TYPE_CORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_MEMORY_ERRORS, 0, 0}}},
	};
	CHECK(sumRasErrors(states, RasTypes::CORRECTABLE, isHardwareRasCategory) == uint64_t{0});
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "throttle fields reuse the reasons already read for the sample")
{
	MetricCache c;
	c.throttleRead = ThrottleRead{ZE_RESULT_SUCCESS, ZES_FREQ_THROTTLE_REASON_FLAG_THERMAL_LIMIT};
	MetricValue out;
	REQUIRE(findMetric("clocks.event_reasons.thermal_limit").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "Active");
	REQUIRE(findMetric("clocks.event_reasons.average_power_cap").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "Not Active");
	REQUIRE(findMetric("clocks.throttle.reason").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "Thermal");

	c.throttleRead = ThrottleRead{ZE_RESULT_ERROR_NOT_AVAILABLE, 0};
	CHECK(findMetric("clocks.event_reasons.thermal_limit").value().getter(di, out, c) == ZE_RESULT_ERROR_NOT_AVAILABLE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "ECC fields reuse the RAS states already read for the sample")
{
	MetricCache c;
	c.rasRead = RasRead{ZE_RESULT_SUCCESS,
						{{ZES_RAS_ERROR_TYPE_CORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 2, 0}}},
						 {ZES_RAS_ERROR_TYPE_UNCORRECTABLE, {{ZES_RAS_ERROR_CATEGORY_EXP_CACHE_ERRORS, 3, 0}}}}};
	// The device has no RAS HAL, so a value can only come from the states in the cache.
	MetricValue out;
	REQUIRE(findMetric("ecc.errors.aggregate.total").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "5");
	REQUIRE(findMetric("ras.cache.errors.uncorrectable").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "3");

	c.rasRead = RasRead{ZE_RESULT_ERROR_NOT_AVAILABLE, {}};
	CHECK(findMetric("ras.reset").value().getter(di, out, c) == ZE_RESULT_ERROR_NOT_AVAILABLE);
}

TEST_CASE("eccModeName: the Sysman state wins over the device ECC flag")
{
	CHECK(eccModeName(ZES_DEVICE_ECC_STATE_ENABLED, false) == "Enabled");
	CHECK(eccModeName(ZES_DEVICE_ECC_STATE_DISABLED, true) == "Disabled");
	CHECK(eccModeName(ZES_DEVICE_ECC_STATE_UNAVAILABLE, true) == "Unavailable");
}

TEST_CASE("eccModeName: falls back to the device ECC flag when Sysman reports no state")
{
	// discovery and config read the flag in this case, so ecc.mode.current must too.
	CHECK(eccModeName(std::nullopt, false) == "Disabled");
	CHECK(eccModeName(std::nullopt, true) == "Enabled");
	CHECK_FALSE(eccModeName(std::nullopt, std::nullopt).has_value());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "memory.bandwidth.utilization getter: rounds to two decimals")
{
	MetricValue out;
	MetricCache c;
	c.memAvail = true;
	c.memBefore = {.read = 0, .write = 0, .ts = 1'000'000};
	c.memAfter = {.read = 500, .write = 242, .ts = 2'000'000};
	// 742 bytes in one second against a 1 MB/s peak is 0.0742%.
	c.memMaxBandwidth = 1'000'000;
	CHECK(findMetric("memory.bandwidth.utilization").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "0.07");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "memory.bandwidth.utilization getter: reports 0 when peak bandwidth is 0")
{
	MetricValue out;
	MetricCache c;
	c.memAvail = true;
	c.memBefore = {.read = 0, .write = 0, .ts = 1'000'000};
	c.memAfter = {.read = 500, .write = 242, .ts = 2'000'000};
	// The driver may report maxBandwidth == 0: show 0% rather than N/A.
	c.memMaxBandwidth = 0;
	CHECK(findMetric("memory.bandwidth.utilization").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "0.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "memory bandwidth getters: report N/A when counters reset backwards")
{
	constexpr uint64_t initialBytes = 1024;
	constexpr uint64_t startUs = 1000;
	constexpr uint64_t endUs = 2000;
	constexpr uint64_t peakBw = 1048576;
	MetricValue out;
	MetricCache c;
	c.memAvail = true;
	c.memBefore = {.read = initialBytes, .write = initialBytes, .ts = startUs};
	c.memAfter = {.read = 0, .write = 0, .ts = endUs};
	c.memMaxBandwidth = peakBw;

	const auto rd = findMetric("memory.read.bandwidth");
	const auto wr = findMetric("memory.write.bandwidth");
	const auto util = findMetric("memory.bandwidth.utilization");
	REQUIRE(rd.has_value());
	REQUIRE(wr.has_value());
	REQUIRE(util.has_value());
	CHECK(rd->getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
	CHECK(wr->getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
	CHECK(util->getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "memory.bandwidth.utilization getter: read+write sum overflowing uint64 is handled")
{
	// Neither counter goes backwards, but read + write after the window exceeds 2^64. Summing
	// before taking the delta would produce a huge negative figure.
	constexpr auto nearMax = std::numeric_limits<uint64_t>::max() - 999; // 2^64 - 1000
	MetricValue out;
	MetricCache c;
	c.memAvail = true;
	c.memBefore = {.read = nearMax, .write = 0, .ts = 1'000'000};
	c.memAfter = {.read = nearMax + 500, .write = 1242, .ts = 2'000'000};
	// 1742 bytes in one second against a 1 MB/s peak is 0.1742%.
	c.memMaxBandwidth = 1'000'000;
	CHECK(findMetric("memory.bandwidth.utilization").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "0.17");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "memory bandwidth getters: a counter that goes backwards reports N/A")
{
	MetricValue out;
	MetricCache c;
	c.memAvail = true;
	c.memMaxBandwidth = 1'000'000;
	c.memBefore = {.read = 10'000, .write = 1'000, .ts = 1'000'000};
	// Read rolled over or reset; write advanced normally.
	c.memAfter = {.read = 100, .write = 2'024, .ts = 2'000'000};

	CHECK(findMetric("memory.read.bandwidth").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
	CHECK(findMetric("memory.bandwidth.utilization").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
	// 1024 bytes in one second is 1 kB/s; the write counter is unaffected by the read rollover.
	CHECK(findMetric("memory.write.bandwidth").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "1");

	c.memAfter = {.read = 11'024, .write = 500, .ts = 2'000'000};
	CHECK(findMetric("memory.write.bandwidth").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
	CHECK(findMetric("memory.bandwidth.utilization").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
}

TEST_CASE("isMemBandwidthSpike: first window more than 100x the second")
{
	// Builds a one-second window that moved `read` and `write` bytes.
	const auto window = [](uint64_t read, uint64_t write) {
		MetricCache c;
		c.memAvail = true;
		c.memBefore = {.read = 1'000, .write = 1'000, .ts = 1'000'000};
		c.memAfter = {.read = 1'000 + read, .write = 1'000 + write, .ts = 2'000'000};
		return c;
	};

	// Read spike, write spike, and just under 100x (kept).
	CHECK(isMemBandwidthSpike(window(100'001, 100), window(1'000, 100)));
	CHECK(isMemBandwidthSpike(window(100, 100'001), window(100, 1'000)));
	CHECK_FALSE(isMemBandwidthSpike(window(99'999, 99'999), window(1'000, 1'000)));
	// 10x, well short of a spike, is kept.
	CHECK_FALSE(isMemBandwidthSpike(window(10'001, 10'001), window(1'000, 1'000)));
	// An idle second window makes any traffic in the first a spike.
	CHECK(isMemBandwidthSpike(window(1, 0), window(0, 0)));
	CHECK_FALSE(isMemBandwidthSpike(window(0, 0), window(0, 0)));

	// An unusable window on either side never counts as a spike.
	auto unavailable = window(1'000, 1'000);
	unavailable.memAvail = false;
	CHECK_FALSE(isMemBandwidthSpike(window(1'000'000, 0), unavailable));
	CHECK_FALSE(isMemBandwidthSpike(unavailable, window(0, 0)));
	auto backwards = window(0, 0);
	backwards.memAfter.read = 0;
	CHECK_FALSE(isMemBandwidthSpike(window(1'000'000, 0), backwards));
}

TEST_CASE("no metric is tagged with mutually exclusive groups simultaneously")
{
	// These pairs must never co-occur on a single metric — a cross-tag would cause
	// the metric to silently appear in an unrelated column during '-d' output.
	struct ExclusivePair
	{
		MetricGroup a;
		MetricGroup b;
		std::string_view desc;
	};
	for (const auto [a, b, desc] : std::to_array<ExclusivePair>({
			 {MetricGroup::POWER, MetricGroup::TEMPERATURE, "POWER|TEMPERATURE"},
			 {MetricGroup::ECC, MetricGroup::CLOCK, "ECC|CLOCK"},
			 {MetricGroup::ECC, MetricGroup::FAN, "ECC|FAN"},
			 {MetricGroup::FAN, MetricGroup::POWER, "FAN|POWER"},
			 {MetricGroup::FAN, MetricGroup::TEMPERATURE, "FAN|TEMPERATURE"},
		 })) {
		for (const auto &m : getQueryMetrics()) {
			CHECK_MESSAGE(!(hasGroup(m.groups, a) && hasGroup(m.groups, b)), m.name,
						  " tagged with mutually exclusive groups: ", desc);
		}
	}
}

TEST_CASE("findMetric returns nullopt for unregistered metrics")
{
	CHECK_FALSE(findMetric("__no_such_metric__").has_value());
}

TEST_CASE("resolveQuery matches getMetricsByGroup for each canonical group name")
{
	// resolveQuery must return exactly the same pointers in the same order as getMetricsByGroup.
	const auto check = [](std::string_view token, MetricGroup group) {
		const auto byGroup = getMetricsByGroup(group);
		const auto byQuery = resolveQuery(token);
		REQUIRE_MESSAGE(byQuery.size() == byGroup.size(), token, ": size mismatch");
		for (std::size_t i = 0; i < byGroup.size(); ++i) {
			CHECK_MESSAGE(byQuery[i] == byGroup[i], token, ": entry ", i, " pointer differs");
		}
	};
	check("IDENTITY", MetricGroup::IDENTITY);
	check("TEMPERATURE", MetricGroup::TEMPERATURE);
	check("UTILIZATION", MetricGroup::UTILIZATION);
	check("PCI", MetricGroup::PCI);
	check("EU_ARRAY", MetricGroup::EU_ARRAY);
	check("FAN", MetricGroup::FAN);
	check("MEMORY", MetricGroup::MEMORY);
	check("POWER", MetricGroup::POWER);
	check("ECC", MetricGroup::ECC);
	check("CLOCK", MetricGroup::CLOCK);
}

TEST_CASE("resolveQuery single-letter aliases match their canonical groups")
{
	struct Alias
	{
		std::string_view letter;
		MetricGroup group;
	};
	for (const auto [letter, group] : std::to_array<Alias>({
			 {"m", MetricGroup::MEMORY},
			 {"u", MetricGroup::UTILIZATION},
			 {"c", MetricGroup::CLOCK},
			 {"e", MetricGroup::ECC},
			 {"f", MetricGroup::FAN},
			 {"t", MetricGroup::PCI},
			 {"x", MetricGroup::EU_ARRAY},
		 })) {
		const auto byGroup = getMetricsByGroup(group);
		const auto byAlias = resolveQuery(letter);
		REQUIRE_MESSAGE(byAlias.size() == byGroup.size(), letter, ": size mismatch");
		for (std::size_t i = 0; i < byGroup.size(); ++i) {
			CHECK_MESSAGE(byAlias[i] == byGroup[i], letter, ": entry ", i, " pointer differs");
		}
	}
}

TEST_CASE("resolveQuery pu expands to Temperature, Utilization, and Power metrics")
{
	// 'p' maps to POWER|TEMPERATURE; 'u' maps to UTILIZATION. All three groups are registered.
	const auto result = resolveQuery("pu");
	CHECK(result.size() ==
		  metrics::power::getPowerMetrics().size() + metrics::temperature::getTemperatureMetrics().size() +
			  metrics::utilization::getUtilizationMetrics().size() + metrics::eu_array::getEuArrayMetrics().size());
}

TEST_CASE("resolveQuery returns empty vector for unknown tokens")
{
	CHECK(resolveQuery("__no_such_metric__").empty());
	CHECK(resolveQuery("UNKNOWN_GROUP").empty());
}

TEST_CASE("power QueryMetric fields: unit, source, and group membership")
{
	for (const auto name : std::to_array<std::string_view>({"power.draw", "power.draw.gpu"})) {
		auto found = findMetric(name);
		REQUIRE(found.has_value());
		CHECK(found->unit == "W");
		CHECK(found->source == MetricSource::Live);
		CHECK(hasGroup(found->groups, MetricGroup::POWER));
	}
	for (const auto name : std::to_array<std::string_view>({"energy.consumed", "energy.consumed.gpu"})) {
		auto found = findMetric(name);
		REQUIRE(found.has_value());
		CHECK(found->unit == "J");
		CHECK(found->source == MetricSource::Live);
		CHECK(hasGroup(found->groups, MetricGroup::POWER));
	}
	for (const auto name : std::to_array<std::string_view>({"power.limit", "power.max_limit"})) {
		auto found = findMetric(name);
		REQUIRE(found.has_value());
		CHECK(found->unit == "W");
		CHECK(found->source == MetricSource::Static);
		CHECK(hasGroup(found->groups, MetricGroup::POWER));
	}
}

// ── Utilization getter logic ──────────────────────────────────────────────────
// Every utilization.* engine metric renders one figure that populateMetricCacheEnd already
// derived per tile and averaged over tiles. utilization.gpu is the busiest engine on the
// device: ZES_ENGINE_GROUP_ALL is deliberately not its source, because that group averages
// every engine on the device (XPUM-1483).

TEST_CASE_FIXTURE(ZeroDeviceFixture, "utilization.gpu getter: UNSUPPORTED when no engine data was collected")
{
	MetricValue out;
	MetricCache c; // all zeros — engines.gpu.valid == false
	CHECK(findMetric("utilization.gpu").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "utilization.gpu getter: reports the busiest-engine percentage")
{
	MetricValue out;
	MetricCache c;
	c.engines.gpu = {.percent = 99.994, .valid = true};
	CHECK(findMetric("utilization.gpu").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "99.99");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "utilization.gpu getter: an idle GPU reports 0.00, not N/A")
{
	MetricValue out;
	MetricCache c;
	c.engines.gpu.valid = true; // percent stays 0.0
	CHECK(findMetric("utilization.gpu").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "0.00");
}

// ── deriveEngineUtil ──────────────────────────────────────────────────────────
// The mapping from engine group to reported metric. Snapshots are synthetic: a window of
// 1000 driver clock units, with activeTime set to the percentage under test.

namespace {

/** Sample pair for one engine group on one tile that was `busyPercent` busy over the window. */
void addEngine(std::vector<EngineActivitySample> &before, std::vector<EngineActivitySample> &after,
			   zes_engine_group_t type, uint32_t tileId, double busyPercent)
{
	constexpr uint64_t WINDOW = 1000;
	const auto active = static_cast<uint64_t>(busyPercent / 100.0 * static_cast<double>(WINDOW));
	before.push_back({.type = type, .tileId = tileId, .activeTime = 0, .timestamp = 0});
	after.push_back({.type = type, .tileId = tileId, .activeTime = active, .timestamp = WINDOW});
}

} // namespace

TEST_CASE("deriveEngineUtil: each metric reads its own engine group")
{
	// Every figure comes out of the same snapshot pair, so a mis-wired group would show up as
	// one metric reporting another's busyness.
	std::vector<EngineActivitySample> before, after;
	addEngine(before, after, ZES_ENGINE_GROUP_COMPUTE_ALL, 0, 90.0);
	addEngine(before, after, ZES_ENGINE_GROUP_RENDER_ALL, 0, 70.0);
	addEngine(before, after, ZES_ENGINE_GROUP_MEDIA_ALL, 0, 50.0);
	addEngine(before, after, ZES_ENGINE_GROUP_COPY_ALL, 0, 30.0);

	const EngineCache engines = deriveEngineUtil(before, after);

	CHECK(engines.compute.percent == doctest::Approx(90.0));
	CHECK(engines.render.percent == doctest::Approx(70.0));
	CHECK(engines.media.percent == doctest::Approx(50.0));
	CHECK(engines.copy.percent == doctest::Approx(30.0));
	// Overall utilization is the busiest of them, not their average and not the device-wide
	// ZES_ENGINE_GROUP_ALL average — the XPUM-1483 defect.
	CHECK(engines.gpu.percent == doctest::Approx(90.0));
	for (const auto &util : {engines.gpu, engines.compute, engines.render, engines.media, engines.copy}) {
		CHECK(util.valid);
	}
}

TEST_CASE("deriveEngineUtil: a four-tile device reports the average of its tiles, not tile 0")
{
	// Reading only the first handle of each group, as the per-class metrics used to, would
	// report tile 0's 80% as the whole device.
	std::vector<EngineActivitySample> before, after;
	for (const auto &[tile, busy] :
		 std::to_array<std::pair<uint32_t, double>>({{0, 80.0}, {1, 40.0}, {2, 20.0}, {3, 0.0}})) {
		addEngine(before, after, ZES_ENGINE_GROUP_COMPUTE_ALL, tile, busy);
	}

	const EngineCache engines = deriveEngineUtil(before, after);

	CHECK(engines.compute.percent == doctest::Approx(35.0)); // (80 + 40 + 20 + 0) / 4
	CHECK(engines.gpu.percent == doctest::Approx(35.0));
	// No handle of any other class was exposed, so those stay N/A rather than reading 0%.
	CHECK_FALSE(engines.render.valid);
	CHECK_FALSE(engines.media.valid);
	CHECK_FALSE(engines.copy.valid);
}

TEST_CASE("deriveEngineUtil: overall utilization uses the per-engine counters, the classes their aggregate")
{
	// A driver exposing both tiers: the aggregate averages the class's engines, so the class
	// figure is diluted while utilization.gpu must still name the busiest single engine.
	std::vector<EngineActivitySample> before, after;
	addEngine(before, after, ZES_ENGINE_GROUP_COMPUTE_SINGLE, 0, 100.0);
	addEngine(before, after, ZES_ENGINE_GROUP_COMPUTE_SINGLE, 0, 0.0);
	addEngine(before, after, ZES_ENGINE_GROUP_COMPUTE_ALL, 0, 50.0);
	addEngine(before, after, ZES_ENGINE_GROUP_ALL, 0, 25.0);

	const EngineCache engines = deriveEngineUtil(before, after);

	CHECK(engines.gpu.percent == doctest::Approx(100.0));
	CHECK(engines.compute.percent == doctest::Approx(50.0));
}

TEST_CASE("deriveEngineUtil: no snapshots means no figures, which is not the same as idle")
{
	const EngineCache engines = deriveEngineUtil({}, {});
	for (const auto &util : {engines.gpu, engines.compute, engines.render, engines.media, engines.copy}) {
		CHECK_FALSE(util.valid);
		CHECK(util.percent == doctest::Approx(0.0));
	}
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "utilization per-engine-class getters: each reads only its own figure")
{
	// A device that exposes one engine class but not another must report the class it has and
	// N/A for the rest, rather than borrowing another class's number or reporting it as idle.
	MetricCache c;
	c.engines.compute = {.percent = 42.5, .valid = true};
	c.engines.media = {.percent = 7.25, .valid = true};

	for (const auto &[name, expected] : std::to_array<std::pair<std::string_view, std::string_view>>(
			 {{"utilization.compute", "42.50"}, {"utilization.media", "7.25"}})) {
		MetricValue out;
		CHECK(findMetric(name).value().getter(di, out, c) == ZE_RESULT_SUCCESS);
		CHECK(out == expected);
	}
	for (const auto name : std::to_array<std::string_view>({"utilization.render", "utilization.copy"})) {
		MetricValue out;
		CHECK(findMetric(name).value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	}
}

// ── Power getter logic ────────────────────────────────────────────────────────
// Live metrics (DRAW, DRAW_GPU, ENERGY_CONSUMED) ignore devInfo entirely,
// so a zero-device is sufficient — no HAL calls occur.

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: UNSUPPORTED when cardPowerBefore.ts is zero")
{
	MetricValue out;
	MetricCache c; // all zeros — before.ts == 0
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: UNSUPPORTED when after.ts < before.ts")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerBefore.ts = 200;
	c.cardPowerAfter.ts = 100;
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: N/A when timestamps are equal")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerBefore.ts = c.cardPowerAfter.ts = 100;
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: N/A when energy counter regresses")
{
	// Above the 2^18 J span, so the drop cannot be a wrap of a U18.14 counter.
	MetricValue out;
	MetricCache c;
	c.cardPowerBefore = {.energy = metrics::detail::ENERGY_WRAP_UJ + 500, .ts = 100};
	c.cardPowerAfter = {.energy = metrics::detail::ENERGY_WRAP_UJ + 400, .ts = 200};
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: accounts for a 2^18 J counter wrap")
{
	// 100 J before the wrap plus 100 J after it, over one second.
	MetricValue out;
	MetricCache c;
	c.cardPowerBefore = {.energy = metrics::detail::ENERGY_WRAP_UJ - 100'000'000, .ts = 1};
	c.cardPowerAfter = {.energy = 100'000'000, .ts = 1'000'001};
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "200.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw getter: computes watts (delta 2 000 000 µJ / 2 000 000 µs == 1.00 W)")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerBefore = {.energy = 0, .ts = 1};
	c.cardPowerAfter = {.energy = 2'000'000, .ts = 2'000'001};
	CHECK(findMetric("power.draw").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "1.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw.gpu getter: UNSUPPORTED when gpuPowerBefore.ts is zero")
{
	MetricValue out;
	MetricCache c;
	CHECK(findMetric("power.draw.gpu").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw.gpu getter: UNSUPPORTED when after.ts < before.ts")
{
	MetricValue out;
	MetricCache c;
	c.gpuPowerBefore.ts = 200;
	c.gpuPowerAfter.ts = 100;
	CHECK(findMetric("power.draw.gpu").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "power.draw.gpu getter: N/A when timestamps are equal")
{
	MetricValue out;
	MetricCache c;
	c.gpuPowerBefore.ts = c.gpuPowerAfter.ts = 100;
	CHECK(findMetric("power.draw.gpu").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "N/A");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "power.draw.gpu getter: computes watts (delta 4 000 000 µJ / 2 000 000 µs == 2.00 W)")
{
	MetricValue out;
	MetricCache c;
	c.gpuPowerBefore = {.energy = 0, .ts = 1};
	c.gpuPowerAfter = {.energy = 4'000'000, .ts = 2'000'001};
	CHECK(findMetric("power.draw.gpu").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "2.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "energy.consumed getter: UNSUPPORTED when cardPowerAfter.ts is zero")
{
	MetricValue out;
	MetricCache c;
	CHECK(findMetric("energy.consumed").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "energy.consumed getter: converts µJ to J (5 000 000 000 µJ == 5000.00 J)")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerAfter = {.energy = 5'000'000'000ULL, .ts = 1};
	CHECK(findMetric("energy.consumed").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "5000.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "energy.consumed getter: zero energy formats as 0.00 J")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerAfter = {.energy = 0, .ts = 1}; // ts != 0, so it is available
	CHECK(findMetric("energy.consumed").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "0.00");
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "energy.consumed.gpu getter: UNSUPPORTED when gpuPowerAfter.ts is zero")
{
	MetricValue out;
	MetricCache c;
	CHECK(findMetric("energy.consumed.gpu").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "energy.consumed.gpu getter: converts µJ to J (2 500 000 µJ == 2.50 J)")
{
	MetricValue out;
	MetricCache c;
	c.gpuPowerAfter = {.energy = 2'500'000ULL, .ts = 1};
	CHECK(findMetric("energy.consumed.gpu").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "2.50");
}

// The reason both fields exist: a device that enumerates a card power domain but no package
// domain reports the card counter and N/A for the package counter, rather than one name meaning
// either domain.
TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "energy.consumed reads while energy.consumed.gpu is UNSUPPORTED without a package domain")
{
	MetricValue out;
	MetricCache c;
	c.cardPowerAfter = {.energy = 128'706'060'607ULL, .ts = 1};
	// gpuPowerAfter left zeroed: power::getEnergy() found no ZES_POWER_DOMAIN_PACKAGE handle.
	CHECK(findMetric("energy.consumed").value().getter(di, out, c) == ZE_RESULT_SUCCESS);
	CHECK(out == "128706.06");
	CHECK(findMetric("energy.consumed.gpu").value().getter(di, out, c) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
}

// ── Energy sample validation ─────────────────────────────────────────────────
// Readings modelled on two BMG cards at ~200 W sampled every 500 ms while another
// tool contends for the PMT telemetry window.

namespace {

constexpr uint64_t HOST0 = 1'000'000'000;
constexpr EnergySnapshot GOOD_REF{.energy = 236'762'000'000, .ts = 26'433'136'373, .hostUs = HOST0};
/** 100 J over 500 ms on both clocks: the reading that should follow GOOD_REF. */
constexpr EnergySnapshot GOOD_NEXT{.energy = 236'862'000'000, .ts = 26'433'636'373, .hostUs = HOST0 + 500'000};

/** No pause between attempts, so the suite does not sleep on every re-read. */
constexpr std::chrono::microseconds NO_PAUSE{0};

/** A reader that replays @p readings in order, then fails; a @c std::nullopt entry is a HAL failure. */
struct ScriptedReader
{
	std::vector<std::optional<EnergySnapshot>> readings;
	std::size_t calls = 0;
	std::optional<EnergySnapshot> operator()()
	{
		const std::size_t i = calls++;
		return i < readings.size() ? readings[i] : std::nullopt;
	}
};

/** Bind @p r by reference so the test can inspect how many reads it served. */
std::function<std::optional<EnergySnapshot>()> bind(ScriptedReader &r)
{
	return [&r] { return r(); };
}

} // namespace

TEST_CASE("energyDeltaUj: plain increase, wrap, and regression")
{
	CHECK(energyDeltaUj({.energy = 100}, {.energy = 250}) == 150);
	CHECK(energyDeltaUj({.energy = metrics::detail::ENERGY_WRAP_UJ - 10}, {.energy = 5}) == 15);
	CHECK_FALSE(energyDeltaUj({.energy = metrics::detail::ENERGY_WRAP_UJ + 10}, {.energy = 5}).has_value());
}

TEST_CASE("isPlausibleEnergySample accepts a consistent reading")
{
	CHECK(isPlausibleEnergySample(GOOD_REF, GOOD_NEXT));
	CHECK(isPlausibleEnergySample({}, GOOD_NEXT)); // no reference: only the standalone checks
}

TEST_CASE("isPlausibleEnergySample rejects a zero energy reading")
{
	// Row 118 of the report: the energy dword of the wrong telemetry region.
	EnergySnapshot s = GOOD_NEXT;
	s.energy = 0;
	CHECK_FALSE(isPlausibleEnergySample(GOOD_REF, s));
	CHECK_FALSE(isPlausibleEnergySample({}, s));
}

TEST_CASE("isPlausibleEnergySample rejects a zero read after Level Zero extended it")
{
	// A 10-minute BMG dump: the counter read 0 under contention, Level Zero took the drop
	// for a wrap and reported exactly 5 * 2^18 J, which showed as a 4573.60 W spike.
	const EnergySnapshot ref{.energy = 1'308'431'420'000, .ts = 1'000'000, .hostUs = HOST0};
	const EnergySnapshot s{.energy = 5 * metrics::detail::ENERGY_WRAP_UJ, .ts = 1'500'000, .hostUs = HOST0 + 500'000};
	CHECK_FALSE(isPlausibleEnergySample(ref, s));
	CHECK_FALSE(isPlausibleEnergySample({}, s));
	EnergySnapshot near = s;
	near.energy += 1;
	CHECK(isPlausibleEnergySample(ref, near)); // only the exact multiple is the zero read
}

TEST_CASE("isPlausibleEnergySample rejects a timestamp scaled by the wrong crystal frequency")
{
	// Row 55 of the report: XTAL_COUNT divided by 24 MHz instead of 38.4 MHz.
	EnergySnapshot s = GOOD_NEXT;
	s.ts = 42'293'818'817;
	CHECK_FALSE(isPlausibleEnergySample(GOOD_REF, s));
}

TEST_CASE("isPlausibleEnergySample rejects a timestamp that disagrees with host time")
{
	EnergySnapshot s = GOOD_NEXT;
	s.ts = GOOD_REF.ts + 100'000; // 100 ms on the counter, 500 ms on the host
	CHECK_FALSE(isPlausibleEnergySample(GOOD_REF, s));
	s.ts = GOOD_REF.ts + 480'000; // within slack
	CHECK(isPlausibleEnergySample(GOOD_REF, s));
}

TEST_CASE("isPlausibleEnergySample skips the clock check without host timestamps")
{
	EnergySnapshot ref = GOOD_REF;
	EnergySnapshot s = GOOD_NEXT;
	ref.hostUs = 0;
	s.ts = GOOD_REF.ts + 100'000;
	CHECK(isPlausibleEnergySample(ref, s));
}

TEST_CASE("isPlausibleEnergySample rejects an implausible power")
{
	// A wrong-region energy read that happens to land above the reference.
	EnergySnapshot s = GOOD_NEXT;
	s.energy = GOOD_REF.energy + 63'000'000'000;
	CHECK_FALSE(isPlausibleEnergySample(GOOD_REF, s));
}

TEST_CASE("isPlausibleEnergySample accepts a counter wrap")
{
	const EnergySnapshot ref{.energy = metrics::detail::ENERGY_WRAP_UJ - 50'000'000, .ts = 1'000'000, .hostUs = HOST0};
	const EnergySnapshot s{.energy = 50'000'000, .ts = 1'500'000, .hostUs = HOST0 + 500'000};
	CHECK(isPlausibleEnergySample(ref, s));
}

TEST_CASE("isPlausibleEnergySample rejects an energy change at an unchanged timestamp")
{
	EnergySnapshot s = GOOD_REF;
	s.hostUs += 1'000;
	CHECK(isPlausibleEnergySample(GOOD_REF, s)); // same latch read twice
	s.energy += 1;
	CHECK_FALSE(isPlausibleEnergySample(GOOD_REF, s));
}

TEST_CASE("sampleEnergy accepts the first plausible reading without re-reading")
{
	ScriptedReader r{.readings = {GOOD_NEXT}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.energy == GOOD_NEXT.energy);
	CHECK(r.calls == 1);
}

TEST_CASE("sampleEnergy re-reads past a transient corrupt reading")
{
	EnergySnapshot bad = GOOD_NEXT;
	bad.energy = 0;
	EnergySnapshot good = GOOD_NEXT;
	good.hostUs += 100;
	good.ts += 100;
	ScriptedReader r{.readings = {bad, good}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.ts == good.ts);
	CHECK(r.calls == 2);
}

TEST_CASE("sampleEnergy rebaselines past an extended zero read instead of reporting a spike")
{
	// After the zero read Level Zero keeps the extra 2^18 J, so the re-reads agree with
	// each other but not with ref: the window is dropped and the next one starts from them.
	const EnergySnapshot ref{.energy = 1'308'431'420'000, .ts = 1'000'000, .hostUs = HOST0};
	const EnergySnapshot zero{
		.energy = 5 * metrics::detail::ENERGY_WRAP_UJ, .ts = 1'500'000, .hostUs = HOST0 + 500'000};
	const EnergySnapshot second{.energy = 1'570'778'770'000, .ts = 1'510'000, .hostUs = HOST0 + 510'000};
	const EnergySnapshot third{.energy = 1'570'780'770'000, .ts = 1'520'000, .hostUs = HOST0 + 520'000};
	ScriptedReader r{.readings = {zero, second, third}};
	const auto sample = sampleEnergy(bind(r), ref, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::REBASELINE);
	CHECK(sample.reading.ts == third.ts);
	CHECK(r.calls == metrics::detail::ENERGY_READ_ATTEMPTS);
}

TEST_CASE("sampleEnergy rejects when every reading is corrupt")
{
	EnergySnapshot bad = GOOD_NEXT;
	bad.energy = 0;
	ScriptedReader r{.readings = {bad, bad, bad, GOOD_NEXT}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::REJECTED);
	CHECK(r.calls == metrics::detail::ENERGY_READ_ATTEMPTS);
}

TEST_CASE("sampleEnergy rebaselines when the reference is the corrupt reading")
{
	// The window was opened by a glitched timestamp; fresh reads agree with each other.
	EnergySnapshot badRef = GOOD_REF;
	badRef.ts = 42'293'818'817;
	EnergySnapshot second = GOOD_NEXT;
	second.ts += 100;
	second.hostUs += 100;
	second.energy += 20'000;
	EnergySnapshot third = second;
	third.ts += 100;
	third.hostUs += 100;
	third.energy += 20'000;
	ScriptedReader r{.readings = {GOOD_NEXT, second, third}};
	const auto sample = sampleEnergy(bind(r), badRef, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::REBASELINE);
	CHECK(sample.reading.ts == third.ts);
	CHECK(r.calls == metrics::detail::ENERGY_READ_ATTEMPTS);
}

TEST_CASE("sampleEnergy does not rebaseline on a reading that follows a zero-timestamp reading")
{
	// A zero-timestamp read followed by one with a far-ahead timestamp must not be taken as two
	// agreeing reads: the good reference is kept and the third read closes the window.
	EnergySnapshot zeroTs = GOOD_NEXT;
	zeroTs.ts = 0;
	EnergySnapshot farAhead = GOOD_NEXT;
	farAhead.ts = 43'066'531'008;
	EnergySnapshot good = GOOD_NEXT;
	good.ts += 200;
	good.hostUs += 200;
	ScriptedReader r{.readings = {zeroTs, farAhead, good}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.ts == good.ts);
	CHECK(r.calls == 3);
}

TEST_CASE("sampleEnergy does not rebaseline on corrupt re-reads that share a timestamp")
{
	// Two corrupt reads with the same timestamp but different energies do not agree with each
	// other, so the good reference is kept and the third read closes the window.
	EnergySnapshot bad1 = GOOD_NEXT;
	bad1.energy = GOOD_REF.energy + 63'000'000'000;
	EnergySnapshot bad2 = bad1;
	bad2.energy += 1'000'000'000;
	bad2.hostUs += 100;
	EnergySnapshot good = GOOD_NEXT;
	good.ts += 200;
	good.hostUs += 200;
	ScriptedReader r{.readings = {bad1, bad2, good}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.ts == good.ts);
	CHECK(r.calls == 3);
}

TEST_CASE("sampleEnergy keeps a good reference past two agreeing wrong-frequency reads")
{
	// Two reads 100 µs apart on the host, both scaled by 24 MHz instead of 38.4 MHz: 160 µs
	// apart on the counter, so they agree with each other. The third read is good again.
	EnergySnapshot wrong1 = GOOD_NEXT;
	wrong1.ts = 42'293'818'817;
	EnergySnapshot wrong2 = wrong1;
	wrong2.ts += 160;
	wrong2.hostUs += 100;
	wrong2.energy += 20'000;
	EnergySnapshot good = GOOD_NEXT;
	good.ts += 200;
	good.hostUs += 200;
	good.energy += 40'000;
	ScriptedReader r{.readings = {wrong1, wrong2, good}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.ts == good.ts);
	CHECK(r.calls == 3);
}

TEST_CASE("sampleEnergy rebaselines on an agreeing pair when the last read fails")
{
	EnergySnapshot badRef = GOOD_REF;
	badRef.ts = 42'293'818'817;
	EnergySnapshot second = GOOD_NEXT;
	second.ts += 100;
	second.hostUs += 100;
	second.energy += 20'000;
	ScriptedReader r{.readings = {GOOD_NEXT, second}}; // third read hits a HAL failure
	const auto sample = sampleEnergy(bind(r), badRef, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::REBASELINE);
	CHECK(sample.reading.ts == second.ts);
}

TEST_CASE("sampleEnergy reports a HAL failure")
{
	ScriptedReader r;
	CHECK(sampleEnergy(bind(r), GOOD_REF, NO_PAUSE).status == EnergySampleStatus::FAILED);
	CHECK(r.calls == metrics::detail::ENERGY_READ_ATTEMPTS);
}

TEST_CASE("sampleEnergy re-reads past a transient HAL failure")
{
	EnergySnapshot good = GOOD_NEXT;
	good.hostUs += 100;
	good.ts += 100;
	ScriptedReader r{.readings = {std::nullopt, good}};
	const auto sample = sampleEnergy(bind(r), GOOD_REF, NO_PAUSE);
	CHECK(sample.status == EnergySampleStatus::ACCEPTED);
	CHECK(sample.reading.ts == good.ts);
	CHECK(r.calls == 2);
}

TEST_CASE("sampleEnergy pauses between attempts")
{
	using clock = std::chrono::steady_clock;
	constexpr std::chrono::microseconds pause{std::chrono::milliseconds{5}};
	std::vector<clock::time_point> at;
	const auto sample = sampleEnergy(
		[&]() -> std::optional<EnergySnapshot> {
			at.push_back(clock::now());
			return std::nullopt;
		},
		GOOD_REF, pause);
	CHECK(sample.status == EnergySampleStatus::FAILED);
	REQUIRE(at.size() == metrics::detail::ENERGY_READ_ATTEMPTS);
	for (std::size_t i = 1; i < at.size(); ++i) {
		CHECK(at[i] - at[i - 1] >= pause);
	}
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous holds the last trusted power reading")
{
	// prev's End discarded its reading, so its after-snapshots are zeroed: the next window must
	// open from prev's before-snapshots rather than from nothing.
	MetricCache prev;
	prev.cardPowerBefore = GOOD_REF;
	prev.gpuPowerBefore = GOOD_REF;
	prev.populated = true;

	const MetricCache curr = populateMetricCacheContinuous(di, prev, MetricInput::NONE);

	CHECK(curr.cardPowerBefore.ts == GOOD_REF.ts);
	CHECK(curr.cardPowerBefore.energy == GOOD_REF.energy);
	CHECK(curr.gpuPowerBefore.ts == GOOD_REF.ts);
}

TEST_CASE("MetricCache default values are zero and all flags false")
{
	const MetricCache cache;
	CHECK(cache.inputs == MetricInput::NONE);
	// Availability flags
	CHECK_FALSE(cache.populated);
	CHECK_FALSE(cache.pcieAvail);
	CHECK_FALSE(cache.pcieBandwidthAvail);
	CHECK_FALSE(cache.pcieReplayAvail);
	CHECK_FALSE(cache.memAvail);
	CHECK_FALSE(cache.engineAvail);
	CHECK_FALSE(cache.powerAvail);
	CHECK_FALSE(cache.euAvail);
	// PCIe snapshots
	CHECK(cache.pcieBefore.tx == 0);
	CHECK(cache.pcieBefore.rx == 0);
	CHECK(cache.pcieBefore.timeUs == 0);
	CHECK(cache.pcieAfter.tx == 0);
	CHECK(cache.pcieAfter.rx == 0);
	CHECK(cache.pcieAfter.timeUs == 0);
	CHECK(cache.pcieReplay == 0);
	// Power snapshots (whole-card and package domains)
	CHECK(cache.cardPowerBefore.energy == 0);
	CHECK(cache.cardPowerBefore.ts == 0);
	CHECK(cache.cardPowerAfter.energy == 0);
	CHECK(cache.cardPowerAfter.ts == 0);
	CHECK(cache.gpuPowerBefore.energy == 0);
	CHECK(cache.gpuPowerBefore.ts == 0);
	CHECK(cache.gpuPowerAfter.energy == 0);
	CHECK(cache.gpuPowerAfter.ts == 0);
	// Memory snapshots
	CHECK(cache.memBefore.read == 0);
	CHECK(cache.memBefore.write == 0);
	CHECK(cache.memBefore.ts == 0);
	CHECK(cache.memAfter.read == 0);
	CHECK(cache.memAfter.write == 0);
	CHECK(cache.memAfter.ts == 0);
	CHECK(cache.memMaxBandwidth == 0);
	// Engine samples and the figures derived from them
	CHECK(cache.engineSamplesBefore.empty());
	CHECK(cache.engineSamplesAfter.empty());
	for (const auto &util :
		 {cache.engines.gpu, cache.engines.compute, cache.engines.render, cache.engines.media, cache.engines.copy}) {
		CHECK(util.percent == doctest::Approx(0.0));
		CHECK_FALSE(util.valid);
	}
	// EU metrics
	CHECK(cache.euSample.euActive == 0);
	CHECK(cache.euSample.euStall == 0);
	CHECK(cache.euSample.euIdle == 0);
}

// ── inputsOf / MetricInput ─────────────────────────────────────────────────────

TEST_CASE("inputsOf: empty field list needs no sampling") { CHECK(inputsOf({}) == MetricInput::NONE); }

TEST_CASE("inputsOf: static identity fields need no sampling")
{
	// The whole point of the gating: selecting only these must not drag in the measurement
	// window or the OA metric streamer.
	for (const std::string_view name : {"name", "index", "uuid", "pci.bus_id", "driver_version"}) {
		const auto fields = resolveQuery(name);
		REQUIRE(fields.size() == 1);
		CHECK(inputsOf(fields) == MetricInput::NONE);
	}
}

TEST_CASE("inputsOf: fields whose getter queries the HAL directly need no sampling")
{
	for (const std::string_view name : {"temperature.gpu", "memory.used", "fan.speed", "clocks.current.graphics"}) {
		const auto fields = resolveQuery(name);
		REQUIRE(fields.size() == 1);
		CHECK(inputsOf(fields) == MetricInput::NONE);
	}
}

TEST_CASE("inputsOf: only EU fields request the OA metric streamer")
{
	for (const std::string_view name : {"eu.active", "eu.stall", "eu.idle"}) {
		const auto fields = resolveQuery(name);
		REQUIRE(fields.size() == 1);
		CHECK(hasInput(inputsOf(fields), MetricInput::EU));
	}
	// utilization.gpu is the busiest engine, from sysman or fdinfo; it never opens the streamer.
	const auto gpuUtil = resolveQuery("utilization.gpu");
	REQUIRE(gpuUtil.size() == 1);
	CHECK_FALSE(hasInput(inputsOf(gpuUtil), MetricInput::EU));
	CHECK(hasInput(inputsOf(gpuUtil), MetricInput::ENGINE));
	CHECK(hasInput(inputsOf(gpuUtil), MetricInput::FDINFO));

	// The other engine classes have no EU path and must not pay for the streamer.
	for (const std::string_view name : {"utilization.compute", "utilization.render", "utilization.copy"}) {
		const auto fields = resolveQuery(name);
		REQUIRE(fields.size() == 1);
		CHECK_FALSE(hasInput(inputsOf(fields), MetricInput::EU));
		CHECK(hasInput(inputsOf(fields), MetricInput::ENGINE));
	}
}

TEST_CASE("inputsOf: each delta-sampled group is requested by its own fields")
{
	struct Expect
	{
		std::string_view field;
		MetricInput input;
	};
	for (const auto &[field, input] : std::to_array<Expect>({
			 {"power.draw", MetricInput::POWER},
			 {"energy.consumed", MetricInput::POWER},
			 {"pcie.tx.throughput", MetricInput::PCIE},
			 {"pcie.replay.counter", MetricInput::PCIE},
			 {"memory.read.bandwidth", MetricInput::MEMBW},
			 {"memory.bandwidth.utilization", MetricInput::MEMBW},
		 })) {
		const auto fields = resolveQuery(field);
		REQUIRE(fields.size() == 1);
		CHECK(hasInput(inputsOf(fields), input));
	}
}

TEST_CASE("inputsOf: unions the inputs of every selected field")
{
	const auto fields = resolveQuery("temperature.gpu,power.draw,eu.active");
	REQUIRE(fields.size() == 3);
	const MetricInput inputs = inputsOf(fields);
	CHECK(hasInput(inputs, MetricInput::POWER));
	CHECK(hasInput(inputs, MetricInput::EU));
}

TEST_CASE("inputsOf: a metric declaring an input is always Live")
{
	// A Static field is by definition not derived from a sampling window, so declaring an input
	// on one would make the registry self-contradictory.
	for (const QueryMetric &m : getQueryMetrics()) {
		if (m.inputs != MetricInput::NONE) {
			CHECK(m.source == MetricSource::Live);
		}
	}
}

// ── populateMetricCache* ──────────────────────────────────────────────────────

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheBegin stamps inputs onto the returned cache")
{
	// populateMetricCacheEnd takes no inputs parameter of its own: it must read whatever
	// populateMetricCacheBegin stamped onto the cache, so the two halves cannot disagree.
	const MetricCache cache = populateMetricCacheBegin(di, MetricInput::EU | MetricInput::POWER);
	CHECK(cache.inputs == (MetricInput::EU | MetricInput::POWER));
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheBegin: MetricInput::NONE skips all sampling")
{
	// Nothing is read, so nothing is sampled: the cache stays at its default state.
	const MetricCache cache = populateMetricCacheBegin(di, MetricInput::NONE);
	CHECK_FALSE(cache.populated);
	CHECK_FALSE(cache.pcieAvail);
	CHECK(cache.engineSamplesBefore.empty());
	CHECK(cache.fdinfoSnap.empty());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheEnd: excluded sampling leaves its availability flag false")
{
	MetricCache cache = populateMetricCacheBegin(di, MetricInput::NONE);
	populateMetricCacheEnd(di, cache);

	CHECK(cache.populated);
	CHECK_FALSE(cache.engineAvail);
	CHECK_FALSE(cache.pcieAvail);
	CHECK_FALSE(cache.memAvail);
	CHECK_FALSE(cache.euAvail);
	CHECK_FALSE(cache.powerAvail);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheEnd: stale EU data is cleared even when EU is not requested")
{
	// Gating must not become a way to leak a previous tick's EU sample through.
	MetricCache cache;
	cache.inputs = MetricInput::NONE;
	cache.euAvail = true;
	cache.euSample.euActive = 999;

	populateMetricCacheEnd(di, cache);

	CHECK_FALSE(cache.euAvail);
	CHECK(cache.euSample.euActive == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "populateMetricCacheEnd: stale power snapshots are cleared even when POWER is not requested")
{
	// The power getters (e.g. energy.consumed) read cardPowerAfter/gpuPowerAfter directly
	// rather than checking powerAvail, so a stale snapshot from a previous tick must be
	// cleared, not merely left behind an avail flag that those getters never look at.
	MetricCache cache;
	cache.inputs = MetricInput::NONE;
	cache.cardPowerAfter = {.energy = 12345, .ts = 999};
	cache.gpuPowerAfter = {.energy = 6789, .ts = 999};

	populateMetricCacheEnd(di, cache);

	CHECK(cache.cardPowerAfter.ts == 0);
	CHECK(cache.gpuPowerAfter.ts == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "populateMetricCacheEnd: stale memAvail/memAfter are cleared even when MEMBW is not requested")
{
	MetricCache cache;
	cache.inputs = MetricInput::NONE;
	cache.memAvail = true;
	cache.memAfter = {.read = 111, .write = 222, .ts = 999};

	populateMetricCacheEnd(di, cache);

	CHECK_FALSE(cache.memAvail);
	CHECK(cache.memAfter.ts == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "populateMetricCacheEnd: stale fdinfo utilization is cleared even when FDINFO is not requested")
{
	// utilization.* getters check cache.fdinfoCompute etc. with has_value(), so a stale
	// optional from a previous tick would render as real data instead of falling through.
	MetricCache cache;
	cache.inputs = MetricInput::NONE;
	cache.fdinfoCompute = 42.0F;
	cache.fdinfoRender = 42.0F;
	cache.fdinfoMedia = 42.0F;
	cache.fdinfoCopy = 42.0F;

	populateMetricCacheEnd(di, cache);

	CHECK_FALSE(cache.fdinfoCompute.has_value());
	CHECK_FALSE(cache.fdinfoRender.has_value());
	CHECK_FALSE(cache.fdinfoMedia.has_value());
	CHECK_FALSE(cache.fdinfoCopy.has_value());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheBegin returns unpopulated cache")
{
	const MetricCache cache = populateMetricCacheBegin(di);
	CHECK_FALSE(cache.populated);
	CHECK_FALSE(cache.pcieAvail);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheEnd marks cache as populated")
{
	MetricCache cache = populateMetricCacheBegin(di);
	REQUIRE_FALSE(cache.populated);
	populateMetricCacheEnd(di, cache);
	CHECK(cache.populated);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheEnd: availability flags are false when HAL data is absent")
{
	MetricCache cache = populateMetricCacheBegin(di);
	populateMetricCacheEnd(di, cache);

	CHECK_FALSE(cache.engineAvail);
	CHECK_FALSE(cache.pcieAvail);
	CHECK_FALSE(cache.memAvail);
	CHECK_FALSE(cache.euAvail);
	// powerAvail requires advancing timestamps from both Begin and End; the zero device
	// returns constant/zero timestamps, so powerAvail is false.
	CHECK_FALSE(cache.powerAvail);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "populateMetricCacheEnd: stale euAvail/euSample are cleared even when HAL call fails")
{
	// Simulate a cache that already holds EU data from a previous tick (e.g. the caller
	// reuses a MetricCache rather than constructing a fresh one via populateMetricCacheBegin).
	MetricCache cache;
	cache.inputs = MetricInput::EU; // Request EU sampling so the HAL call below is actually attempted.
	cache.euAvail = true;
	cache.euSample.euActive = 999;
	cache.euSample.euStall = 111;
	cache.euSample.euIdle = 222;

	// ZeroDeviceFixture has a null deviceHdl, so the EU HAL call will fail.
	populateMetricCacheEnd(di, cache);

	// The stale values must be overwritten, not preserved.
	CHECK_FALSE(cache.euAvail);
	CHECK(cache.euSample.euActive == 0);
	CHECK(cache.euSample.euStall == 0);
	CHECK(cache.euSample.euIdle == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous promotes prev after-samples into curr before-slots")
{
	MetricCache prev;
	prev.cardPowerAfter.energy = 12345;
	prev.cardPowerAfter.ts = 67890;
	prev.gpuPowerAfter.energy = 11111;
	prev.gpuPowerAfter.ts = 22222;
	prev.pcieAfter.tx = 33333;
	prev.pcieAfter.rx = 44444;
	prev.pcieAfter.timeUs = 55555;
	prev.pcieReplay = 99;
	prev.pcieAvail = true;
	prev.memAfter.read = 66666;
	prev.memAfter.write = 77777;
	prev.memAfter.ts = 88888;
	prev.memMaxBandwidth = 10000;
	prev.engines.gpu = {.percent = 75.0, .valid = true};
	prev.engines.compute = {.percent = 60.0, .valid = true};
	prev.engineSamplesAfter = {
		{.type = ZES_ENGINE_GROUP_COMPUTE_SINGLE, .tileId = 0, .activeTime = 700, .timestamp = 1200},
		{.type = ZES_ENGINE_GROUP_COPY_SINGLE, .tileId = 1, .activeTime = 50, .timestamp = 1200},
	};
	prev.populated = true;
	// An "unknown" serial number and when to query it again: dropping the deadline would query
	// it on every iteration.
	prev.serialNumber = "unknown";
	prev.serialRetryAt = std::chrono::steady_clock::now() + std::chrono::minutes{1};

	const MetricCache curr = populateMetricCacheContinuous(di, prev);

	CHECK(curr.serialNumber == prev.serialNumber);
	CHECK(curr.serialRetryAt == prev.serialRetryAt);
	CHECK(curr.cardPowerBefore.energy == prev.cardPowerAfter.energy);
	CHECK(curr.cardPowerBefore.ts == prev.cardPowerAfter.ts);
	CHECK(curr.gpuPowerBefore.energy == prev.gpuPowerAfter.energy);
	CHECK(curr.gpuPowerBefore.ts == prev.gpuPowerAfter.ts);
	CHECK(curr.pcieBefore.tx == prev.pcieAfter.tx);
	CHECK(curr.pcieBefore.rx == prev.pcieAfter.rx);
	CHECK(curr.pcieBefore.timeUs == prev.pcieAfter.timeUs);
	// pcieReplay is always overwritten by populateMetricCacheEnd (new counter on success,
	// zero on failure). With a null device handle the end sample fails, so it is zero here.
	CHECK(curr.pcieReplay == 0ULL);
	CHECK(curr.memBefore.read == prev.memAfter.read);
	CHECK(curr.memBefore.write == prev.memAfter.write);
	CHECK(curr.memBefore.ts == prev.memAfter.ts);
	CHECK(curr.memMaxBandwidth == prev.memMaxBandwidth);
	// The percentages prev derived describe prev's window, so they must not be carried over;
	// with a null device handle the fresh sample fails and they revert to unavailable.
	CHECK_FALSE(curr.engines.gpu.valid);
	CHECK_FALSE(curr.engines.compute.valid);
	// The raw counters they were derived from are what a new window needs as its baseline;
	// without them every continuous tick would report no utilization at all.
	REQUIRE(curr.engineSamplesBefore.size() == prev.engineSamplesAfter.size());
	for (std::size_t i = 0; i < curr.engineSamplesBefore.size(); ++i) {
		CHECK(curr.engineSamplesBefore[i].type == prev.engineSamplesAfter[i].type);
		CHECK(curr.engineSamplesBefore[i].tileId == prev.engineSamplesAfter[i].tileId);
		CHECK(curr.engineSamplesBefore[i].activeTime == prev.engineSamplesAfter[i].activeTime);
		CHECK(curr.engineSamplesBefore[i].timestamp == prev.engineSamplesAfter[i].timestamp);
	}
	CHECK(curr.populated);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "populateMetricCacheContinuous: EU metrics are re-sampled fresh, not carried over from prev")
{
	MetricCache prev;
	prev.euSample.euActive = 800;
	prev.euSample.euStall = 100;
	prev.euSample.euIdle = 100;
	prev.euAvail = true;
	prev.populated = true;

	const MetricCache curr = populateMetricCacheContinuous(di, prev);

	// EU data must NOT be promoted from prev. With a null device handle the
	// fresh HAL sample fails, so the EU fields revert to their zero defaults.
	CHECK_FALSE(curr.euAvail);
	CHECK(curr.euSample.euActive == 0);
	CHECK(curr.euSample.euStall == 0);
	CHECK(curr.euSample.euIdle == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous: pcieAvail is cleared when the end HAL call fails")
{
	MetricCache prev;
	prev.pcieAfter.tx = 100;
	prev.pcieAfter.rx = 200;
	prev.pcieAfter.timeUs = 500;
	prev.pcieAvail = true;
	prev.populated = true;

	const MetricCache curr = populateMetricCacheContinuous(di, prev);

	CHECK(curr.pcieBefore.tx == 100ULL);
	CHECK(curr.pcieBefore.rx == 200ULL);
	CHECK(curr.pcieBefore.timeUs == 500ULL);
	// End sample failed (null zesDeviceHdl), so the availability flag is cleared.
	CHECK_FALSE(curr.pcieAvail);
	// pcieReplay must be zero — not the stale value carried from prev — when end sample fails.
	CHECK(curr.pcieReplay == 0ULL);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous: pcieAvail recovers after a bad tick (no latch)")
{
	// Simulate a tick where pcieAvail was false (e.g. non-advancing timestamp),
	// but prev.pcieAfter holds a valid snapshot (timeUs != 0).
	// pcieAvail for the NEW interval must be derived from the snapshot validity,
	// not from prev.pcieAvail — otherwise a single bad tick latches it false forever.
	MetricCache prev;
	prev.pcieAfter.tx = 400;
	prev.pcieAfter.rx = 500;
	prev.pcieAfter.timeUs = 1000; // non-zero: snapshot is usable as a before-sample
	prev.pcieAvail = false;		  // previous delta was invalid (e.g. timestamp didn't advance)
	prev.populated = true;

	const MetricCache curr = populateMetricCacheContinuous(di, prev);

	// before-slots must be promoted from prev.pcieAfter regardless of prev.pcieAvail.
	CHECK(curr.pcieBefore.tx == 400ULL);
	CHECK(curr.pcieBefore.rx == 500ULL);
	CHECK(curr.pcieBefore.timeUs == 1000ULL);
	// With a null zesDeviceHdl the end sample still fails, so curr.pcieAvail is false here,
	// but the path leading to false is "end failed", not "before was invalid".
	// The key invariant: curr would become available once a real device provides a valid end sample.
	CHECK_FALSE(curr.pcieAvail); // end sample failed on ZeroDeviceFixture, as expected
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCacheContinuous: engineAvail is false when the end sample fails")
{
	// A promoted baseline is only half of a window: engineAvail must stay false until the
	// device also produces the closing snapshot, which a null device handle never does.
	MetricCache prev;
	prev.engineSamplesAfter = {
		{.type = ZES_ENGINE_GROUP_COMPUTE_ALL, .tileId = 0, .activeTime = 100, .timestamp = 1000}};
	prev.populated = true;

	const MetricCache curr = populateMetricCacheContinuous(di, prev);

	REQUIRE_FALSE(curr.engineSamplesBefore.empty());
	CHECK(curr.engineSamplesAfter.empty());
	CHECK_FALSE(curr.engineAvail);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCache one-shot wrapper returns populated cache")
{
	// Pass a zero window so this test does not block in CI.
	const MetricCache cache = populateMetricCache(di, std::chrono::milliseconds{0});
	CHECK(cache.populated);
	CHECK_FALSE(cache.engineAvail);
	CHECK_FALSE(cache.pcieAvail);
	CHECK_FALSE(cache.memAvail);
	CHECK_FALSE(cache.euAvail);
	// powerAvail requires advancing timestamps; zero device returns constant timestamps.
	CHECK_FALSE(cache.powerAvail);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "populateMetricCache skips the sleep when MetricInput::NONE is requested")
{
	// A multi-second window would make this test visibly slow if the sleep were not skipped,
	// since populateMetricCacheBegin is a no-op for MetricInput::NONE and there is nothing to
	// wait on.
	const auto start = std::chrono::steady_clock::now();
	const MetricCache cache = populateMetricCache(di, std::chrono::seconds{5}, MetricInput::NONE);
	const auto elapsed = std::chrono::steady_clock::now() - start;

	CHECK(cache.populated);
	CHECK(elapsed < std::chrono::seconds{1});
}

// -- clock fields added for the full device report ---------------------------------------

TEST_CASE("describeClockList: evenly spaced clocks are summarised as a range")
{
	CHECK(metrics::clock::describeClockList(std::vector<double>{400, 450, 500, 550, 600}) == "400-600 step 50");
	CHECK(metrics::clock::describeClockList(std::vector<double>{300, 400, 500}) == "300-500 step 100");
}

TEST_CASE("describeClockList: short, uneven or descending lists are written out")
{
	CHECK(metrics::clock::describeClockList({}).empty());
	CHECK(metrics::clock::describeClockList(std::vector<double>{400}) == "400");
	CHECK(metrics::clock::describeClockList(std::vector<double>{400, 450}) == "400; 450");
	CHECK(metrics::clock::describeClockList(std::vector<double>{400, 450, 500, 550, 2850}) ==
		  "400; 450; 500; 550; 2850");
	CHECK(metrics::clock::describeClockList(std::vector<double>{600, 500, 400}) == "600; 500; 400");
	CHECK(metrics::clock::describeClockList(std::vector<double>{400, 400, 400}) == "400; 400; 400");
}

TEST_CASE("describeClockList: a list never contains a comma, so it cannot break CSV output")
{
	CHECK(metrics::clock::describeClockList(std::vector<double>{1, 2, 4, 8}).find(',') == std::string::npos);
	CHECK(metrics::clock::describeClockList(std::vector<double>{1, 2, 3, 4}).find(',') == std::string::npos);
}

TEST_CASE("clocks.supported.graphics is a Static SUPPORTED_CLOCKS field in MHz")
{
	const auto field = findMetric("clocks.supported.graphics");
	REQUIRE(field.has_value());
	CHECK(field->unit == "MHz");
	CHECK(field->source == MetricSource::Static);
	CHECK(field->groups == MetricGroup::SUPPORTED_CLOCKS);
}

TEST_CASE("the SUPPORTED_CLOCKS section parses and selects its fields")
{
	CHECK(hasGroup(parseGroupMask("supported_clocks"), MetricGroup::SUPPORTED_CLOCKS));
	CHECK_FALSE(getMetricsByGroup(MetricGroup::SUPPORTED_CLOCKS).empty());
	// The new section has no one-letter shortcut, so no letter selects it.
	CHECK_FALSE(hasGroup(parseGroupMask("p"), MetricGroup::SUPPORTED_CLOCKS));
}

TEST_CASE("fields no current device reports are not in the registry")
{
	// memory.offline_pages, power.limit.default, power.limit.min and ecc.mode.pending are back: the
	// query report leaves them out where the driver lacks them, and --verbose says Not Supported.
	for (const std::string_view name : {"retired_pages.count"}) {
		CHECK_FALSE_MESSAGE(findMetric(name).has_value(), name);
	}
	CHECK(parseGroupMask("page_retirement") == MetricGroup::NONE);
}

TEST_CASE("throttle reasons: each is one distinct flag with a distinct registry field")
{
	const auto &reasons = metrics::clock::THROTTLE_REASONS;
	for (std::size_t i = 0; i < reasons.size(); ++i) {
		CHECK_MESSAGE(std::popcount(static_cast<uint32_t>(reasons[i].flag)) == 1, reasons[i].metricName);
		for (std::size_t j = i + 1; j < reasons.size(); ++j) {
			CHECK(reasons[i].flag != reasons[j].flag);
			CHECK(reasons[i].metricName != reasons[j].metricName);
			CHECK(reasons[i].key != reasons[j].key);
			CHECK(reasons[i].shortName != reasons[j].shortName);
		}
	}
}

TEST_CASE("throttle reasons: every one is in the registry as a Live PERFORMANCE field")
{
	for (const auto &reason : metrics::clock::THROTTLE_REASONS) {
		const auto field = findMetric(reason.metricName);
		REQUIRE_MESSAGE(field.has_value(), reason.metricName);
		CHECK(field->groups == MetricGroup::PERFORMANCE);
		CHECK(field->source == MetricSource::Live);
		CHECK(field->inputs == MetricInput::NONE);
		CHECK_FALSE(field->description.empty());
	}
	CHECK(getMetricsByGroup(MetricGroup::PERFORMANCE).size() >= metrics::clock::THROTTLE_REASONS.size());
	CHECK(hasGroup(parseGroupMask("PERFORMANCE"), MetricGroup::PERFORMANCE));
	CHECK_FALSE(hasGroup(parseGroupMask("p"), MetricGroup::PERFORMANCE));
}

TEST_CASE("clocks.requested.graphics is a Live CLOCK field in MHz")
{
	const auto field = findMetric("clocks.requested.graphics");
	REQUIRE(field.has_value());
	CHECK(field->unit == "MHz");
	CHECK(field->source == MetricSource::Live);
	CHECK(field->groups == MetricGroup::CLOCK);
	CHECK(field->inputs == MetricInput::NONE);
}

// -- scheduler mode field added for the full device report --------------------------------

TEST_CASE("schedulerModeName: each mode has the word the config command uses")
{
	using metrics::mode::schedulerModeName;
	CHECK(schedulerModeName(ZES_SCHED_MODE_TIMEOUT) == "timeout");
	CHECK(schedulerModeName(ZES_SCHED_MODE_TIMESLICE) == "timeslice");
	CHECK(schedulerModeName(ZES_SCHED_MODE_EXCLUSIVE) == "exclusive");
	CHECK(schedulerModeName(ZES_SCHED_MODE_COMPUTE_UNIT_DEBUG) == "unknown");
	CHECK(schedulerModeName(static_cast<zes_sched_mode_t>(0x7fffffff)) == "unknown");
}

TEST_CASE("scheduler.mode is the Static COMPUTE field")
{
	const auto field = findMetric("scheduler.mode");
	REQUIRE(field.has_value());
	CHECK(field->groups == MetricGroup::COMPUTE);
	CHECK(field->source == MetricSource::Static);
	CHECK(getMetricsByGroup(MetricGroup::COMPUTE).size() == 1);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "scheduler.mode: a device with no scheduler reports it unsupported")
{
	const MetricCache cache;
	const auto field = findMetric("scheduler.mode");
	REQUIRE(field.has_value());
	MetricValue out = "untouched";
	CHECK(field->getter(di, out, cache) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(out == "untouched");
}

// -- persistence mode field, mapped from the standby promotion mode -----------------------

TEST_CASE("persistenceModeName: NEVER keeps the device out of standby, DEFAULT lets it in")
{
	using metrics::mode::persistenceModeName;
	CHECK(persistenceModeName(ZES_STANDBY_PROMO_MODE_NEVER) == "Enabled");
	CHECK(persistenceModeName(ZES_STANDBY_PROMO_MODE_DEFAULT) == "Disabled");
	CHECK(persistenceModeName(ZES_STANDBY_PROMO_MODE_FORCE_UINT32) == "unknown");
	// The first value past the last mode the spec defines.
	constexpr auto UNLISTED_MODE = static_cast<zes_standby_promo_mode_t>(ZES_STANDBY_PROMO_MODE_NEVER + 1);
	CHECK(persistenceModeName(UNLISTED_MODE) == "unknown");
}

TEST_CASE("persistence.mode is the Static IDENTITY field")
{
	const auto field = findMetric("persistence.mode");
	REQUIRE(field.has_value());
	CHECK(field->groups == MetricGroup::IDENTITY);
	CHECK(field->source == MetricSource::Static);
	CHECK(field->inputs == MetricInput::NONE);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "persistence.mode: a device with no standby domain reports it unsupported")
{
	const MetricCache cache;
	const auto field = findMetric("persistence.mode");
	REQUIRE(field.has_value());
	MetricValue out = "untouched";
	CHECK(field->getter(di, out, cache) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(out == "untouched");
}

// -- addressing mode field, mapped from the shared system allocation capabilities ----------

TEST_CASE("addressingModeName: any shared system access capability is HMM, none is None")
{
	using metrics::mode::addressingModeName;
	CHECK(addressingModeName(0) == "None");
	for (const ze_memory_access_cap_flags_t cap :
		 {ZE_MEMORY_ACCESS_CAP_FLAG_RW, ZE_MEMORY_ACCESS_CAP_FLAG_ATOMIC, ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT,
		  ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT_ATOMIC}) {
		CHECK_MESSAGE(addressingModeName(cap) == "HMM", cap);
	}
	CHECK(addressingModeName(ZE_MEMORY_ACCESS_CAP_FLAG_RW | ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT_ATOMIC) == "HMM");
	// A bit past the four the spec defines is no capability.
	constexpr ze_memory_access_cap_flags_t UNLISTED_CAP = ZE_MEMORY_ACCESS_CAP_FLAG_CONCURRENT_ATOMIC << 1U;
	CHECK(addressingModeName(UNLISTED_CAP) == "None");
}

TEST_CASE("addressing.mode is the Static IDENTITY field read from the core API")
{
	const auto field = findMetric("addressing.mode");
	REQUIRE(field.has_value());
	CHECK(field->groups == MetricGroup::IDENTITY);
	CHECK(field->source == MetricSource::Static);
	CHECK(field->inputs == MetricInput::NONE);
	CHECK(field->readsCoreApi);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "addressing.mode: a device without the compute runtime reports it uninitialized")
{
	const MetricCache cache;
	const auto field = findMetric("addressing.mode");
	REQUIRE(field.has_value());
	MetricValue out = "untouched";
	CHECK(field->getter(di, out, cache) == ZE_RESULT_ERROR_UNINITIALIZED);
	CHECK(out == "untouched");
}

// -- temperature threshold fields added for the full device report ------------------------

TEST_CASE("temperature thresholds are registered Static TEMPERATURE fields in degrees Celsius")
{
	for (const std::string_view name : {"temperature.gpu.threshold.throttle", "temperature.gpu.threshold.shutdown",
										"temperature.memory.threshold.throttle"}) {
		const auto field = findMetric(name);
		REQUIRE_MESSAGE(field.has_value(), name);
		CHECK_MESSAGE(field->unit == "C", name);
		CHECK_MESSAGE(field->source == MetricSource::Static, name);
		CHECK_MESSAGE(field->groups == MetricGroup::TEMPERATURE, name);
		CHECK_MESSAGE(field->inputs == MetricInput::NONE, name);
	}
}

TEST_CASE("a field that reads the firmware reads no window data, and VBIOS and serial are such fields")
{
	std::vector<std::string_view> firmwareFields;
	for (const auto &m : getQueryMetrics()) {
		if (m.readsFirmware) {
			CHECK_MESSAGE(m.inputs == MetricInput::NONE, m.name);
			firmwareFields.push_back(m.name);
		}
	}
	CHECK(std::ranges::find(firmwareFields, "vbios_version") != firmwareFields.end());
	CHECK(std::ranges::find(firmwareFields, "serial") != firmwareFields.end());
}

TEST_CASE_FIXTURE(ZeroDeviceFixture,
				  "PCIe throughput reads an idle link as zero, and moved counters under a frozen timestamp as no value")
{
	const auto read = [this](std::string_view name, const MetricCache &cache) -> std::optional<std::string> {
		const auto field = findMetric(name);
		REQUIRE(field.has_value());
		MetricValue out;
		return field->getter(di, out, cache) == ZE_RESULT_SUCCESS ? std::optional{out} : std::nullopt;
	};
	MetricCache cache;
	cache.pcieAvail = true;
	cache.pcieBandwidthAvail = true;
	cache.pcieBefore = {.tx = 5000, .rx = 7000, .timeUs = 1000};

	SUBCASE("idle: neither the counters nor the timestamp moved")
	{
		cache.pcieAfter = cache.pcieBefore;
		for (const auto name :
			 {"pcie.tx.throughput", "pcie.rx.throughput", "pcie.tx.throughput.kbs", "pcie.rx.throughput.kbs"}) {
			CHECK_MESSAGE(read(name, cache) == std::optional<std::string>{"0"}, name);
		}
	}
	SUBCASE("counters moved under an unchanged timestamp")
	{
		cache.pcieAfter = {.tx = 6000, .rx = 7000, .timeUs = 1000};
		CHECK_FALSE(read("pcie.tx.throughput", cache).has_value());
		CHECK_FALSE(read("pcie.tx.throughput.kbs", cache).has_value());
		CHECK(read("pcie.rx.throughput.kbs", cache) == std::optional<std::string>{"0"});
	}
	SUBCASE("a normal window: 1000 bytes over 1000 us")
	{
		cache.pcieAfter = {.tx = 6000, .rx = 7000, .timeUs = 2000};
		CHECK(read("pcie.tx.throughput", cache) == std::optional<std::string>{"1"});
		CHECK(read("pcie.tx.throughput.kbs", cache) == std::optional<std::string>{"1000"});
		CHECK(read("pcie.rx.throughput.kbs", cache) == std::optional<std::string>{"0"});
	}
	SUBCASE("a byte count whose rate times 10^6 exceeds 64 bits")
	{
		// 2 * 10^13 bytes over 1 s: 2 * 10^19 would wrap 64 bits if formed first.
		cache.pcieAfter = {.tx = 5000 + 20'000'000'000'000ULL, .rx = 7000, .timeUs = 1000 + 1'000'000};
		CHECK(read("pcie.tx.throughput.kbs", cache) == std::optional<std::string>{"20000000000"});
	}
	SUBCASE("counters or timestamp that went backwards give no rate")
	{
		cache.pcieAfter = {.tx = 4000, .rx = 7000, .timeUs = 2000};
		CHECK_FALSE(read("pcie.tx.throughput", cache).has_value());
		CHECK_FALSE(read("pcie.tx.throughput.kbs", cache).has_value());
		cache.pcieAfter = {.tx = 6000, .rx = 7000, .timeUs = 500};
		CHECK_FALSE(read("pcie.tx.throughput.kbs", cache).has_value());
	}
	SUBCASE("counters not read at both ends")
	{
		cache.pcieAvail = false;
		cache.pcieAfter = cache.pcieBefore;
		CHECK_FALSE(read("pcie.tx.throughput.kbs", cache).has_value());
	}
}

// -- class code and recovery action fields ------------------------------------------------

TEST_CASE("pci.base_class and pci.sub_class are Static PCI fields")
{
	for (const std::string_view name : {"pci.base_class", "pci.sub_class"}) {
		const auto field = findMetric(name);
		REQUIRE_MESSAGE(field.has_value(), name);
		CHECK_MESSAGE(field->source == MetricSource::Static, name);
		CHECK_MESSAGE(field->groups == MetricGroup::PCI, name);
		CHECK_MESSAGE(field->inputs == MetricInput::NONE, name);
	}
}

TEST_CASE("recoveryActionOf: none, a repair, or any other reset reason")
{
	using metrics::identity::recoveryActionOf;
	CHECK(recoveryActionOf(0) == "None");
	CHECK(recoveryActionOf(ZES_RESET_REASON_FLAG_WEDGED) == "Reset");
	CHECK(recoveryActionOf(ZES_RESET_REASON_FLAG_REPAIR) == "Reset to repair");
	CHECK(recoveryActionOf(ZES_RESET_REASON_FLAG_WEDGED | ZES_RESET_REASON_FLAG_REPAIR) == "Reset to repair");
	const auto field = findMetric("recovery_action");
	REQUIRE(field.has_value());
	CHECK(field->groups == MetricGroup::IDENTITY);
	CHECK(field->source == MetricSource::Live);
}

// ── Watchdog progress ─────────────────────────────────────────────────────────

namespace {

constexpr auto SLOW_GETTER_DELAY = std::chrono::milliseconds{50};
constexpr std::size_t SLOW_FIELD_COUNT = 10;
// The fields together take twice the timeout, while each one finishes well inside it.
constexpr auto SLOW_WATCHDOG_TIMEOUT = std::chrono::milliseconds{250};
// Three of these add up to more than the timeout; one alone is half of it.
constexpr auto SAMPLE_STEP_TIMEOUT = std::chrono::milliseconds{300};
constexpr auto SAMPLE_STEP_GAP = std::chrono::milliseconds{150};

std::atomic<int> watchdogTimeouts{0}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

void countTimeout(const xpum::watchdog::Expiry &expiry) noexcept
{
	if (expiry.kind == xpum::watchdog::ExpiryKind::Timeout) {
		watchdogTimeouts.fetch_add(1);
	}
}

ze_result_t slowGetter(devInfo & /*d*/, MetricValue &out, const MetricCache & /*cache*/)
{
	std::this_thread::sleep_for(SLOW_GETTER_DELAY);
	out = "1";
	return ZE_RESULT_SUCCESS;
}

struct CountingOutput
{
	std::size_t emitted{0};
	void onBegin(std::span<const QueryMetric *> /*fields*/) {}
	void onBeginDevice(devInfo & /*dev*/) {}
	void onMetric(const QueryMetric & /*f*/, const std::string & /*val*/) { ++emitted; }
	void onEndDevice(devInfo & /*dev*/) {}
	void onEnd() {}
};

} // namespace

TEST_CASE_FIXTURE(ZeroDeviceFixture, "emitting rows of slow fields keeps the watchdog from firing")
{
	const QueryMetric slow{.name = "test.slow",
						   .unit = "",
						   .description = "",
						   .source = MetricSource::Static,
						   .groups = MetricGroup::NONE,
						   .getter = slowGetter};
	std::vector<const QueryMetric *> fields(SLOW_FIELD_COUNT, &slow);
	std::vector<MetricCache> caches(1);
	CountingOutput out;

	watchdogTimeouts.store(0);
	{
		const xpum::watchdog::Watchdog dog{SLOW_WATCHDOG_TIMEOUT, countTimeout};
		runMetricsWithCaches(out, std::span<const QueryMetric *>{fields}, std::span<devInfo>{&di, 1},
							 std::span<const MetricCache>{caches});
	}

	CHECK(out.emitted == SLOW_FIELD_COUNT);
	CHECK(watchdogTimeouts.load() == 0);
}

TEST_CASE_FIXTURE(ZeroDeviceFixture, "each device sampled keeps the watchdog from firing")
{
	watchdogTimeouts.store(0);
	{
		const xpum::watchdog::Watchdog dog{SAMPLE_STEP_TIMEOUT, countTimeout};
		std::this_thread::sleep_for(SAMPLE_STEP_GAP);
		MetricCache cache = populateMetricCacheBegin(di, MetricInput::NONE);
		std::this_thread::sleep_for(SAMPLE_STEP_GAP);
		populateMetricCacheEnd(di, cache);
		std::this_thread::sleep_for(SAMPLE_STEP_GAP);
	}
	CHECK(watchdogTimeouts.load() == 0);
}
