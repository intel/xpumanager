/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "pre_args.h"
#include <initializer_list>
#include <string>
#include <vector>

namespace {

// Owns mutable copies of the tokens so they can be passed as char *const.
struct Argv
{
	std::vector<std::string> storage;
	std::vector<char *> ptrs;

	Argv(std::initializer_list<const char *> tokens) : storage(tokens.begin(), tokens.end())
	{
		for (auto &s : storage) {
			ptrs.push_back(s.data());
		}
	}

	[[nodiscard]] PreArgsResult extract() const { return extractPreArgs(ptrs); }
};

} // namespace

TEST_SUITE("extractPreArgs")
{
	TEST_CASE("leading -f keeps subcommand options that share top-level names")
	{
		const Argv argv{"xpu-smi", "-f", "out.txt", "ps", "--metrics", "mem", "--count", "2", "--interval", "500"};
		const auto [pre, rest] = argv.extract();
		CHECK(pre.logFilePath == "out.txt");
		CHECK(pre.displayType.empty());
		CHECK(pre.countStr.empty());
		CHECK(rest == std::vector<std::string>{"ps", "--metrics", "mem", "--count", "2", "--interval", "500"});
	}

	TEST_CASE("leading -f keeps the subcommand's --device")
	{
		const Argv argv{"xpu-smi", "--file=out.txt", "stats", "--device", "0"};
		const auto [pre, rest] = argv.extract();
		CHECK(pre.logFilePath == "out.txt");
		CHECK(pre.deviceSpec.empty());
		CHECK(rest == std::vector<std::string>{"stats", "--device", "0"});
	}

	TEST_CASE("top-level flags before the subcommand are still extracted")
	{
		const Argv argv{"xpu-smi", "--metrics", "power", "--device", "1", "--count", "3", "--loop-ms", "250"};
		const auto [pre, rest] = argv.extract();
		CHECK(pre.displayType == "power");
		CHECK(pre.displayFlag == "--metrics");
		CHECK(pre.deviceSpec == "1");
		CHECK(pre.countStr == "3");
		CHECK(pre.loopStr == "250");
		CHECK(pre.loopInMs);
		CHECK(rest.empty());
	}

	TEST_CASE("--format value is not taken for a subcommand name")
	{
		const Argv argv{"xpu-smi", "--format", "csv", "--query-gpu", "power", "--count", "2"};
		const auto [pre, rest] = argv.extract();
		CHECK(pre.queryGpuFlag);
		CHECK(pre.queryGpu == "power");
		CHECK(pre.countStr == "2");
		CHECK(rest == std::vector<std::string>{"--format", "csv"});
	}
}
