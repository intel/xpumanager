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

#include <string>
std::string progName = "test";

#include "cmd_amc.h"
#include "cmd_config.h"
#include "cmd_crashlog.h"
#include "cmd_discovery.h"
#include "cmd_dump.h"
#include "cmd_health.h"
#include "cmd_listpciinfo.h"
#include "cmd_log.h"
#include "cmd_ps.h"
#include "cmd_query.h"
#include "cmd_stats.h"
#include "cmd_topology.h"
#include "cmd_vgpu.h"

#ifdef INFO
#undef INFO
#endif

#include <initializer_list>
#include <span>
#include <vector>

namespace {

// Owns the mutable char * tokens that commands receive as argv.
class Argv
{
	std::vector<std::string> tokens;
	std::vector<char *> ptrs;

public:
	Argv(std::initializer_list<const char *> list) : tokens(list.begin(), list.end())
	{
		for (auto &token : tokens) {
			ptrs.push_back(token.data());
		}
	}
	[[nodiscard]] std::span<char *const> view() const { return ptrs; }
};

} // namespace

// plan() is what the dispatcher consults before run(), so these cases cover
// the same selection runCli() makes. A command reads through Sysman alone unless a value it
// reports has no Sysman source; then it brings the compute runtime up without engines.
namespace {
constexpr DriverMode SYSMAN = DriverMode::SysmanOnly;
constexpr DriverMode NO_ENGINES = DriverMode::NoEngines;
} // namespace

TEST_SUITE("cmds::plan driver")
{
	TEST_CASE("-h and --help never need the driver")
	{
		const cmdDiscovery discovery;
		CHECK(discovery.plan(Argv{"-h"}.view()).driver == DriverMode::None);
		CHECK(discovery.plan(Argv{"-d", "0", "--help"}.view()).driver == DriverMode::None);
		CHECK(cmdConfig{}.plan(Argv{"--reset", "-h"}.view()).driver == DriverMode::None);
	}

	TEST_CASE("command-owned help forms need no driver")
	{
		CHECK(cmdDump{}.plan(Argv{}.view()).driver == DriverMode::None);
		CHECK(cmdDump{}.plan(Argv{"help"}.view()).driver == DriverMode::None);
		CHECK(cmdHealth{}.plan(Argv{}.view()).driver == DriverMode::None);
		CHECK(cmdCrashlog{}.plan(Argv{}.view()).driver == DriverMode::None);
		CHECK(cmdTopology{}.plan(Argv{}.view()).driver == DriverMode::None);
	}

	TEST_CASE("arguments that do not parse need no driver: run() reports the error first")
	{
		CHECK(cmdConfig{}.plan(Argv{"-d", "0", "--no-such-flag"}.view()).driver == DriverMode::None);
		CHECK(cmdVgpu{}.plan(Argv{"-d"}.view()).driver == DriverMode::None);
		CHECK(cmdStats{}.plan(Argv{"-d", "0", "--bogus"}.view()).driver == DriverMode::None);
		CHECK(cmdPs{}.plan(Argv{"--bogus"}.view()).driver == DriverMode::None);
		CHECK(cmdTopology{}.plan(Argv{"--p2p", "bogus"}.view()).driver == DriverMode::None);
	}

	TEST_CASE("commands that never touch Level Zero need no driver")
	{
		const Argv args{"-d", "0", "-j"};
		CHECK(cmdAmc{}.plan(args.view()).driver == DriverMode::None);
		CHECK(cmdListpciinfo{}.plan(args.view()).driver == DriverMode::None);
		CHECK(cmdLogs{}.plan(Argv{"-f", "logs.tar.gz"}.view()).driver == DriverMode::None);
	}

	TEST_CASE("health reports argument errors without the driver, and reads through sysman")
	{
		const cmdHealth health;
		CHECK(health.plan(Argv{"-d", "0", "-c", "6", "-j"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "abc"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "0"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "+4"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "--component=5"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-j"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "--bogus"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "04"}.view()).driver == SYSMAN);
		CHECK(health.plan(Argv{"-d", "0", "-c", "1", "-j"}.view()).driver == SYSMAN);
		CHECK(health.plan(Argv{"-d", "0", "--component=4"}.view()).driver == SYSMAN);
		CHECK(health.plan(Argv{"-l", "-j"}.view()).driver == SYSMAN);
	}

	TEST_CASE("Sysman serves these commands alone")
	{
		CHECK(cmdVgpu{}.plan(Argv{"-l", "-d", "0"}.view()).driver == SYSMAN);
		CHECK(cmdCrashlog{}.plan(Argv{"--extract", "-d", "0"}.view()).driver == SYSMAN);
		CHECK(cmdTopology{}.plan(Argv{"-m"}.view()).driver == SYSMAN);
		CHECK(cmdTopology{}.plan(Argv{"--p2p", "n"}.view()).driver == SYSMAN); // fabric
		// -m wins over --p2p in run(), so the plan follows -m.
		CHECK(cmdTopology{}.plan(Argv{"-m", "--p2p", "r"}.view()).driver == SYSMAN);
		for (const char *stats : {"--eu=false", "-j"}) {
			CAPTURE(stats);
			CHECK(cmdStats{}.plan(Argv{"-d", "0", stats}.view()).driver == SYSMAN);
		}
	}

	TEST_CASE("EU metrics, P2P and core properties need the compute runtime, without engines")
	{
		CHECK(cmdPs{}.plan(Argv{}.view()).driver == NO_ENGINES);
		CHECK(cmdPs{}.plan(Argv{"--all"}.view()).driver == NO_ENGINES);
		for (const char *eu : {"--eu", "-e", "-je", "--eu=true"}) {
			CAPTURE(eu);
			const auto plan = cmdStats{}.plan(Argv{"-d", "0", eu}.view());
			CHECK(plan.driver == NO_ENGINES);
			CHECK(resolve(plan, Privilege::NONE).driver == NO_ENGINES); // privilege never changes it
		}
		for (const char *cap : {"r", "w", "a", "p"}) {
			CAPTURE(cap);
			CHECK(cmdTopology{}.plan(Argv{"--p2p", cap}.view()).driver == NO_ENGINES);
		}
		CHECK(cmdTopology{}.plan(Argv{"--p2p=r"}.view()).driver == NO_ENGINES);
		const cmdDiscovery discovery;
		for (const Argv &args :
			 {Argv{}, Argv{"--pf", "-j"}, Argv{"-d", "0"}, Argv{"-d", "0", "-j"}, Argv{"--dump", "30"},
			  Argv{"--dump=30"}, Argv{"--dump", "-1"}, Argv{"-d", "0", "--listamcversions"}}) {
			CHECK(discovery.plan(args.view()).driver == NO_ENGINES);
		}
		CHECK(cmdQuery{}.plan(Argv{}.view()).driver == NO_ENGINES);
	}

	TEST_CASE("config keeps the compute runtime off a device it is about to reset")
	{
		const cmdConfig config;
		for (const char *form : {"--reset", "--reset=true"}) {
			CAPTURE(form);
			CHECK(config.plan(Argv{"-d", "0", form}.view()).driver == SYSMAN);
		}
		// Its report reads the core ECC flag where Sysman reports no ECC state.
		for (const char *form : {"--resetfrequencyrange", "--coldreset"}) {
			CAPTURE(form);
			CHECK(config.plan(Argv{"-d", "0", form}.view()).driver == NO_ENGINES);
		}
		CHECK(config.plan(Argv{"-d", "0"}.view()).driver == NO_ENGINES);
	}

	TEST_CASE("field queries need the compute runtime only for EU and core-property fields")
	{
		const cmdDump dump;
		for (const char *fields : {"name", "uuid", "driver_version", "pci.device_id", "power.draw"}) {
			CAPTURE(fields);
			CHECK(dump.plan(Argv{"--metrics", fields}.view()).driver == SYSMAN);
			CHECK(cmdDump::queryPlan(fields).driver == SYSMAN);
		}
		CHECK(dump.plan(Argv{"--metrics=uuid", "--loop-ms", "50"}.view()).driver == SYSMAN);
		CHECK(cmdDump::queryPlan("name,power.draw,utilization.gpu").driver == SYSMAN);
		for (const char *fields : {"eu.stall", "power.draw,eu.idle", "ip_version", "IDENTITY"}) {
			CAPTURE(fields);
			CHECK(dump.plan(Argv{"--metrics", fields}.view()).driver == NO_ENGINES);
			CHECK(cmdDump::queryPlan(fields).driver == NO_ENGINES);
		}
	}

	TEST_CASE("dump: forms run() rejects before touching a device need no driver")
	{
		const cmdDump dump;
		CHECK(dump.plan(Argv{"-d", "0"}.view()).driver == DriverMode::None);			  // help: no --metrics
		CHECK(dump.plan(Argv{"--metrics", "no.such"}.view()).driver == DriverMode::None); // unresolved
		CHECK(dump.plan(Argv{"--metrics"}.view()).driver == DriverMode::None);			  // parse error
		CHECK(dump.plan(Argv{"-d", "0", "help"}.view()).driver == DriverMode::None);
		CHECK(cmdDump::queryPlan("no.such").driver == DriverMode::None);
	}
}

TEST_SUITE("cmds::plan privilege")
{
	TEST_CASE("vgpu: only create and remove require Admin")
	{
		const cmdVgpu vgpu;
		for (const char *flag : {"-c", "--create", "-r", "--remove", "--create=true"}) {
			CAPTURE(flag);
			CHECK(vgpu.plan(Argv{flag, "-d", "0"}.view()).required == Privilege::Admin);
		}
		for (const char *flag : {"-l", "--list", "--precheck", "-s", "--create=false"}) {
			CAPTURE(flag);
			CHECK(vgpu.plan(Argv{flag, "-d", "0"}.view()).required == Privilege::NONE);
		}
	}

	TEST_CASE("vgpu: short-flag clusters are read as CLI11 reads them")
	{
		const cmdVgpu vgpu;
		CHECK(vgpu.plan(Argv{"-jc", "-d", "0"}.view()).required == Privilege::Admin);
		// -dc is -d with the value "c", not --create.
		CHECK(vgpu.plan(Argv{"-dc"}.view()).required == Privilege::NONE);
	}

	TEST_CASE("vgpu: stats needs no privilege; the kernel decides what it may read")
	{
		CHECK(cmdVgpu{}.plan(Argv{"-s", "-d", "0"}.view()).required == Privilege::NONE);
		CHECK(cmdVgpu{}.plan(Argv{"-s", "-d", "0"}.view()).driver == SYSMAN);
	}

	TEST_CASE("config: only --coldreset requires Admin")
	{
		const cmdConfig config;
		CHECK(config.plan(Argv{"-d", "0000:03:00.0", "--coldreset"}.view()).required == Privilege::Admin);
		CHECK(config.plan(Argv{"-d", "0", "--reset"}.view()).required == Privilege::NONE);
		CHECK(config.plan(Argv{"-d", "0"}.view()).required == Privilege::NONE);
	}

	TEST_CASE("help never requires privilege")
	{
		for (const char *help : {"-h", "--help"}) {
			CAPTURE(help);
			CHECK(cmdVgpu{}.plan(Argv{"--create", help}.view()).required == Privilege::NONE);
			CHECK(cmdConfig{}.plan(Argv{"--coldreset", help}.view()).required == Privilege::NONE);
		}
	}

	TEST_CASE("only resets run on when the driver fails to initialize")
	{
		const cmdConfig config;
		CHECK(config.recoversWithoutDriver(Argv{"-d", "0000:03:00.0", "--reset"}.view()));
		CHECK(config.recoversWithoutDriver(Argv{"-d", "0000:03:00.0", "--coldreset"}.view()));
		CHECK_FALSE(config.recoversWithoutDriver(Argv{"-d", "0"}.view()));
		CHECK_FALSE(config.recoversWithoutDriver(Argv{"-d", "0", "--resetfrequencyrange"}.view()));
		CHECK_FALSE(cmdDiscovery{}.recoversWithoutDriver(Argv{"-d", "0000:03:00.0"}.view()));
	}
}
