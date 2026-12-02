/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "oem_serial.h"

#include <debug.h>
#include <device.h>
#include <firmware.h>
#include <pci.h>
#include <board_cache.h>
#include "zes_api.h"
#include "utility/compat/format.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4200)
#endif
#include <igsc_lib.h>
#ifdef __GNUC__
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <optional>
#include <memory>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <cstring>

namespace {

struct IgscDeviceCloser
{
	void operator()(igsc_device_handle *h) const noexcept { igsc_device_close(h); }
};

constexpr unsigned char ASCII_PRINTABLE_MIN = 0x20;
constexpr unsigned char ASCII_PRINTABLE_MAX = 0x7E;

/** A serial number from one source, or why that source has none. */
struct SerialLookup
{
	std::optional<std::string> serial;
	std::string failure;		   ///< Empty when @c serial is set
	bool permissionDenied = false; ///< The source could not be read because the caller is not privileged
};

/**
 * @brief Fetches the serial number of the given device from the AMC FRU data.
 *
 * Every serial number read from the AMC is cached for the rest of the boot. A cached one is used
 * without asking the AMC: the serial number of a device instance does not change, and an AMC in use
 * by another process can take many seconds to answer, or not answer at all.
 *
 * @param[in] d Device info structure.
 *
 * @retval serial  The FRU serial number, read from the AMC or the cache.
 * @retval failure The device has no AMC, or nothing is cached and the AMC query failed.
 */
[[nodiscard]] SerialLookup querySerialNumberFromAMC(devInfo &d)
{
	// hasAmc() returns false when no AMC is present, avoiding any I2C traffic.
	if (!d.dev->hasAmc()) {
		return {std::nullopt, "the device has no AMC"};
	}

	firmware *fw = d.dev->getFirmware();
	if (fw == nullptr) {
		return {std::nullopt, "no firmware interface to reach the AMC"};
	}

	const auto bdf = d.dev->getPCI()->getBDFStr();
	if (auto cached = loadCachedBoardSerial(bdf)) {
		DBG("Serial number of {} is from the cache: it was read from the AMC earlier in this boot\n", bdf.c_str());
		return {std::move(cached), {}};
	}

	std::array<char, 256> serialNum{};
	// Taken before the read, so a card replaced during it does not get this serial number cached
	const auto cacheKey = currentBoardCacheKey(bdf);
	const ze_result_t result =
		fw->getAmcSerialNumber(bdf.c_str(), serialNum.data(), static_cast<uint32_t>(serialNum.size()));
	if (result == ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
		return {std::nullopt, "nothing is cached for this boot and reading the AMC requires root privileges", true};
	}
	if (result != ZE_RESULT_SUCCESS || serialNum[0] == '\0') {
		DBG("Failed to get serial number from AMC for device {} (result: 0x{:X})\n", bdf.c_str(), result);
		const std::string_view why =
			result == ZE_RESULT_SUCCESS ? "the AMC returned an empty serial number" : l0_error_to_string(result);
		return {std::nullopt, xpum::compat::format("nothing is cached for this boot and the read failed ({})", why)};
	}

	std::string serial(serialNum.data(), strnlen(serialNum.data(), serialNum.size()));
	DBG("Serial number of {} read live from the AMC\n", bdf.c_str());
	if (cacheKey) {
		storeCachedBoardSerial(bdf, serial, *cacheKey);
	}
	return {std::move(serial), {}};
}

/**
 * @brief Queries the OEM serial number via IGSC, keeping its printable ASCII prefix.
 *
 * @param[in] meiDevicePath MEI device path used to open the target device.
 *
 * @retval serial  The sanitized OEM serial number.
 * @retval failure The path is empty, the device could not be opened, the query failed,
 *                 or the resulting serial number is empty.
 */
[[nodiscard]] SerialLookup queryOemSerialNumber(const std::string &meiDevicePath)
{
	if (meiDevicePath.empty()) {
		return {std::nullopt, "no MEI device"};
	}

	igsc_device_handle handle{};
	const int initRet = igsc_device_init_by_device(&handle, meiDevicePath.c_str());
	if (initRet != IGSC_SUCCESS) {
		return {std::nullopt, xpum::compat::format("cannot open {}", meiDevicePath),
				initRet == IGSC_ERROR_PERMISSION_DENIED};
	}
	const std::unique_ptr<igsc_device_handle, IgscDeviceCloser> device{&handle};

	igsc_oem_serial_number serial{};
	const int snRet = igsc_device_oem_serial_number(device.get(), &serial);
	if (snRet != IGSC_SUCCESS) {
		return {std::nullopt, xpum::compat::format("igsc_device_oem_serial_number failed ({})", snRet),
				snRet == IGSC_ERROR_PERMISSION_DENIED};
	}
	if (serial.length == 0) {
		return {std::nullopt, "the GSC has no OEM serial number"};
	}

	const size_t maxLen = std::min<size_t>(serial.length, sizeof(serial.sn));

	std::string serialNumber;
	std::ranges::copy(std::span{serial.sn, maxLen} | std::views::take_while([](unsigned char c) {
						  return c >= ASCII_PRINTABLE_MIN && c <= ASCII_PRINTABLE_MAX;
					  }) | std::views::transform([](unsigned char c) { return static_cast<char>(c); }),
					  std::back_inserter(serialNumber));

	if (serialNumber.empty()) {
		return {std::nullopt, "the OEM serial number has no printable characters"};
	}
	return {std::move(serialNumber), {}};
}

} // namespace

/**
 * @brief Retrieves an OEM serial number using a MEI device path.
 *
 * Initializes a device context for the provided path, queries the OEM serial
 * number, and sanitizes it to printable ASCII characters up to the first null
 * or non-printable byte.
 *
 * @param[in]  meiDevicePath MEI device path used to open the target device.
 * @param[out] serialNumber  Receives the sanitized OEM serial number.
 *
 * @retval 0                            Success.
 * @retval OEM_SERIAL_PERMISSION_DENIED The caller cannot access the MEI device.
 * @retval -1                           Other failures.
 */
int getOemSerialNumberByMeiPath(const std::string &meiDevicePath, std::string &serialNumber)
{
	auto [serial, failure, permissionDenied] = queryOemSerialNumber(meiDevicePath);
	if (!serial) {
		serialNumber.clear();
		DBG("No OEM serial number via IGSC: {}\n", failure);
		return permissionDenied ? OEM_SERIAL_PERMISSION_DENIED : -1;
	}
	serialNumber = std::move(*serial);
	return 0;
}

/**
 * @brief Says whether querySerialNumber() would ask the AMC of a device.
 *
 * It does when Sysman reports no serial number, the device has an AMC, and no serial number
 * read from that AMC is cached for this boot.
 *
 * @param[in] d Device info structure.
 *
 * @retval true  The AMC would be asked.
 * @retval false The serial number comes from Sysman or the cache, or the device has no AMC.
 */
bool serialNumberNeedsAmc(devInfo &d)
{
	if (!d.dev->hasAmc() || d.dev->getFirmware() == nullptr) {
		return false;
	}
	zes_device_properties_t props{};
	props.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	if (d.dev->zesGetDevProps(d.zesDeviceHdl, &props) != ZE_RESULT_SUCCESS ||
		std::string_view{props.serialNumber} != UNKNOWN_SERIAL) {
		return false;
	}
	return !loadCachedBoardSerial(d.dev->getPCI()->getBDFStr()).has_value();
}

/**
 * @brief Resolves the board serial number of a device.
 *
 * Sysman is queried first. When it reports "unknown", the AMC FRU data is
 * tried (if the device has an AMC), followed by the OEM serial number via IGSC.
 *
 * @param[in]  d                Device info structure.
 * @param[out] serialNumber     Receives the serial number, or "unknown" if no source provides one.
 * @param[out] permissionDenied Optional; set to true when a fallback source could not be read
 *                              because the caller is not privileged.
 *
 * @retval ZE_RESULT_SUCCESS Sysman device properties were read; @p serialNumber is populated.
 * @retval ZE_RESULT_ERROR_* Sysman device properties could not be read.
 */
ze_result_t querySerialNumber(devInfo &d, std::string &serialNumber, bool *permissionDenied)
{
	zes_device_properties_t props{};
	props.stype = ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES;
	const auto result = d.dev->zesGetDevProps(d.zesDeviceHdl, &props);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Failed to get device properties: 0x{:X} ({})\n", result, l0_error_to_string(result));
		return result;
	}
	serialNumber = props.serialNumber;
	if (serialNumber != UNKNOWN_SERIAL) {
		return ZE_RESULT_SUCCESS;
	}

	auto amc = querySerialNumberFromAMC(d);
	if (amc.serial) {
		DBG("Successfully retrieved serial number from AMC: {}\n", amc.serial->c_str());
		serialNumber = std::move(*amc.serial);
		return ZE_RESULT_SUCCESS;
	}

	auto *pci = d.dev->getPCI();
	auto oem = pci != nullptr ? queryOemSerialNumber(pci->getMeiDevicePath())
							  : SerialLookup{std::nullopt, "no PCI information for the device"};
	if (oem.serial) {
		DBG("Successfully retrieved OEM serial number from IGSC: {}\n", oem.serial->c_str());
		serialNumber = std::move(*oem.serial);
		return ZE_RESULT_SUCCESS;
	}

	DBG("Serial number of {} is unknown. Sysman: none reported; AMC: {}; IGSC: {}\n",
		pci != nullptr ? pci->getBDFStr() : std::string("the device"), amc.failure, oem.failure);
	if (permissionDenied != nullptr) {
		*permissionDenied = amc.permissionDenied || oem.permissionDenied;
	}
	return ZE_RESULT_SUCCESS;
}
