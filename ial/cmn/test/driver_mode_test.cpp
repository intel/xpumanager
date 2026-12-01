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
// the same selection runCli() makes.
TEST_SUITE("cmds::plan driver")
{
	TEST_CASE("device-facing commands initialize the compute runtime, as before")
	{
		const cmdDiscovery discovery;
		CHECK(discovery.plan(Argv{}.view()).driver == DriverMode::Full);
		CHECK(discovery.plan(Argv{"--pf", "-j"}.view()).driver == DriverMode::Full);
		CHECK(cmdVgpu{}.plan(Argv{"-l", "-d", "0"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("discovery, P2P and EU initialize the compute runtime, as before")
	{
		const cmdDiscovery discovery;
		CHECK(discovery.plan(Argv{"-d", "0", "-j"}.view()).driver == DriverMode::Full);
		CHECK(discovery.plan(Argv{"--dump", "30"}.view()).driver == DriverMode::Full);
		CHECK(discovery.plan(Argv{"-d", "0", "--listamcversions"}.view()).driver == DriverMode::Full);
		CHECK(cmdTopology{}.plan(Argv{"--p2p", "r"}.view()).driver == DriverMode::Full);
	}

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

	TEST_CASE("the same commands need the driver once they have work to do")
	{
		CHECK(cmdDump{}.plan(Argv{"-d", "0", "--metrics", "name"}.view()).driver == DriverMode::Full);
		CHECK(cmdHealth{}.plan(Argv{"-d", "0"}.view()).driver == DriverMode::Full);
		CHECK(cmdCrashlog{}.plan(Argv{"--extract", "-d", "0"}.view()).driver == DriverMode::Full);
		CHECK(cmdTopology{}.plan(Argv{"-m"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("health reports argument errors without the driver")
	{
		const cmdHealth health;
		CHECK(health.plan(Argv{"-d", "0", "-c", "6", "-j"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "abc"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "0"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "04"}.view()).driver == DriverMode::Full);
		CHECK(health.plan(Argv{"-d", "0", "-c", "+4"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "--component=5"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-j"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "--bogus"}.view()).driver == DriverMode::None);
		CHECK(health.plan(Argv{"-d", "0", "-c", "1", "-j"}.view()).driver == DriverMode::Full);
		CHECK(health.plan(Argv{"-d", "0", "--component=4"}.view()).driver == DriverMode::Full);
		CHECK(health.plan(Argv{"-l", "-j"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("commands that never touch Level Zero need no driver")
	{
		const Argv args{"-d", "0", "-j"};
		CHECK(cmdAmc{}.plan(args.view()).driver == DriverMode::None);
		CHECK(cmdListpciinfo{}.plan(args.view()).driver == DriverMode::None);
		CHECK(cmdLogs{}.plan(Argv{"-f", "logs.tar.gz"}.view()).driver == DriverMode::None);
	}

	TEST_CASE("config keeps the compute runtime off a device it is about to reset")
	{
		const cmdConfig config;
		for (const char *form : {"--reset", "--reset=true"}) {
			CAPTURE(form);
			CHECK(config.plan(Argv{"-d", "0", form}.view()).driver == DriverMode::SysmanOnly);
		}
		// Every other form initializes the compute runtime as before.
		for (const char *form : {"--resetfrequencyrange", "--coldreset"}) {
			CAPTURE(form);
			CHECK(config.plan(Argv{"-d", "0", form}.view()).driver == DriverMode::Full);
		}
	}

	TEST_CASE("a spelling CLI11 accepts is seen the same way")
	{
		CHECK(cmdTopology{}.plan(Argv{"--p2p=r"}.view()).driver == DriverMode::Full);
		CHECK(cmdDiscovery{}.plan(Argv{"--dump=30"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("arguments that do not parse need no driver: run() reports the error first")
	{
		CHECK(cmdConfig{}.plan(Argv{"-d", "0", "--no-such-flag"}.view()).driver == DriverMode::None);
		CHECK(cmdVgpu{}.plan(Argv{"-d"}.view()).driver == DriverMode::None);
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
		CHECK(cmdVgpu{}.plan(Argv{"-s", "-d", "0"}.view()).driver == DriverMode::Full);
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

	TEST_CASE("dump: every field query initializes the compute runtime, as before")
	{
		const cmdDump dump;
		for (const char *fields : {"name", "uuid", "driver_version", "pci.device_id", "power.draw", "1"}) {
			CAPTURE(fields);
			CHECK(dump.plan(Argv{"--metrics", fields}.view()).driver == DriverMode::Full);
		}
		CHECK(dump.plan(Argv{"--metrics=uuid", "--loop-ms", "50"}.view()).driver == DriverMode::Full);
		// Only the compute runtime fills the IP version extension.
		CHECK(dump.plan(Argv{"--metrics", "ip_version"}.view()).driver == DriverMode::Full);
		CHECK(dump.plan(Argv{"--metrics", "IDENTITY"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("topology: every form that reads devices initializes the compute runtime")
	{
		const cmdTopology topology;
		CHECK(topology.plan(Argv{"--p2p", "r"}.view()).driver == DriverMode::Full);
		CHECK(topology.plan(Argv{"--p2p", "n"}.view()).driver == DriverMode::Full);
		CHECK(topology.plan(Argv{"--p2p", "bogus"}.view()).driver == DriverMode::None);
		CHECK(topology.plan(Argv{"-m"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("dump: forms run() rejects before touching a device need no driver")
	{
		const cmdDump dump;
		CHECK(dump.plan(Argv{"-d", "0"}.view()).driver == DriverMode::None);			  // help: no --metrics
		CHECK(dump.plan(Argv{"--metrics", "no.such"}.view()).driver == DriverMode::None); // unresolved
		CHECK(dump.plan(Argv{"--metrics"}.view()).driver == DriverMode::None);			  // parse error
		CHECK(dump.plan(Argv{"-d", "0", "help"}.view()).driver == DriverMode::None);
	}

	TEST_CASE("top-level queries use the same field-derived plan")
	{
		CHECK(cmdDump::queryPlan("name,power.draw").driver == DriverMode::Full);
		CHECK(cmdDump::queryPlan("no.such").driver == DriverMode::None);
		// Asking for an EU field asks for the compute runtime; utilization.gpu reads engine counters.
		CHECK(cmdDump::queryPlan("eu.stall").driver == DriverMode::Full);
		CHECK(cmdDump::queryPlan("utilization.gpu").driver == DriverMode::Full);
		CHECK(cmdDump::queryPlan("utilization.gpu,eu.active").driver == DriverMode::Full);
	}

	TEST_CASE("ps and stats initialize the compute runtime, as before")
	{
		CHECK(cmdPs{}.plan(Argv{}.view()).driver == DriverMode::Full);
		CHECK(cmdStats{}.plan(Argv{"-d", "0"}.view()).driver == DriverMode::Full);
		CHECK(cmdStats{}.plan(Argv{"-d", "0", "--bogus"}.view()).driver == DriverMode::None);
	}
}

TEST_SUITE("cmds::plan compute runtime")
{
	TEST_CASE("privilege never changes what a command initializes")
	{
		for (const char *eu : {"--eu", "-e", "-je", "--eu=true"}) {
			CAPTURE(eu);
			const auto plan = cmdStats{}.plan(Argv{"-d", "0", eu}.view());
			CHECK(plan.driver == DriverMode::Full);
			CHECK(resolve(plan, Privilege::NONE).driver == DriverMode::Full);
		}
		CHECK(cmdStats{}.plan(Argv{"-d", "0", "--eu=false"}.view()).driver == DriverMode::Full);
		CHECK(cmdDump{}.plan(Argv{"--metrics", "eu.active,power.draw"}.view()).driver == DriverMode::Full);
		CHECK(cmdDump{}.plan(Argv{"--metrics", "power.draw"}.view()).driver == DriverMode::Full);
		CHECK(cmdDiscovery{}.plan(Argv{"--dump", "30"}.view()).driver == DriverMode::Full); // EU SIMD width
		CHECK(cmdDiscovery{}.plan(Argv{"--dump", "-1"}.view()).driver == DriverMode::Full);
		CHECK(cmdDiscovery{}.plan(Argv{"--dump", "1,2"}.view()).driver == DriverMode::Full);
	}

	TEST_CASE("reports initialize the compute runtime, as before")
	{
		CHECK(cmdPs{}.plan(Argv{}.view()).driver == DriverMode::Full);
		CHECK(cmdPs{}.plan(Argv{"--all"}.view()).driver == DriverMode::Full);
		CHECK(cmdPs{}.plan(Argv{"--bogus"}.view()).driver == DriverMode::None);
		CHECK(cmdDiscovery{}.plan(Argv{"-d", "0"}.view()).driver == DriverMode::Full);
		CHECK(cmdConfig{}.plan(Argv{"-d", "0"}.view()).driver == DriverMode::Full);
	}
}

TEST_SUITE("cmds::plan served without engines")
{
	TEST_CASE("ps, stats --eu and eu.* fields read the EU metrics")
	{
		CHECK(cmdPs{}.plan(Argv{}.view()).servedWithoutEngines);
		for (const char *eu : {"--eu", "-e", "-je"}) {
			CAPTURE(eu);
			CHECK(cmdStats{}.plan(Argv{"-d", "0", eu}.view()).servedWithoutEngines);
		}
		CHECK(cmdDump::queryPlan("eu.stall").servedWithoutEngines);
		CHECK(cmdDump::queryPlan("power.draw,eu.idle").servedWithoutEngines);
		CHECK(cmdDump{}.plan(Argv{"--metrics", "eu.active"}.view()).servedWithoutEngines);
	}

	TEST_CASE("the P2P matrix is served without engines; fabric connectivity needs no zeInit at all")
	{
		for (const char *cap : {"r", "w", "a", "p"}) {
			CAPTURE(cap);
			const auto plan = cmdTopology{}.plan(Argv{"--p2p", cap}.view());
			CHECK(plan.servedWithoutEngines);
			CHECK(plan.driver == DriverMode::Full); // unchanged without DISABLE_ZEINIT_ENV
		}
		CHECK_FALSE(cmdTopology{}.plan(Argv{"--p2p", "n"}.view()).servedWithoutEngines);
		// -m wins over --p2p in run(), so the plan follows -m.
		CHECK_FALSE(cmdTopology{}.plan(Argv{"-m", "--p2p", "r"}.view()).servedWithoutEngines);
	}

	TEST_CASE("reports of core properties are served without engines")
	{
		for (const Argv &args : {Argv{}, Argv{"-d", "0"}, Argv{"-d", "0", "-j"}, Argv{"--dump", "-1"}}) {
			CHECK(cmdDiscovery{}.plan(args.view()).servedWithoutEngines);
		}
		CHECK(cmdQuery{}.plan(Argv{}.view()).servedWithoutEngines);
		CHECK(cmdConfig{}.plan(Argv{"-d", "0"}.view()).servedWithoutEngines);
		CHECK(cmdDump::queryPlan("ip_version").servedWithoutEngines);
		CHECK(cmdDump::queryPlan("IDENTITY").servedWithoutEngines);
		// --reset keeps the compute runtime off a device it is about to reset.
		const auto reset = cmdConfig{}.plan(Argv{"-d", "0", "--reset"}.view());
		CHECK(resolve(reset, Privilege::NONE, driverCeiling(reset, false)).driver == DriverMode::SysmanOnly);
	}

	TEST_CASE("everything else does not")
	{
		CHECK_FALSE(cmdStats{}.plan(Argv{"-d", "0"}.view()).servedWithoutEngines);
		CHECK_FALSE(cmdStats{}.plan(Argv{"-d", "0", "--eu=false"}.view()).servedWithoutEngines);
		CHECK_FALSE(cmdDump::queryPlan("power.draw,utilization.gpu,name,uuid").servedWithoutEngines);
		CHECK_FALSE(cmdTopology{}.plan(Argv{"-m"}.view()).servedWithoutEngines);
		CHECK_FALSE(cmdHealth{}.plan(Argv{"-l"}.view()).servedWithoutEngines);
		CHECK_FALSE(cmdPs{}.plan(Argv{"--bogus"}.view()).servedWithoutEngines);
	}
}
