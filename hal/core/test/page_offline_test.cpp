/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

// Tests the extensions build of pageOffline (hal/core/extensions/offline_page.cpp), which reads the
// offline memory pages through ZES_intel_memory_page_offline. Defines the Level Zero entry points it
// calls itself, so it runs without a GPU.

#if __has_include(<doctest/doctest.h>)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "offline_page.h"
#include "zes_intel_gpu_sysman.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace {

struct FakePage
{
	uint64_t address = 0;
	uint32_t size = 0;
};

struct Fake
{
	/// Version advertised for ZES_intel_memory_page_offline; nullopt leaves it out of the list.
	std::optional<uint32_t> advertisedVersion = ZES_INTEL_MEMORY_PAGE_OFFLINE_EXP_VERSION_1_0;
	std::vector<FakePage> pages;
	int stateCalls = 0;
	bool sawWrongStatus = false;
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

void reset() { fake = Fake{}; }

ze_result_t fakeGetPageOfflineState(zes_device_handle_t, zes_intel_mem_page_status_exp_t pageStatus, uint32_t *pCount,
									zes_intel_mem_page_info_exp_t *pPageOfflineInfo)
{
	++fake.stateCalls;
	if (pageStatus != ZES_INTEL_MEM_PAGE_STATUS_EXP_OFFLINE) {
		fake.sawWrongStatus = true;
	}
	const auto available = static_cast<uint32_t>(fake.pages.size());
	if (pPageOfflineInfo != nullptr) {
		for (uint32_t i = 0; i < available && i < *pCount; ++i) {
			pPageOfflineInfo[i].pageAddress = fake.pages[i].address;
			pPageOfflineInfo[i].pageSize = fake.pages[i].size;
		}
	}
	*pCount = available;
	return ZE_RESULT_SUCCESS;
}

} // namespace

extern "C" {

ze_result_t zesDriverGetExtensionProperties(zes_driver_handle_t, uint32_t *pCount,
											zes_driver_extension_properties_t *pExtensionProperties)
{
	const uint32_t available = fake.advertisedVersion ? 2U : 1U;
	if (pExtensionProperties == nullptr) {
		*pCount = available;
		return ZE_RESULT_SUCCESS;
	}
	std::strncpy(pExtensionProperties[0].name, "ZES_extension_unrelated", ZES_MAX_EXTENSION_NAME - 1);
	pExtensionProperties[0].version = ZE_MAKE_VERSION(1, 0);
	if (fake.advertisedVersion && *pCount > 1) {
		std::strncpy(pExtensionProperties[1].name, ZES_INTEL_MEMORY_PAGE_OFFLINE_EXP_NAME, ZES_MAX_EXTENSION_NAME - 1);
		pExtensionProperties[1].version = *fake.advertisedVersion;
	}
	*pCount = available;
	return ZE_RESULT_SUCCESS;
}

ze_result_t zesDriverGetExtensionFunctionAddress(zes_driver_handle_t, const char *name, void **ppFunctionAddress)
{
	if (std::strcmp(name, "zesIntelDeviceMemoryGetPageOfflineStateExp") != 0) {
		*ppFunctionAddress = nullptr;
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}
	// reinterpret_cast: the C API hands extension functions back as void *.
	*ppFunctionAddress = reinterpret_cast<void *>(&fakeGetPageOfflineState);
	return ZE_RESULT_SUCCESS;
}

} // extern "C"

TEST_CASE("reads the offline pages where the driver advertises version 1.0")
{
	reset();
	fake.pages = {{0x1000, 4096}, {0x5000, 65536}};
	pageOffline p;
	REQUIRE(p.init(driver(), device()) == ZE_RESULT_SUCCESS);

	uint32_t count = 0;
	std::vector<memPageOfflineInfo> pages;
	REQUIRE(p.getDeviceMemoryPageOfflineState(&count, &pages) == ZE_RESULT_SUCCESS);
	CHECK(count == 2);
	REQUIRE(pages.size() == 2);
	CHECK(pages[1].pageAddress == 0x5000);
	CHECK(pages[1].pageSize == 65536);
	CHECK_FALSE(fake.sawWrongStatus);
}

TEST_CASE("does not call a newer version of the extension through the 1.0 signature")
{
	// A 1.1 driver takes (hDevice, pCount, pPageInfo): the 1.0 call would pass the status value 1
	// as pCount, and the driver would dereference it.
	reset();
	fake.advertisedVersion = ZE_MAKE_VERSION(1, 1);
	pageOffline p;
	REQUIRE(p.init(driver(), device()) == ZE_RESULT_SUCCESS);

	uint32_t count = 0;
	CHECK(p.getDeviceMemoryPageOfflineState(&count, nullptr) == ZE_RESULT_ERROR_UNSUPPORTED_VERSION);
	CHECK(fake.stateCalls == 0);
	CHECK(pageOfflineUnavailable(ZE_RESULT_ERROR_UNSUPPORTED_VERSION));
}

TEST_CASE("is unsupported where the driver exports the function but does not advertise the extension")
{
	reset();
	fake.advertisedVersion = std::nullopt;
	pageOffline p;
	REQUIRE(p.init(driver(), device()) == ZE_RESULT_SUCCESS);

	uint32_t count = 0;
	CHECK(p.getDeviceMemoryPageOfflineState(&count, nullptr) == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(fake.stateCalls == 0);
}

#endif // __has_include(<doctest/doctest.h>)
