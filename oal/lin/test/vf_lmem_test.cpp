/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Unit tests for VF LMEM budgeting (parseVramMgrBuddyFree, vfLmemBudget,
 * checkVfLmemBudget, vfLmemWriteOrder) and the all-or-nothing SR-IOV provisioning transaction
 * (SriovConfigTransaction), using a scratch directory in place of sysfs.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "vf_lmem.h"

#include <file_io.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr uint64_t MiB = 1024ULL * 1024ULL;
constexpr uint64_t GiB = 1024ULL * MiB;
constexpr uint64_t ALIGN_2M = 2 * MiB;

// Create a unique, empty scratch directory standing in for a device's sysfs tree.
fs::path makeScratchDir(const std::string &tag)
{
	fs::path dir = fs::temp_directory_path() / ("xpum_vf_lmem_" + tag + "_" + std::to_string(::getpid()));
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir);
	return dir;
}

void writeText(const fs::path &path, const std::string &text)
{
	fs::create_directories(path.parent_path());
	std::ofstream(path) << text;
}

std::string readText(const fs::path &path)
{
	std::string value;
	REQUIRE(readFile(path.string(), value) == 0);
	return value;
}

// Removes the scratch directory when the test case ends.
struct ScratchGuard
{
	fs::path dir;
	~ScratchGuard()
	{
		std::error_code ec;
		fs::remove_all(dir, ec);
	}
};

} // namespace

TEST_CASE("parseVramMgrBuddyFree reads the buddy allocator free figure")
{
	// Captured from tile0/vram_mm of a B-series dGPU with three 1 GiB VFs provisioned
	const std::string vramMm = "  use_type: 1\n"
							   "  use_tt: 0\n"
							   "  size: 29955719168\n"
							   "  usage: 3272253440\n"
							   "default_page_size: 4KiB\n"
							   "visible_avail: 25447MiB\n"
							   "visible_size: 28568MiB\n"
							   "chunk_size: 4KiB, total: 28568MiB, free: 25447MiB, clear_free: 0MiB\n"
							   "order-21 free:    16384 MiB, used:        0 MiB, free_blocks: 2, used_blocks: 0\n";

	CHECK(parseVramMgrBuddyFree(vramMm) == 25447 * MiB);
}

TEST_CASE("parseVramMgrBuddyFree returns 0 when the summary line is missing")
{
	CHECK(parseVramMgrBuddyFree("visible_avail: 25447MiB\n") == 0);
	CHECK(parseVramMgrBuddyFree("") == 0);
}

TEST_CASE("vfLmemBudget subtracts the PF spare, never less than the driver minimum")
{
	CHECK(vfLmemBudget(28 * GiB, 0, 512 * MiB, ALIGN_2M) == 28 * GiB - 512 * MiB);
	CHECK(vfLmemBudget(28 * GiB, 0, 0, ALIGN_2M) == 28 * GiB - VF_LMEM_MIN_PF_SPARE_BYTES);
	CHECK(vfLmemBudget(64 * MiB, 0, 0, ALIGN_2M) == 0);
}

TEST_CASE("vfLmemBudget counts quotas about to be replaced as free and aligns down")
{
	CHECK(vfLmemBudget(25 * GiB, 3 * GiB, 128 * MiB, ALIGN_2M) == 28 * GiB - 128 * MiB);
	CHECK(vfLmemBudget(10 * GiB + MiB, 0, 128 * MiB, ALIGN_2M) == 10 * GiB - 128 * MiB);
}

TEST_CASE("vfLmemBudget is not limited to a power-of-two share per VF")
{
	// 28 GiB of free VRAM: the old pow2_floor(total / (n + 1)) cap allowed 4 GiB each for 3 VFs
	const uint64_t budget = vfLmemBudget(28 * GiB, 0, 128 * MiB, ALIGN_2M);
	std::string error;
	CHECK(checkVfLmemBudget({9 * GiB, 9 * GiB, 9 * GiB}, budget, error));
}

TEST_CASE("checkVfLmemBudget accepts mixed sizes up to the budget exactly")
{
	std::string error;
	CHECK(checkVfLmemBudget({8 * GiB, 2 * GiB, 6 * GiB}, 16 * GiB, error));
	CHECK(error.empty());
}

TEST_CASE("checkVfLmemBudget rejects a total over the budget and explains by how much")
{
	std::string error;
	CHECK_FALSE(checkVfLmemBudget({8 * GiB, 2 * GiB, 6 * GiB + ALIGN_2M}, 16 * GiB, error));
	CHECK(error.find("16386 MiB") != std::string::npos);
	CHECK(error.find("8192 + 2048 + 6146") != std::string::npos);
	CHECK(error.find("by 2 MiB") != std::string::npos);
	CHECK(error.find("5460 MiB each") != std::string::npos);
}

TEST_CASE("checkVfLmemBudget names the VF that alone exceeds the budget")
{
	std::string error;
	CHECK_FALSE(checkVfLmemBudget({1 * GiB, 20 * GiB}, 16 * GiB, error));
	CHECK(error.find("Virtual GPU 2") != std::string::npos);
}

TEST_CASE("checkVfLmemBudget rejects everything when no memory is available")
{
	std::string error;
	CHECK_FALSE(checkVfLmemBudget({ALIGN_2M}, 0, error));
	CHECK_FALSE(error.empty());
}

TEST_CASE("SriovConfigTransaction rollback restores every value it changed")
{
	ScratchGuard guard{makeScratchDir("rollback")};
	const fs::path admin = guard.dir / "sriov_admin";
	writeText(admin / "vf1/profile/vram_quota", "1073741824\n");
	writeText(admin / "vf2/profile/vram_quota", "0\n");

	SriovConfigTransaction txn;
	REQUIRE(txn.set((admin / "vf1/profile/vram_quota").string(), "8589934592"));
	REQUIRE(txn.set((admin / "vf2/profile/vram_quota").string(), "4294967296"));
	CHECK(readText(admin / "vf1/profile/vram_quota") == "8589934592");

	CHECK(txn.rollback());
	CHECK(txn.unrestoredPaths().empty());
	CHECK(readText(admin / "vf1/profile/vram_quota") == "1073741824");
	CHECK(readText(admin / "vf2/profile/vram_quota") == "0");
}

TEST_CASE("SriovConfigTransaction neither writes nor records a value that is already set")
{
	ScratchGuard guard{makeScratchDir("unchanged")};
	const fs::path quota = guard.dir / "sriov_admin/vf1/profile/vram_quota";
	writeText(quota, "0\n");

	SriovConfigTransaction txn;
	REQUIRE(txn.set(quota.string(), "0"));
	CHECK(txn.mark() == 0);
}

TEST_CASE("SriovConfigTransaction reports the write that failed partway through")
{
	ScratchGuard guard{makeScratchDir("partial")};
	const fs::path admin = guard.dir / "sriov_admin";
	writeText(admin / "vf1/profile/vram_quota", "0\n");
	writeText(admin / "vf2/profile/vram_quota", "0\n");
	// vf3's quota is a directory, so it can be neither read nor written - like a VF the device lacks
	fs::create_directories(admin / "vf3/profile/vram_quota");

	SriovConfigTransaction txn;
	REQUIRE(txn.set((admin / "vf1/profile/vram_quota").string(), "4294967296"));
	REQUIRE(txn.set((admin / "vf2/profile/vram_quota").string(), "2147483648"));
	CHECK_FALSE(txn.set((admin / "vf3/profile/vram_quota").string(), "2147483648"));
	CHECK(txn.failedPath() == (admin / "vf3/profile/vram_quota").string());
	CHECK(txn.failedErrno() != 0);

	CHECK(txn.rollback());
	CHECK(readText(admin / "vf1/profile/vram_quota") == "0");
	CHECK(readText(admin / "vf2/profile/vram_quota") == "0");
}

TEST_CASE("SriovConfigTransaction lists the files it could not restore")
{
	ScratchGuard guard{makeScratchDir("unrestored")};
	const fs::path quota = guard.dir / "vf1/profile/vram_quota";
	writeText(quota, "0\n");

	SriovConfigTransaction txn;
	REQUIRE(txn.set(quota.string(), "4294967296"));
	// The file disappears before rollback, as a VF's sysfs node does when the device goes away
	fs::remove_all(quota.parent_path());

	CHECK_FALSE(txn.rollback());
	REQUIRE(txn.unrestoredPaths().size() == 1);
	CHECK(txn.unrestoredPaths()[0] == quota.string());
}

TEST_CASE("vfLmemWriteOrder writes shrinking VFs before growing ones")
{
	// VF2 still holds 16 GiB: it must shrink to 6 GiB before VF1 can grow to 12 GiB
	CHECK(vfLmemWriteOrder({0, 16 * GiB}, {12 * GiB, 6 * GiB}) == std::vector<size_t>{1, 0});
	// Unchanged VFs count as shrinking; each group stays in VF order
	CHECK(vfLmemWriteOrder({4 * GiB, 8 * GiB, 2 * GiB, 0}, {8 * GiB, 8 * GiB, 1 * GiB, 4 * GiB}) ==
		  std::vector<size_t>{1, 2, 0, 3});
	// Nothing held yet: plain VF order
	CHECK(vfLmemWriteOrder({0, 0, 0}, {GiB, GiB, GiB}) == std::vector<size_t>{0, 1, 2});
	// A VF missing from the current list holds nothing
	CHECK(vfLmemWriteOrder({8 * GiB}, {GiB, 2 * GiB}) == std::vector<size_t>{0, 1});
}

TEST_CASE("SriovConfigTransaction rollbackTo keeps the changes made before the mark")
{
	ScratchGuard guard{makeScratchDir("mark")};
	const fs::path unused = guard.dir / "vf4/profile/vram_quota";
	const fs::path quota = guard.dir / "vf1/profile/vram_quota";
	writeText(unused, "10737418240\n");
	writeText(quota, "0\n");

	SriovConfigTransaction txn;
	REQUIRE(txn.set(unused.string(), "0"));
	const size_t mark = txn.mark();
	REQUIRE(txn.set(quota.string(), "4294967296"));

	CHECK(txn.rollbackTo(mark));
	CHECK(readText(quota) == "0");
	CHECK(readText(unused) == "0");

	CHECK(txn.rollback());
	CHECK(readText(unused) == "10737418240");
}

TEST_CASE("SriovConfigTransaction remembers the value a failed set() tried to write")
{
	ScratchGuard guard{makeScratchDir("failedvalue")};
	SriovConfigTransaction txn;
	CHECK_FALSE(txn.set((guard.dir / "missing").string(), "2147483648"));
	CHECK(txn.failedValue() == "2147483648");
}
