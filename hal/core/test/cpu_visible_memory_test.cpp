/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

// Tests the extensions build of cpuVisibleMemory (hal/core/extensions/cpu_visible_memory.cpp), which
// reads the CPU visible (BAR1) memory through ZES_intel_experimental_memory_cpu_visible_state.
// Defines the Level Zero entry points it calls itself, so it runs without a GPU.

#if __has_include(<doctest/doctest.h>)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "cpu_visible_memory.h"
#include "zes_intel_gpu_sysman.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

struct FakeModule
{
	zes_mem_loc_t location = ZES_MEM_LOC_DEVICE;
	uint64_t cpuVisibleSize = 0;
	uint64_t cpuVisibleUsed = 0;
};

struct Fake
{
	bool advertiseExtension = true;
	ze_result_t extensionResult = ZE_RESULT_SUCCESS;
	std::vector<FakeModule> modules;
	ze_result_t stateResult = ZE_RESULT_SUCCESS;
	int stateCalls = 0;
	int extensionQueries = 0;
	bool chainedWrongStype = false;
};

Fake fake;
std::array<int, 1> handleStorage{};

template <typename Handle> [[nodiscard]] Handle fakeHandle(void *p)
{
	// reinterpret_cast: the C API's handles are opaque pointers that the fakes below never follow.
	return reinterpret_cast<Handle>(p);
}

[[nodiscard]] zes_driver_handle_t driver() { return fakeHandle<zes_driver_handle_t>(&handleStorage[0]); }
[[nodiscard]] zes_device_handle_t device() { return fakeHandle<zes_device_handle_t>(&handleStorage[0]); }

[[nodiscard]] std::size_t moduleIndex(zes_mem_handle_t h)
{
	return static_cast<std::size_t>(reinterpret_cast<FakeModule *>(h) - fake.modules.data());
}

void reset() { fake = Fake{}; }

constexpr uint64_t MIB = 1024ULL * 1024ULL;

} // namespace

extern "C" {

ze_result_t zesDriverGetExtensionProperties(zes_driver_handle_t, uint32_t *pCount,
											zes_driver_extension_properties_t *pExtensionProperties)
{
	++fake.extensionQueries;
	if (fake.extensionResult != ZE_RESULT_SUCCESS) {
		return fake.extensionResult;
	}
	const uint32_t available = fake.advertiseExtension ? 2U : 1U;
	if (pExtensionProperties == nullptr) {
		*pCount = available;
		return ZE_RESULT_SUCCESS;
	}
	std::strncpy(pExtensionProperties[0].name, "ZES_extension_unrelated", ZES_MAX_EXTENSION_NAME - 1);
	pExtensionProperties[0].version = ZE_MAKE_VERSION(1, 0);
	if (fake.advertiseExtension && *pCount > 1) {
		std::strncpy(pExtensionProperties[1].name, ZES_INTEL_MEMORY_CPU_VISIBLE_EXP_STATE_NAME,
					 ZES_MAX_EXTENSION_NAME - 1);
		pExtensionProperties[1].version = ZES_INTEL_MEMORY_CPU_VISIBLE_EXP_STATE_VERSION_CURRENT;
	}
	*pCount = available;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesDeviceEnumMemoryModules(zes_device_handle_t, uint32_t *pCount, zes_mem_handle_t *phMemory)
{
	const auto available = static_cast<uint32_t>(fake.modules.size());
	if (phMemory != nullptr) {
		for (uint32_t i = 0; i < available && i < *pCount; ++i) {
			phMemory[i] = fakeHandle<zes_mem_handle_t>(&fake.modules[i]);
		}
	}
	*pCount = available;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesMemoryGetProperties(zes_mem_handle_t hMemory, zes_mem_properties_t *pProperties)
{
	pProperties->location = fake.modules.at(moduleIndex(hMemory)).location;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesMemoryGetState(zes_mem_handle_t hMemory, zes_mem_state_t *pState)
{
	++fake.stateCalls;
	if (fake.stateResult != ZE_RESULT_SUCCESS) {
		return fake.stateResult;
	}
	const auto &module = fake.modules.at(moduleIndex(hMemory));
	// The caller owns the chained struct; pNext is const only in the declaration.
	auto *ext = static_cast<zes_intel_mem_cpu_visible_exp_state_t *>(const_cast<void *>(pState->pNext));
	if (ext == nullptr) {
		return ZE_RESULT_SUCCESS;
	}
	if (ext->stype != ZES_INTEL_STRUCTURE_TYPE_MEMORY_CPU_VISIBLE_EXP_STATE) {
		fake.chainedWrongStype = true;
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	ext->cpuVisibleSize = module.cpuVisibleSize;
	ext->cpuVisibleUsed = module.cpuVisibleUsed;
	return ZE_RESULT_SUCCESS;
}

} // extern "C"

TEST_CASE("reads the CPU visible size and use of one device local module")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	CHECK(state.sizeBytes == 256 * MIB);
	CHECK(state.usedBytes == 4 * MIB);
	CHECK_FALSE(fake.chainedWrongStype);
}

TEST_CASE("sums the device local modules and skips system memory")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB},
					{ZES_MEM_LOC_SYSTEM, 999 * MIB, 999 * MIB},
					{ZES_MEM_LOC_DEVICE, 256 * MIB, 8 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	CHECK(state.sizeBytes == 512 * MIB);
	CHECK(state.usedBytes == 12 * MIB);
	CHECK(fake.stateCalls == 2);
}

TEST_CASE("is unsupported, without chaining the struct, where the driver does not advertise the extension")
{
	reset();
	fake.advertiseExtension = false;
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.stateCalls == 0);
}

TEST_CASE("checks the extension list once")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	const int queries = fake.extensionQueries;
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	CHECK(fake.extensionQueries == queries);
}

TEST_CASE("checks the extension list again after it could not be read")
{
	reset();
	fake.extensionResult = ZE_RESULT_ERROR_UNKNOWN;
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.stateCalls == 0);

	fake.extensionResult = ZE_RESULT_SUCCESS;
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	CHECK(state.sizeBytes == 256 * MIB);
	CHECK(state.usedBytes == 4 * MIB);
}

TEST_CASE("checks the extension list once where the driver does not advertise the extension")
{
	reset();
	fake.advertiseExtension = false;
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	const int queries = fake.extensionQueries;
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.extensionQueries == queries);
}

TEST_CASE("is unsupported where the kernel driver does not report the CPU visible use")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 0}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), false) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.stateCalls == 0);
}

TEST_CASE("reads zero use on an idle device whose kernel driver reports it")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 0}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	REQUIRE(m.getState(state) == ZE_RESULT_SUCCESS);
	CHECK(state.sizeBytes == 256 * MIB);
	CHECK(state.usedBytes == 0);
}

TEST_CASE("is unsupported where the kernel reports no CPU visible size")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 0, 0}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{.sizeBytes = 7, .usedBytes = 7};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(state.sizeBytes == 7);
}

TEST_CASE("is unsupported on a device without device local memory")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_SYSTEM, 256 * MIB, 4 * MIB}};
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.stateCalls == 0);
}

TEST_CASE("passes on the error from zesMemoryGetState")
{
	reset();
	fake.modules = {{ZES_MEM_LOC_DEVICE, 256 * MIB, 4 * MIB}};
	fake.stateResult = ZE_RESULT_ERROR_DEVICE_LOST;
	cpuVisibleMemory m;
	REQUIRE(m.init(driver(), device(), true) == ZE_RESULT_SUCCESS);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_DEVICE_LOST);
}

TEST_CASE("is uninitialized without handles")
{
	reset();
	cpuVisibleMemory m;
	CHECK(m.init(nullptr, nullptr, true) == ZE_RESULT_ERROR_UNINITIALIZED);
	CpuVisibleMemoryState state{};
	CHECK(m.getState(state) == ZE_RESULT_ERROR_UNINITIALIZED);
}

#endif
