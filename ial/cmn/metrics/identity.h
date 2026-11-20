/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Identity metrics: device name, index, UUID, serial, driver/firmware versions,
 * and the PCI identity fields that carry both IDENTITY and PCI group membership.
 */

#pragma once

#include "device.h"
#include "driver_util.h"
#include "metrics_registry.h"
#include "oem_serial.h"
#include "ze_api.h"
#include "zes_api.h"
#include <cstdint>
#include <firmware.h>
#include <os.h>
#include <pci.h>
#include <array>
#include <chrono>
#include <cstring>
#include "utility/compat/format.h"
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace metrics::identity {

/**
 * @brief Says what the reset reasons the driver reports call for.
 *
 * @param[in] reasons Reset reason flags from the device state.
 *
 * @return "None" when no reset is needed, "Reset to repair" when a repair is waiting on one,
 *         and "Reset" for any other reason, such as a wedged device.
 */
[[nodiscard]] inline std::string_view recoveryActionOf(zes_reset_reason_flags_t reasons) noexcept
{
	return xpum::detail::resetRecoveryActionOf(reasons);
}

/** Width of a BDF address rendered as "dddd:bb:dd.f" (see pci::getBDFStr). */
inline constexpr int BDF_DISPLAY_WIDTH = sizeof("0000:00:00.0") - 1;

inline std::span<const QueryMetric> getIdentityMetrics() noexcept
{
	static constexpr auto nameAliases = std::to_array<std::string_view>({"gpu_name"});
	static constexpr auto indexAliases = std::to_array<std::string_view>({"gpu_index"});
	static constexpr auto uuidAliases = std::to_array<std::string_view>({"gpu_uuid"});
	static constexpr auto serialAliases = std::to_array<std::string_view>({"gpu_serial"});
	static constexpr auto pciBusIdAliases = std::to_array<std::string_view>({"gpu_bus_id"});
	static constexpr auto metrics = std::to_array<QueryMetric>({
		{
			.name = "timestamp",
			.unit = "",
			.description = "The timestamp of when the query was made, in format 'YYYY/MM/DD HH:MM:SS.msec'.",
			.source = MetricSource::Live,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo & /*d*/, MetricValue &out, const MetricCache &) -> ze_result_t {
				out = xpum::compat::format("{:%Y/%m/%d %H:%M:%S}", std::chrono::floor<std::chrono::milliseconds>(
																	   std::chrono::system_clock::now()));
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "name",
			.aliases = nameAliases,
			.unit = "",
			.description = "The official product name of the GPU. This is an alphanumeric string.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				ze_device_properties_t props{};
				props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
				auto const r = d.dev->getDevProps(d.deviceHdl, &props);
				if (r == ZE_RESULT_SUCCESS) {
					out = props.name;
				}
				return r;
			},
		},
		{
			.name = "index",
			.aliases = indexAliases,
			.unit = "",
			.description = "Zero based index of the GPU. Can change at each boot.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				out = xpum::compat::format("{}", d.index);
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "uuid",
			.aliases = uuidAliases,
			.unit = "",
			.description = "Globally unique immutable identifier of the GPU derived from the SoC UUID. Does not "
						   "correspond to any physical label on the board.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				ze_device_properties_t props{};
				props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
				auto const r = d.dev->getDevProps(d.deviceHdl, &props);
				if (r != ZE_RESULT_SUCCESS) {
					return r;
				}
				static_assert(ZE_MAX_DEVICE_UUID_SIZE == 16, "UUID formatting assumes 16 bytes");
				out = xpum::compat::format(
					"{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:"
					"02x}{:02x}{:02x}",
					props.uuid.id[15], props.uuid.id[14], props.uuid.id[13], props.uuid.id[12], props.uuid.id[11],
					props.uuid.id[10], props.uuid.id[9], props.uuid.id[8], props.uuid.id[7], props.uuid.id[6],
					props.uuid.id[5], props.uuid.id[4], props.uuid.id[3], props.uuid.id[2], props.uuid.id[1],
					props.uuid.id[0]);
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "serial",
			.aliases = serialAliases,
			.unit = "",
			.description =
				"The serial number physically printed on the board. A globally unique immutable alphanumeric value.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.readsFirmware = true,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &cache) -> ze_result_t {
				constexpr auto unknownRetryInterval = std::chrono::seconds{10};
				const auto now = std::chrono::steady_clock::now();
				if (!cache.serialNumber || (*cache.serialNumber == UNKNOWN_SERIAL && now >= cache.serialRetryAt)) {
					std::string serial;
					auto const r = querySerialNumber(d, serial);
					if (r != ZE_RESULT_SUCCESS) {
						return r;
					}
					cache.serialRetryAt = now + unknownRetryInterval;
					cache.serialNumber = std::move(serial);
				}
				out = *cache.serialNumber;
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "driver_version",
			.unit = "",
			.description = "Level Zero user-mode driver release, as Major.Minor.Build (e.g. 1.3.36012).",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				std::string version;
				auto const r = d.dev->getDriverVersionString(version);
				if (r == ZE_RESULT_SUCCESS) {
					out = std::move(version);
				}
				return r;
			},
		},
		{
			.name = "kernel_driver_version",
			.unit = "",
			.description = "Release version (modinfo version) of the kernel-mode GPU driver, which only the "
						   "out-of-tree driver installed via DKMS declares (e.g. xeb_v7.1.4.31_260728.26). "
						   "The in-tree driver names no release, so the kernel version is reported for it "
						   "instead (e.g. 6.8.0-45 (in-tree)).",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				// The BDF selects the driver bound to this GPU: xe and i915 can both be
				// loaded, each driving different devices.
				std::string bdf;
				if (auto *p = d.dev->getPCI(); p != nullptr) {
					bdf = p->getBDFStr();
				}
				std::string version = GETKERNELDRIVERVERSION(bdf);
				if (version.empty()) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				out = std::move(version);
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "vbios_version",
			.unit = "",
			.description = "The version of the GFX firmware currently running on the GPU board.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.readsFirmware = true,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				auto *fw = d.dev->getFirmware();
				if (fw == nullptr) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				auto *p = d.dev->getPCI();
				if (p == nullptr) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				// The direct GSC read is one request; the fallback enumerates every firmware
				// component and costs over a second per device as root on some platforms.
				if (auto direct = p->getGfxFwVersion()) {
					out = std::move(*direct);
					return ZE_RESULT_SUCCESS;
				}
				std::array<char, 256> ver{};
				auto const r = fw->getFWversion(fwType::GFX, p->getBDFStr().c_str(), ver.data(),
												static_cast<uint32_t>(ver.size()));
				if (r == ZE_RESULT_SUCCESS) {
					out = std::string(ver.data(), strnlen(ver.data(), ver.size()));
				}
				return r;
			},
		},
		{
			.name = "pci.bus_id",
			.aliases = pciBusIdAliases,
			.unit = "",
			.description = "PCI bus address as 'domain:bus:device.function', in hex.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY | MetricGroup::PCI,
			.minWidth = BDF_DISPLAY_WIDTH,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				auto *p = d.dev->getPCI();
				if (p == nullptr) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				out = p->getBDFStr();
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "pci.device_id",
			.unit = "",
			.description = "PCI device id, in hex.",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY | MetricGroup::PCI,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				ze_device_properties_t props{};
				props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
				auto const r = d.dev->getDevProps(d.deviceHdl, &props);
				if (r == ZE_RESULT_SUCCESS) {
					out = xpum::compat::format("0x{:04X}", props.deviceId);
				}
				return r;
			},
		},
		{
			.name = "ip_version",
			.unit = "",
			.description = "Graphics IP version, in hex (ze_device_ip_version_ext_t): identifies the architecture "
						   "and stepping; newer devices have higher values",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY,
			.needsComputeRuntime = true,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				// Sysman's core properties do not fill the extension; only the compute runtime does.
				if (d.deviceHdl == nullptr) {
					return ZE_RESULT_ERROR_UNINITIALIZED;
				}
				ze_device_ip_version_ext_t ip{};
				ip.stype = ZE_STRUCTURE_TYPE_DEVICE_IP_VERSION_EXT;
				ze_device_properties_t props{};
				props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
				props.pNext = &ip;
				if (auto const r = d.dev->getDevProps(d.deviceHdl, &props); r != ZE_RESULT_SUCCESS) {
					return r;
				}
				// A runtime without the extension leaves the version at 0.
				if (ip.ipVersion == 0) {
					return ZE_RESULT_ERROR_NOT_AVAILABLE;
				}
				out = xpum::compat::format("0x{:08X}", ip.ipVersion);
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "vf.enabled",
			.unit = "",
			.description = "SR-IOV virtual functions enabled on the physical function",
			.source = MetricSource::Live,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				auto *v = d.dev->getVF();
				if (v == nullptr || d.zesDeviceHdl == nullptr) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				uint32_t count = 0;
				if (auto const r = v->countEnabledVFs(d.zesDeviceHdl, count); r != ZE_RESULT_SUCCESS) {
					return r;
				}
				out = xpum::compat::format("{}", count);
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "recovery_action",
			.unit = "",
			.description = "What the device needs to keep working: None, Reset, Reset to repair, or what a state that "
						   "is not normal needs, e.g. Firmware update and GPU reset",
			.source = MetricSource::Live,
			.groups = MetricGroup::IDENTITY,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				// A state that is not normal, e.g. survivability mode, needs its own action; otherwise the reset
				// reasons decide.
				zes_reset_reason_flags_t reasons = 0;
				auto const r = d.dev->getResetReasons(reasons);
				const auto action = xpum::detail::deviceRecoveryActionOf(
					d.dev->getDevState(), r == ZE_RESULT_SUCCESS ? std::optional{reasons} : std::nullopt);
				if (!action.has_value()) {
					return r;
				}
				out = std::string{*action};
				return ZE_RESULT_SUCCESS;
			},
		},
		{
			.name = "pci.sub_device_id",
			.unit = "",
			.description = "PCI subsystem device id, in hex (Linux only).",
			.source = MetricSource::Static,
			.groups = MetricGroup::IDENTITY | MetricGroup::PCI,
			.getter = [](devInfo &d, MetricValue &out, const MetricCache &) -> ze_result_t {
				auto *p = d.dev->getPCI();
				if (p == nullptr) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				const auto id = getPciSubsystemDeviceId(p->getBDFStr());
				if (!id) {
					return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
				}
				out = xpum::compat::format("0x{:04X}", *id);
				return ZE_RESULT_SUCCESS;
			},
		},
	});
	return metrics;
}

} // namespace metrics::identity
