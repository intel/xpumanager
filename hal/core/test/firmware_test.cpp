/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#ifdef INFO
#undef INFO
#endif

#include "device.h"
#include "firmware.h"
#include "utility/scope_exit.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <igsc_lib.h>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace {

constexpr uint32_t DEVICE_INDEX = 3;
constexpr uint8_t DEVICE_BUS = 3; // the mocked GPU is at 0000:03:00.0
constexpr char MEI_DEVICE_PATH[] = "/dev/mei1";
constexpr char MISSING_IMAGE[] = "/nonexistent/xpum-firmware-test/image.bin";

constexpr char IGSC_HINT[] =
	" The GPU runtime needs the shared igsc library to reach the firmware; check that it is installed.";

/** @brief What the mocked Level Zero Sysman and IGSC report about the device */
struct MockState
{
	ze_result_t enumResult = ZE_RESULT_SUCCESS;	 // result of zesDeviceEnumFirmwares
	std::vector<std::string> names;				 // firmware names Sysman lists, in enumeration order
	std::vector<size_t> unreadable;				 // positions in names whose properties query fails
	std::string meiPath = MEI_DEVICE_PATH;		 // GSC MEI node that IGSC finds for the GPU, empty for none
	bool meiListed = false;						 // the IGSC iterator has returned meiPath
	int meiListings = 0;						 // IGSC device iterations started
	int gscVersionResult = IGSC_SUCCESS;		 // result of IGSC's GFX firmware version query over meiPath
	int gscQueries = 0;							 // IGSC GFX firmware version queries of the GSC
	int updateStatusResult = IGSC_SUCCESS;		 // result of IGSC's firmware update status query
	uint32_t updateFlags = 0;					 // firmware update flags the GSC reports
	int updateStatusQueries = 0;				 // calls of igsc_device_fw_update_status
	int flashCalls = 0;							 // calls of zesFirmwareFlash
	bool deviceStateExtension = true;			 // the driver advertises ZES_DEVICE_EXT_STATE_NAME
	ze_result_t stateResult = ZE_RESULT_SUCCESS; // result of zesDeviceGetState
	zes_device_state_ext_flags_t stateFlags = 0; // extended device state flags zesDeviceGetState reports
	int stateQueries = 0;						 // calls of zesDeviceGetState
};

MockState mock;

// The fake handles point into this storage, and a firmware handle's offset is its index in mock.names.
std::array<char, 8> handleStorage{};
char deviceStorage = 0;
char iteratorStorage = 0;
char contextStorage = 0;
char driverStorage = 0;

/** @brief Log sink that keeps every message, so a test can check what the user is shown */
class CaptureSink final : public Sink
{
	std::string captured;

public:
	/**
	 * @brief Keeps one message, with its prefix
	 *
	 * @param [in] record The message
	 */
	void emit(const LogRecord &record) override
	{
		captured += std::string(record.prefix);
		captured += std::string(record.msg);
	}

	/** @brief Nothing to flush */
	void sync() noexcept override {}

	/**
	 * @brief All messages so far
	 *
	 * @return const std::string& The messages, in order
	 */
	[[nodiscard]] const std::string &str() const noexcept { return captured; }
};

/**
 * @brief Updates one firmware type on a device whose Sysman and IGSC report what the mock holds
 *
 * The image file does not exist, so an update that gets past the firmware handle check stops when
 * it reads the image, before anything is flashed.
 *
 * @param [in] type Firmware type, as passed to updatefw -t
 * @param [out] errors Every message the update logged
 * @return ze_result_t What firmware::updateFW() returned
 */
ze_result_t updateType(const char *type, std::string &errors)
{
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	device dev;
	// As in device initialization, pci::init() looks the GPU's GSC MEI node up through IGSC.
	REQUIRE(dev.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
	firmware fw;
	// init() also looks for AMC cards, which may log; only the update's own messages are captured.
	REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
	fw.setZesDriver(reinterpret_cast<zes_driver_handle_t>(&driverStorage));

	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setSink(sink);
	ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};

	firmwareInfo info{};
	info.firmwareType = type;
	info.filePath = MISSING_IMAGE;
	info.deviceIndex = DEVICE_INDEX;
	info.dev = &dev;
	ze_result_t result = fw.updateFW(&info);
	errors = sink->str();
	return result;
}

} // namespace

/**
 * @brief Mock: Level Zero firmware enumeration, listing the names in the mock
 *
 * @param [in,out] pCount Number of handles phFirmware has room for; set to the number listed
 * @param [out] phFirmware Handles of the listed firmware, or nullptr to only count them
 * @return ze_result_t mock.enumResult, or an error when the mock lists more firmware than it has handles for
 */
extern "C" ze_result_t __wrap_zesDeviceEnumFirmwares(zes_device_handle_t, uint32_t *pCount,
													 zes_firmware_handle_t *phFirmware)
{
	if (mock.enumResult != ZE_RESULT_SUCCESS) {
		return mock.enumResult;
	}
	if (mock.names.size() > handleStorage.size()) {
		return ZE_RESULT_ERROR_OUT_OF_HOST_MEMORY;
	}
	if (phFirmware != nullptr) {
		for (size_t i = 0; i < *pCount && i < mock.names.size(); i++) {
			phFirmware[i] = reinterpret_cast<zes_firmware_handle_t>(&handleStorage[i]);
		}
	}
	*pCount = static_cast<uint32_t>(mock.names.size());
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Mock: Level Zero firmware properties, named after the handle's entry in the mock
 *
 * @param [in] hFirmware Handle returned by the enumeration mock
 * @param [out] pProperties Properties with the firmware's name and a fixed version
 * @return ze_result_t ZE_RESULT_SUCCESS; ZE_RESULT_ERROR_DEVICE_LOST for a handle listed in mock.unreadable,
 *         or an error for a handle the enumeration mock did not return
 */
extern "C" ze_result_t __wrap_zesFirmwareGetProperties(zes_firmware_handle_t hFirmware,
													   zes_firmware_properties_t *pProperties)
{
	const auto index = static_cast<size_t>(reinterpret_cast<char *>(hFirmware) - handleStorage.data());
	if (index >= mock.names.size()) {
		return ZE_RESULT_ERROR_INVALID_NULL_HANDLE;
	}
	if (std::ranges::find(mock.unreadable, index) != mock.unreadable.end()) {
		return ZE_RESULT_ERROR_DEVICE_LOST;
	}
	*pProperties = {};
	mock.names[index].copy(pProperties->name, sizeof(pProperties->name) - 1);
	std::string_view("1.0").copy(pProperties->version, sizeof(pProperties->version) - 1);
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Mock: Level Zero firmware flash, which no test may reach
 *
 * @return ze_result_t Always an error, after counting the call
 */
extern "C" ze_result_t __wrap_zesFirmwareFlash(zes_firmware_handle_t, void *, uint32_t)
{
	++mock.flashCalls;
	return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
}

/**
 * @brief Mock: Level Zero driver extensions, listing the device state extension when the mock has it
 *
 * @param [in,out] pCount Number of entries pExtensionProperties has room for; set to the number listed
 * @param [out] pExtensionProperties The listed extensions, or nullptr to only count them
 * @return ze_result_t Always ZE_RESULT_SUCCESS
 */
extern "C" ze_result_t __wrap_zesDriverGetExtensionProperties(zes_driver_handle_t, uint32_t *pCount,
															  zes_driver_extension_properties_t *pExtensionProperties)
{
	const uint32_t listed = mock.deviceStateExtension ? 1 : 0;
	if (pExtensionProperties != nullptr && *pCount > 0 && listed > 0) {
		pExtensionProperties[0] = {};
		std::string_view(ZES_DEVICE_EXT_STATE_NAME)
			.copy(pExtensionProperties[0].name, sizeof(pExtensionProperties[0].name) - 1);
		pExtensionProperties[0].version = ZES_DEVICE_EXT_STATE_VERSION_1_0;
	}
	*pCount = listed;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Mock: Level Zero device state, reporting the mock's extended state flags through pNext
 *
 * @param [in,out] pState Device state; its pNext must be the extended state when the driver advertises it
 * @return ze_result_t mock.stateResult
 */
extern "C" ze_result_t __wrap_zesDeviceGetState(zes_device_handle_t, zes_device_state_t *pState)
{
	++mock.stateQueries;
	if (mock.stateResult != ZE_RESULT_SUCCESS) {
		return mock.stateResult;
	}
	auto *ext = static_cast<zes_device_ext_state_t *>(const_cast<void *>(pState->pNext));
	if (ext != nullptr && ext->stype == ZES_STRUCTURE_TYPE_DEVICE_EXT_STATE) {
		ext->flags = mock.stateFlags;
	}
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Mock: Level Zero PCI properties of the GPU
 *
 * @param [out] pProperties Properties whose address is the mocked GPU's
 * @return ze_result_t Always ZE_RESULT_SUCCESS
 */
extern "C" ze_result_t __wrap_zesDevicePciGetProperties(zes_device_handle_t, zes_pci_properties_t *pProperties)
{
	pProperties->address = {};
	pProperties->address.bus = DEVICE_BUS;
	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Mock: IGSC device iterator creation
 *
 * @param [out] iter The fake iterator
 * @return int Always IGSC_SUCCESS
 */
extern "C" int __wrap_igsc_device_iterator_create(igsc_device_iterator **iter)
{
	mock.meiListed = false;
	++mock.meiListings;
	*iter = reinterpret_cast<igsc_device_iterator *>(&iteratorStorage);
	return IGSC_SUCCESS;
}

/**
 * @brief Mock: IGSC device iteration, returning the GPU's GSC MEI node once when the mock has one
 *
 * @param [out] info The GSC MEI node and the GPU's PCI address
 * @return int IGSC_SUCCESS for the node, IGSC_ERROR_DEVICE_NOT_FOUND when there is no further one
 */
extern "C" int __wrap_igsc_device_iterator_next(igsc_device_iterator *, igsc_device_info *info)
{
	if (mock.meiPath.empty() || mock.meiListed) {
		return IGSC_ERROR_DEVICE_NOT_FOUND;
	}
	mock.meiListed = true;
	*info = {};
	mock.meiPath.copy(info->name, sizeof(info->name) - 1);
	info->bus = DEVICE_BUS;
	return IGSC_SUCCESS;
}

/** @brief Mock: IGSC device iterator release, nothing to release */
extern "C" void __wrap_igsc_device_iterator_destroy(igsc_device_iterator *) {}

/**
 * @brief Mock: IGSC device context creation, which like IGSC does not talk to the GSC yet
 *
 * @param [out] handle Handle given a fake context
 * @return int Always IGSC_SUCCESS
 */
extern "C" int __wrap_igsc_device_init_by_device(igsc_device_handle *handle, const char *)
{
	handle->ctx = reinterpret_cast<igsc_lib_ctx *>(&contextStorage);
	return IGSC_SUCCESS;
}

/**
 * @brief Mock: IGSC GFX firmware version query, the first request that reaches the GSC
 *
 * @return int mock.gscVersionResult
 */
extern "C" int __wrap_igsc_device_fw_version(igsc_device_handle *, igsc_fw_version *)
{
	++mock.gscQueries;
	return mock.gscVersionResult;
}

/**
 * @brief Mock: IGSC firmware update status query, which says whether in-band firmware update is blocked
 *
 * @param [out] fwStatus Status of the last update, always 0
 * @param [out] fwFlags  mock.updateFlags
 * @return int mock.updateStatusResult
 */
extern "C" int __wrap_igsc_device_fw_update_status(igsc_device_handle *, uint32_t *fwStatus, uint32_t *fwFlags)
{
	++mock.updateStatusQueries;
	if (mock.updateStatusResult == IGSC_SUCCESS) {
		*fwStatus = 0;
		*fwFlags = mock.updateFlags;
	}
	return mock.updateStatusResult;
}

/**
 * @brief Mock: status of the last GSC request
 *
 * @return uint32_t Always 0, the firmware's success status
 */
extern "C" uint32_t __wrap_igsc_get_last_firmware_status(igsc_device_handle *) { return 0; }

/**
 * @brief Mock: IGSC device context release
 *
 * @param [in,out] handle Handle whose fake context is dropped
 * @return int Always IGSC_SUCCESS
 */
extern "C" int __wrap_igsc_device_close(igsc_device_handle *handle)
{
	handle->ctx = nullptr;
	return IGSC_SUCCESS;
}

TEST_CASE("An update on a device whose Sysman lists no firmware points at the igsc library")
{
	// What Sysman reports for a card without a flash override when it cannot load igsc
	mock = {};
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == std::string("[Error] Level Zero Sysman exposes no GFX firmware on device 3.") + IGSC_HINT + "\n");
	CHECK(mock.gscQueries == 1);
}

TEST_CASE("An update on a device whose Sysman lists only the flash override points at the igsc library")
{
	// What Sysman reports for a card with a flash override when it cannot load igsc
	mock = {};
	mock.names = {"Flash_Override"};
	std::string errors;

	const ze_result_t result = updateType("GFX_DATA", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors ==
		  std::string("[Error] Level Zero Sysman exposes no GFX_DATA firmware on device 3.") + IGSC_HINT + "\n");
	CHECK(mock.gscQueries == 1);
}

TEST_CASE("A firmware type the device lacks gets no igsc hint when Sysman reaches the GSC")
{
	mock = {};
	mock.names = {"GFX", "GFX_DATA", "FanTable"};
	std::string errors;

	const ze_result_t result = updateType("OP_CODE", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == "[Error] Level Zero Sysman exposes no OP_CODE firmware on device 3.\n");
	CHECK(mock.gscQueries == 0);
}

TEST_CASE("A missing GFX firmware gets no igsc hint when Sysman lists other firmware it reaches through igsc")
{
	for (const char *name : {"GFX_DATA", "OptionROM", "PSC", "FanTable", "VRConfig"}) {
		mock = {};
		mock.names = {name};
		std::string errors;

		const ze_result_t result = updateType("GFX", errors);
		CHECK_MESSAGE(result == ZE_RESULT_ERROR_UNKNOWN, name);
		CHECK_MESSAGE(errors == "[Error] Level Zero Sysman exposes no GFX firmware on device 3.\n", name);
		CHECK_MESSAGE(mock.gscQueries == 0, name);
	}
}

TEST_CASE("A device without a GSC, such as an integrated GPU, gets no igsc hint")
{
	// Sysman lists no firmware for it even with a working igsc, and igsc finds no GSC MEI node for it
	mock = {};
	mock.meiPath.clear();
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == "[Error] Level Zero Sysman exposes no GFX firmware on device 3.\n");
	CHECK(mock.gscQueries == 0);
}

TEST_CASE("A GSC that does not answer gets no igsc hint")
{
	// For example in a container without the MEI device node: sysfs still lists the node, but Sysman
	// lists no firmware with a working igsc either, as no request reaches the GSC
	mock = {};
	mock.gscVersionResult = IGSC_ERROR_DEVICE_NOT_FOUND;
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == "[Error] Level Zero Sysman exposes no GFX firmware on device 3.\n");
	CHECK(mock.gscQueries == 1);
}

TEST_CASE("A missing flash override gets no igsc hint, as Sysman does not reach it through igsc")
{
	mock = {};
	std::string errors;

	const ze_result_t result = updateType("FDO", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == "[Error] Level Zero Sysman exposes no FDO firmware on device 3.\n");
	CHECK(mock.gscQueries == 0);
}

TEST_CASE("A failed firmware enumeration is reported with its error and gets no igsc hint")
{
	mock = {};
	mock.enumResult = ZE_RESULT_ERROR_UNINITIALIZED;
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == "[Error] Failed to enumerate firmwares. 0x78000001 (ZE_RESULT_ERROR_UNINITIALIZED)\n"
					"[Error] Level Zero Sysman exposes no GFX firmware on device 3.\n");
	CHECK(mock.gscQueries == 0);
}

TEST_CASE("An update of firmware the device exposes still goes on to read the image")
{
	mock = {};
	mock.names = {"GFX"};
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_INVALID_SIZE);
	CHECK(errors == std::string("[Error] Firmware image '") + MISSING_IMAGE + "' is empty or unreadable.\n");
	CHECK(mock.flashCalls == 0);
	CHECK(mock.gscQueries == 0);
}

TEST_CASE("A firmware listed after one with an unknown name is still found")
{
	mock = {};
	mock.names = {"SomeNewFirmware", "GFX"};
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_INVALID_SIZE);
	CHECK(errors == std::string("[Error] Firmware image '") + MISSING_IMAGE + "' is empty or unreadable.\n");
	CHECK(mock.flashCalls == 0);
}

TEST_CASE("A firmware with an unknown name does not count as a failed enumeration")
{
	// Only a successful enumeration gives the igsc hint, so the hint shows that the unknown name was not
	// taken for a failure.
	mock = {};
	mock.names = {"SomeNewFirmware"};
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(errors == std::string("[Error] Level Zero Sysman exposes no GFX firmware on device 3.") + IGSC_HINT + "\n");
	CHECK(mock.gscQueries == 1);
}

TEST_CASE("A firmware listed after one whose properties cannot be read is still found")
{
	mock = {};
	mock.names = {"GFX_DATA", "GFX"};
	mock.unreadable = {0};
	std::string errors;

	const ze_result_t result = updateType("GFX", errors);
	CHECK(result == ZE_RESULT_ERROR_INVALID_SIZE);
	CHECK(errors == std::string("[Error] Failed to get firmware properties. 0x70000001 (ZE_RESULT_ERROR_DEVICE_LOST)\n"
								"[Error] Firmware image '") +
						MISSING_IMAGE + "' is empty or unreadable.\n");
	CHECK(mock.flashCalls == 0);
}

TEST_CASE("A missing firmware on a device in survivability mode names the firmware it exposes")
{
	mock = {};
	mock.names = {"Flash_Override"};
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	device dev;
	REQUIRE(dev.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
	dev.setDevState(ZES_DEVICE_STATE_EXT_FLAG_WEDGED | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY);
	firmware fw;
	REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);

	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setSink(sink);
	ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};

	firmwareInfo info{};
	info.firmwareType = "GFX";
	info.filePath = MISSING_IMAGE;
	info.deviceIndex = DEVICE_INDEX;
	info.dev = &dev;
	CHECK(fw.updateFW(&info) == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(sink->str() ==
		  std::string("[Error] Level Zero Sysman exposes no GFX firmware on device 3 in survivability mode (it "
					  "exposes: Flash_Override).") +
			  IGSC_HINT + "\n");
}

TEST_CASE("A device in survivability mode whose firmware cannot be read is not reported as a failed enumeration")
{
	// The enumeration lists two firmware, but neither answers its properties query.
	mock = {};
	mock.names = {"GFX_DATA", "Flash_Override"};
	mock.unreadable = {0, 1};
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	device dev;
	REQUIRE(dev.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
	dev.setDevState(ZES_DEVICE_STATE_EXT_FLAG_WEDGED | ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY);
	firmware fw;
	REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);

	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setSink(sink);
	ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};

	firmwareInfo info{};
	info.firmwareType = "GFX";
	info.filePath = MISSING_IMAGE;
	info.deviceIndex = DEVICE_INDEX;
	info.dev = &dev;
	CHECK(fw.updateFW(&info) == ZE_RESULT_ERROR_UNKNOWN);
	CHECK(sink->str() == "[Error] Failed to get firmware properties. 0x70000001 (ZE_RESULT_ERROR_DEVICE_LOST)\n"
						 "[Error] Failed to get firmware properties. 0x70000001 (ZE_RESULT_ERROR_DEVICE_LOST)\n"
						 "[Error] Level Zero Sysman exposes no GFX firmware on device 3 in survivability mode (it "
						 "lists 2 firmware, but none could be read: ZE_RESULT_ERROR_DEVICE_LOST).\n");
}

TEST_CASE("offersFirmware tells which firmware Sysman offers and what it offers instead")
{
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	// Firmware and AMC lookups log their failures; keep them off the test output.
	Logger::instance().setSink(std::make_shared<CaptureSink>());
	ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};

	SUBCASE("a device in flash override mode offers only the FDO image")
	{
		mock = {};
		mock.names = {"Flash_Override"};
		firmware fw;
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		std::string exposed;
		CHECK(fw.offersFirmware("FDO", &exposed));
		CHECK(exposed.empty());
		CHECK_FALSE(fw.offersFirmware("GFX", &exposed));
		CHECK(exposed == "it exposes: Flash_Override");
		CHECK_FALSE(fw.offersFirmware("gfx_data"));
	}
	SUBCASE("OP_DATA is offered with the option ROM")
	{
		mock = {};
		mock.names = {"GFX", "OptionROM"};
		firmware fw;
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		CHECK(fw.offersFirmware("GFX"));
		CHECK(fw.offersFirmware("OP_CODE"));
		CHECK(fw.offersFirmware("OP_DATA"));
	}
	SUBCASE("a failed enumeration offers nothing and says why")
	{
		mock = {};
		mock.enumResult = ZE_RESULT_ERROR_UNINITIALIZED;
		firmware fw;
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		std::string exposed;
		CHECK_FALSE(fw.offersFirmware("GFX", &exposed));
		CHECK(exposed == "firmware enumeration failed: ZE_RESULT_ERROR_UNINITIALIZED");
	}
	SUBCASE("a device that lists no firmware says so")
	{
		mock = {};
		firmware fw;
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		std::string exposed;
		CHECK_FALSE(fw.offersFirmware("GFX", &exposed));
		CHECK(exposed == "it exposes no firmware");
	}
	SUBCASE("enumerating again after init() keeps no name or handle from before")
	{
		mock = {};
		mock.names = {"GFX", "GFX_DATA"};
		firmware fw;
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		CHECK(fw.offersFirmware("GFX"));

		// For example after a reset into flash override mode, the device lists other firmware.
		mock.names = {"Flash_Override"};
		REQUIRE(fw.init(deviceHandle) == ZE_RESULT_SUCCESS);
		std::string exposed;
		CHECK_FALSE(fw.offersFirmware("GFX", &exposed));
		CHECK(exposed == "it exposes: Flash_Override");
		CHECK_FALSE(fw.offersFirmware("GFX_DATA"));
		CHECK(fw.offersFirmware("FDO"));
	}
}

TEST_CASE("An FDO update of a device in flash override mode goes on to read the image")
{
	mock = {};
	mock.names = {"Flash_Override"};
	mock.stateFlags = ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY | ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE;
	std::string errors;

	const ze_result_t result = updateType("FDO", errors);
	CHECK(result == ZE_RESULT_ERROR_INVALID_SIZE);
	CHECK(errors == std::string("[Error] Firmware image '") + MISSING_IMAGE + "' is empty or unreadable.\n");
	CHECK(mock.stateQueries == 1);
	CHECK(mock.flashCalls == 0);
}

TEST_CASE("An FDO update of a device that is not in flash override mode is refused")
{
	struct Case
	{
		zes_device_state_ext_flags_t flags;
		const char *shown; // how the error message shows the flags
	};
	for (const Case c : {Case{0, "0x0"}, Case{ZES_DEVICE_STATE_EXT_FLAG_NORMAL, "0x1"},
						 Case{ZES_DEVICE_STATE_EXT_FLAG_SURVIVABILITY, "0x4"}}) {
		mock = {};
		mock.names = {"Flash_Override"};
		mock.stateFlags = c.flags;
		std::string errors;

		const ze_result_t result = updateType("FDO", errors);
		CHECK_MESSAGE(result == ZE_RESULT_ERROR_NOT_AVAILABLE, c.shown);
		CHECK_MESSAGE(errors == std::string("[Error] Device 3 is not in flash override mode (device state flags ") +
									c.shown +
									"). An FDO image can only be flashed to a device in flash override mode.\n",
					  c.shown);
		CHECK_MESSAGE(mock.flashCalls == 0, c.shown);
	}
}

TEST_CASE("An FDO update is refused when the driver does not report the extended device state")
{
	mock = {};
	mock.names = {"Flash_Override"};
	mock.deviceStateExtension = false;
	std::string errors;

	const ze_result_t result = updateType("FDO", errors);
	CHECK(result == ZE_RESULT_ERROR_UNSUPPORTED_FEATURE);
	CHECK(errors == std::string("[Error] Cannot confirm that device 3 is in flash override mode: the Level Zero "
								"driver does not support ") +
						ZES_DEVICE_EXT_STATE_NAME + ".\n");
	// The extension is not attached to a driver that does not advertise it
	CHECK(mock.stateQueries == 0);
	CHECK(mock.flashCalls == 0);
}

TEST_CASE("An FDO update is refused when the device state cannot be read")
{
	mock = {};
	mock.names = {"Flash_Override"};
	mock.stateResult = ZE_RESULT_ERROR_DEVICE_LOST;
	std::string errors;

	const ze_result_t result = updateType("FDO", errors);
	CHECK(result == ZE_RESULT_ERROR_DEVICE_LOST);
	CHECK(errors == "[Error] Cannot confirm that device 3 is in flash override mode: failed to get the device "
					"state. 0x70000001 (ZE_RESULT_ERROR_DEVICE_LOST)\n");
	CHECK(mock.flashCalls == 0);
}

TEST_CASE("Updates other than FDO do not check for flash override mode")
{
	mock = {};
	mock.names = {"GFX"};
	std::string errors;

	CHECK(updateType("GFX", errors) == ZE_RESULT_ERROR_INVALID_SIZE);
	CHECK(mock.stateQueries == 0);
}

/**
 * @brief Asks whether the mocked device takes an in-band firmware update, as updatefw does before it flashes
 *
 * @param [out] errors Every message the check logged
 * @return ze_result_t What firmware::checkInbandUpdateEnabled() returned
 */
static ze_result_t checkInband(std::string &errors)
{
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	device dev;
	REQUIRE(dev.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);

	auto sink = std::make_shared<CaptureSink>();
	Logger::instance().setSink(sink);
	ScopeExit restoreSink{[] { Logger::instance().setSink(nullptr); }};

	const ze_result_t result = firmware::checkInbandUpdateEnabled(DEVICE_INDEX, dev.getPCI());
	errors = sink->str();
	return result;
}

TEST_CASE("A device whose GSC firmware has in-band firmware update disabled is refused")
{
	mock = {};
	mock.updateFlags = IGSC_FW_UPDATE_FLAG_BLOCKED;
	std::string errors;

	CHECK(checkInband(errors) == ZE_RESULT_ERROR_NOT_AVAILABLE);
	CHECK(errors.find("Cannot update the firmware of device 3 (0000:03:00.0): in-band firmware update is "
					  "disabled on it.") != std::string::npos);
	CHECK(mock.updateStatusQueries == 1);
}

TEST_CASE("A device is updated when in-band firmware update is enabled or its state is unknown")
{
	struct Row
	{
		const char *name;
		int result;
		uint32_t flags;
	};
	const Row rows[] = {
		{"enabled", IGSC_SUCCESS, 0},
		{"update in progress", IGSC_SUCCESS, IGSC_FW_UPDATE_FLAG_IN_PROGRESS},
		{"GSC firmware without the query", IGSC_ERROR_PROTOCOL, IGSC_FW_UPDATE_FLAG_BLOCKED},
	};
	for (const Row &row : rows) {
		CAPTURE(row.name);
		mock = {};
		mock.updateStatusResult = row.result;
		mock.updateFlags = row.flags;
		std::string errors;

		CHECK(checkInband(errors) == ZE_RESULT_SUCCESS);
		CHECK(errors.empty());
		CHECK(mock.updateStatusQueries == 1);
	}
}

TEST_CASE("A device without a GSC MEI node is not asked for its in-band firmware update state")
{
	mock = {};
	mock.meiPath.clear();
	mock.updateFlags = IGSC_FW_UPDATE_FLAG_BLOCKED;
	std::string errors;

	CHECK(checkInband(errors) == ZE_RESULT_SUCCESS);
	CHECK(mock.updateStatusQueries == 0);
}

TEST_CASE("A firmware update leaves the in-band firmware update state to its caller")
{
	// updatefw asks once per device before it flashes anything, so neither a firmware type nor a pass or
	// component of a composite package asks again
	for (const char *type : {"GFX", "GFX_DATA", "OP_CODE", "FAN_TABLE", "VR_CONFIG", "AMC", "FDO", "COMPOSITE"}) {
		CAPTURE(type);
		mock = {};
		mock.names = {"GFX", "OptionROM", "FDO"};
		mock.stateFlags = ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE;
		mock.updateFlags = IGSC_FW_UPDATE_FLAG_BLOCKED;
		std::string errors;

		std::ignore = updateType(type, errors);
		CHECK(errors.find("in-band firmware update is disabled") == std::string::npos);
		CHECK(mock.updateStatusQueries == 0);
	}
}

TEST_CASE("pci::init calls inside a MeiDeviceListScope share one MEI device listing")
{
	mock = {};
	const auto deviceHandle = reinterpret_cast<zes_device_handle_t>(&deviceStorage);
	{
		const MeiDeviceListScope scope;
		device first;
		device second;
		REQUIRE(first.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
		REQUIRE(second.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
		CHECK(mock.meiListings == 1);
		CHECK(first.getPCI()->getMeiDevicePath() == MEI_DEVICE_PATH);
		CHECK(second.getPCI()->getMeiDevicePath() == MEI_DEVICE_PATH);
	}
	// Outside a scope, e.g. a device read again after a reset, the MEI devices are listed afresh.
	device later;
	REQUIRE(later.getPCI()->init(deviceHandle) == ZE_RESULT_SUCCESS);
	CHECK(mock.meiListings == 2);
}
