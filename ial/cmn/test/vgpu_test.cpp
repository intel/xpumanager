/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef __linux__
#define DOCTEST_CONFIG_DISABLE
#endif

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "cmd_vgpu.h"

#include <string>
#include <vector>

std::string progName = "test";

namespace {

struct ArgvFixture
{
	std::vector<std::string> storage;
	std::vector<char *> argv;
	arg_struct args{};

	explicit ArgvFixture(std::initializer_list<const char *> values)
	{
		storage.reserve(values.size());
		argv.reserve(values.size());

		for (const char *value : values) {
			storage.emplace_back(value);
		}

		for (std::string &value : storage) {
			argv.push_back(value.data());
		}

		args.argc = static_cast<int>(argv.size());
		args.argv = argv.data();
	}
};

} // namespace

TEST_CASE("cmdVgpu run returns success for help")
{
	cmdVgpu command;
	ArgvFixture fixture{"xpum", "vgpu", "--help"};

	CHECK(command.run(&fixture.args) == ZE_RESULT_SUCCESS);
}

TEST_CASE("cmdVgpu run rejects create remove and list without a device")
{
	cmdVgpu command;

	SUBCASE("create")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--create"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}

	SUBCASE("remove")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--remove"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}

	SUBCASE("list")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--list"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
}

TEST_CASE("cmdVgpu run rejects extra positional arguments")
{
	cmdVgpu command;
	ArgvFixture fixture{"xpum", "vgpu", "stray"};

	CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
}

TEST_CASE("cmdVgpu run reports invalid argument when requested device is not found")
{
	cmdVgpu command;
	ArgvFixture fixture{"xpum", "vgpu", "--device", "definitely-not-a-device", "--stats"};

	CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
}

TEST_CASE("cmdVgpu run rejects invalid numeric device ids")
{
	cmdVgpu command;

	SUBCASE("negative device id")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--device", "-1", "--stats"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}

	SUBCASE("out of range device id")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--device", "4294967295", "--stats"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}

	SUBCASE("large device id beyond devices present")
	{
		ArgvFixture fixture{"xpum", "vgpu", "--device", "999999", "--stats"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
}

TEST_CASE("cmdVgpu --utilization alias matches --stats without GPU target")
{
	cmdVgpu command;
	ArgvFixture canonical{"xpum", "vgpu", "--device", "definitely-not-a-device", "--stats"};
	ArgvFixture alias{"xpum", "vgpu", "--device", "definitely-not-a-device", "--utilization"};

	CHECK(command.run(&canonical.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	CHECK(command.run(&alias.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
}

TEST_CASE("cmdVgpu --supported alias matches --list without GPU target")
{
	cmdVgpu command;
	ArgvFixture canonical{"xpum", "vgpu", "--device", "definitely-not-a-device", "--list"};
	ArgvFixture alias{"xpum", "vgpu", "--device", "definitely-not-a-device", "--supported"};

	CHECK(command.run(&canonical.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	CHECK(command.run(&alias.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
}

TEST_CASE("cmdVgpu --query alias matches --precheck without GPU target")
{
	cmdVgpu command;
	ArgvFixture canonical{"xpum", "vgpu", "--device", "definitely-not-a-device", "--precheck"};
	ArgvFixture alias{"xpum", "vgpu", "--device", "definitely-not-a-device", "--query"};

	CHECK(command.run(&canonical.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	CHECK(command.run(&alias.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
}

TEST_CASE("buildVgpuListJson emits an empty vgpu_list array for no VFs")
{
	nlohmann::ordered_json result = buildVgpuListJson({});

	CHECK(result.contains("vgpu_list"));
	CHECK(result["vgpu_list"].is_array());
	CHECK(result["vgpu_list"].empty());
}

TEST_CASE("buildVgpuListJson serializes function type, bdf and raw memory bytes")
{
	DeviceSriovInfo physical{};
	physical.bdfAddress = "0000:4d:00.0";
	physical.functionType = DEVICE_FUNCTION_TYPE_PHYSICAL;
	physical.vGpuMemorySize = 0;

	DeviceSriovInfo virt{};
	virt.bdfAddress = "0000:4d:00.1";
	virt.functionType = DEVICE_FUNCTION_TYPE_VIRTUAL;
	virt.vGpuMemorySize = 512ULL * ONE_MB_IN_BYTES;

	nlohmann::ordered_json result = buildVgpuListJson({physical, virt});

	REQUIRE(result["vgpu_list"].size() == 2);

	const auto &first = result["vgpu_list"][0];
	CHECK(first["bdf_address"] == "0000:4d:00.0");
	CHECK(first["function_type"] == "Physical");
	CHECK(first["memory_physical_size_byte"] == 0);

	const auto &second = result["vgpu_list"][1];
	CHECK(second["bdf_address"] == "0000:4d:00.1");
	CHECK(second["function_type"] == "Virtual");
	// Memory is reported in raw bytes, not MiB, so callers can format as needed.
	CHECK(second["memory_physical_size_byte"] == 512ULL * ONE_MB_IN_BYTES);
}

TEST_CASE("buildVgpuListJson treats unknown function type as Physical")
{
	DeviceSriovInfo unknown{};
	unknown.bdfAddress = "0000:4d:00.2";
	unknown.functionType = DEVICE_FUNCTION_TYPE_UNKNOWN;
	unknown.vGpuMemorySize = 0;

	nlohmann::ordered_json result = buildVgpuListJson({unknown});

	REQUIRE(result["vgpu_list"].size() == 1);
	CHECK(result["vgpu_list"][0]["function_type"] == "Physical");
}

TEST_CASE("buildVgpuListJson preserves entry ordering and keys")
{
	DeviceSriovInfo a{};
	a.bdfAddress = "0000:00:02.0";
	a.functionType = DEVICE_FUNCTION_TYPE_PHYSICAL;

	DeviceSriovInfo b{};
	b.bdfAddress = "0000:00:02.1";
	b.functionType = DEVICE_FUNCTION_TYPE_VIRTUAL;

	nlohmann::ordered_json result = buildVgpuListJson({a, b});

	// Insertion order of the array must match the input order.
	CHECK(result["vgpu_list"][0]["bdf_address"] == "0000:00:02.0");
	CHECK(result["vgpu_list"][1]["bdf_address"] == "0000:00:02.1");

	// Each entry must expose exactly the documented keys.
	for (const auto &entry : result["vgpu_list"]) {
		CHECK(entry.size() == 3);
		CHECK(entry.contains("bdf_address"));
		CHECK(entry.contains("function_type"));
		CHECK(entry.contains("memory_physical_size_byte"));
	}
}
TEST_CASE("parseVgpuCount accepts positive whole numbers only")
{
	uint32_t count = 0;
	std::string error;

	CHECK(cmdVgpu::parseVgpuCount("3", count, error));
	CHECK(count == 3);
	CHECK(cmdVgpu::parseVgpuCount(" 2 ", count, error));
	CHECK(count == 2);
	// SR-IOV TotalVFs is 16 bits wide; larger counts are rejected before --lmem is expanded per VF
	CHECK(cmdVgpu::parseVgpuCount("65535", count, error));
	CHECK(count == 65535);

	for (const char *bad : {"", "0", "-2", "+2", "2.5", "2abc", "abc", "65536", "4294967295", "4294967296"}) {
		CAPTURE(bad);
		error.clear();
		CHECK_FALSE(cmdVgpu::parseVgpuCount(bad, count, error));
		CHECK_FALSE(error.empty());
	}
}

TEST_CASE("parseVgpuMemoryList applies a single value to every virtual GPU")
{
	std::vector<uint64_t> sizes;
	std::string error;

	REQUIRE(cmdVgpu::parseVgpuMemoryList("4096", 3, sizes, error));
	CHECK(sizes == std::vector<uint64_t>(3, 4096ULL * ONE_MB_IN_BYTES));
}

TEST_CASE("parseVgpuMemoryList takes one value per virtual GPU in VF order")
{
	std::vector<uint64_t> sizes;
	std::string error;

	REQUIRE(cmdVgpu::parseVgpuMemoryList("8192, 2048,4096", 3, sizes, error));
	CHECK(sizes ==
		  std::vector<uint64_t>{8192ULL * ONE_MB_IN_BYTES, 2048ULL * ONE_MB_IN_BYTES, 4096ULL * ONE_MB_IN_BYTES});
}

TEST_CASE("parseVgpuMemoryList accepts an M or MiB suffix")
{
	std::vector<uint64_t> sizes;
	std::string error;

	REQUIRE(cmdVgpu::parseVgpuMemoryList("1024M,1024MiB,1024mib", 3, sizes, error));
	CHECK(sizes == std::vector<uint64_t>(3, 1024ULL * ONE_MB_IN_BYTES));
}

TEST_CASE("parseVgpuMemoryList rejects a value count that matches neither 1 nor -n")
{
	std::vector<uint64_t> sizes;
	std::string error;

	SUBCASE("fewer values than virtual GPUs")
	{
		CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4096,2048", 3, sizes, error));
	}
	SUBCASE("more values than virtual GPUs")
	{
		CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4096,2048,2048,2048", 3, sizes, error));
	}
	CHECK(error.find("-n is 3") != std::string::npos);
	CHECK(sizes.empty());
}

TEST_CASE("parseVgpuMemoryList rejects sizes that are not a multiple of 2 MiB instead of rounding")
{
	std::vector<uint64_t> sizes;
	std::string error;

	CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4096,1025", 2, sizes, error));
	CHECK(error.find("virtual GPU 2") != std::string::npos);
	CHECK(error.find("1024 or 1026") != std::string::npos);
	CHECK(sizes.empty());

	CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("1", 1, sizes, error));
	CHECK(error.find("Use 2 MiB") != std::string::npos);
}

TEST_CASE("parseVgpuMemoryList rejects malformed sizes")
{
	std::vector<uint64_t> sizes;

	for (const char *bad :
		 {"", "0", "-512", "+512", "1.5", "4G", "4096KB", "abc", "4096,,2048", "4096,2048,", "99999999999999999999"}) {
		CAPTURE(bad);
		std::string error;
		CHECK_FALSE(cmdVgpu::parseVgpuMemoryList(bad, 3, sizes, error));
		CHECK_FALSE(error.empty());
	}
}

TEST_CASE("parseVgpuMemoryList reports an empty entry rather than the value count it changes")
{
	std::vector<uint64_t> sizes;
	std::string error;

	CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4096,,2048", 2, sizes, error));
	CHECK(error.find("position 2") != std::string::npos);
}

TEST_CASE("parseVgpuMemoryList points users at MiB when they give another unit")
{
	std::vector<uint64_t> sizes;
	std::string error;

	CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4G", 1, sizes, error));
	CHECK(error.find("only MiB is supported") != std::string::npos);
}

TEST_CASE("cmdVgpu run rejects inconsistent option combinations")
{
	cmdVgpu command;

	SUBCASE("more than one action")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "-r"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("-n without --create")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-l", "-n", "2"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("--lmem without --create")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "--lmem", "4096"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("--create without -n")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "--lmem", "4096"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("--lmem count mismatch")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "-n", "3", "--lmem", "4096,2048"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	// The count is checked before a single --lmem value is expanded to one entry per VF,
	// so a wrapped-around or huge -n is an argument error, not a multi-GiB allocation
	SUBCASE("negative -n with a single --lmem value")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "-n", "-1", "--lmem", "4096"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("-n beyond the SR-IOV limit with a single --lmem value")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "-n", "4294967295", "--lmem", "4096"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
	SUBCASE("odd MiB size the driver would round up")
	{
		ArgvFixture fixture{"xpum", "vgpu", "-d", "0", "-c", "-n", "1", "--lmem", "4095"};
		CHECK(command.run(&fixture.args) == ZE_RESULT_ERROR_INVALID_ARGUMENT);
	}
}

TEST_CASE("parseVgpuMemoryList rejects an odd MiB size such as 4095 instead of letting the driver round it")
{
	std::vector<uint64_t> sizes;
	std::string error;
	CHECK_FALSE(cmdVgpu::parseVgpuMemoryList("4095", 3, sizes, error));
	CHECK(error.find("4094 or 4096") != std::string::npos);
	CHECK(sizes.empty());
}
