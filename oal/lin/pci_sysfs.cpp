/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "pci_sysfs.h"
#include "bdf.h"
#include "pci_address.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <fnmatch.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace {

/// A "0x"-prefixed hexadecimal sysfs attribute, the way the kernel prints PCI IDs and classes.
[[nodiscard]] std::optional<uint32_t> readHexAttribute(const std::filesystem::path &path)
{
	std::ifstream file(path);
	std::string line;
	if (!std::getline(file, line)) {
		return std::nullopt;
	}
	constexpr std::string_view hexPrefix = "0x";
	std::string_view digits = line;
	if (!digits.starts_with(hexPrefix)) {
		return std::nullopt;
	}
	digits.remove_prefix(hexPrefix.size());
	const char *const last = std::to_address(digits.end());
	uint32_t value = 0;
	const auto [end, ec] = std::from_chars(digits.data(), last, value, 16);
	if (ec != std::errc{} || end != last) {
		return std::nullopt;
	}
	return value;
}

} // namespace

std::optional<uint16_t> getPciSubsystemDeviceId(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	// The kernel prints this attribute as "0x%04x".
	const auto id = readHexAttribute(pciDevRoot / bdf / "subsystem_device");
	if (!id || *id > UINT16_MAX) {
		return std::nullopt;
	}
	return static_cast<uint16_t>(*id);
}

namespace {

// Kernel drivers for Intel GPUs. Other Intel devices of the same PCI class (the NPU's
// intel_vpu, for one) must not match, or a reset would unbind them.
constexpr std::array<std::string_view, 2> GPU_KERNEL_DRIVERS{"xe", "i915"};

[[nodiscard]] bool isGpuKernelDriver(std::string_view module)
{
	return std::ranges::find(GPU_KERNEL_DRIVERS, module) != GPU_KERNEL_DRIVERS.end();
}

/// /lib/modules/<release>/modules.alias of the running kernel, as depmod writes it.
[[nodiscard]] std::filesystem::path runningKernelModulesAlias()
{
	utsname host{};
	if (::uname(&host) != 0) {
		return {};
	}
	return std::filesystem::path{"/lib/modules"} / host.release / "modules.alias";
}

/// Whether an "alias <pattern> <module>" line of @p modulesAlias maps @p modalias to a GPU driver.
[[nodiscard]] bool claimedByGpuDriver(const std::string &modalias, const std::filesystem::path &modulesAlias)
{
	std::ifstream aliases(modulesAlias);
	for (std::string line; std::getline(aliases, line);) {
		std::istringstream fields(line);
		std::string keyword;
		std::string pattern;
		std::string module;
		if (fields >> keyword >> pattern >> module && keyword == "alias" && isGpuKernelDriver(module) &&
			::fnmatch(pattern.c_str(), modalias.c_str(), 0) == 0) {
			return true;
		}
	}
	return false;
}

} // namespace

bool isIntelGpu(std::string_view bdf, const std::filesystem::path &pciDevRoot,
				const std::filesystem::path &modulesAlias)
{
	constexpr uint32_t intelVendor = 0x8086;
	constexpr uint32_t displayBaseClass = 0x03; // PCI base class "display controller"
	if (!isValidBdf(bdf)) {
		return false;
	}
	const std::filesystem::path device = pciDevRoot / bdf;
	if (readHexAttribute(device / "vendor") != intelVendor) {
		return false;
	}
	if (const auto classCode = readHexAttribute(device / "class");
		classCode && (*classCode >> 16) == displayBaseClass) {
		return true;
	}
	std::error_code ec;
	if (const auto bound = std::filesystem::read_symlink(device / "driver", ec);
		!ec && isGpuKernelDriver(bound.filename().string())) {
		return true;
	}
	std::string modalias;
	std::getline(std::ifstream(device / "modalias"), modalias);
	return !modalias.empty() &&
		   claimedByGpuDriver(modalias, modulesAlias.empty() ? runningKernelModulesAlias() : modulesAlias);
}

namespace {

// PCI configuration space layout (PCI Local Bus 3.0, PCIe Base 6.0 section 7.5.3).
constexpr std::size_t CFG_STATUS = 0x06;
constexpr std::uint16_t CFG_STATUS_CAP_LIST = 0x0010;
constexpr std::size_t CFG_CAP_POINTER = 0x34;
constexpr std::size_t CFG_FIRST_CAP = 0x40; // capabilities live after the standard header
constexpr std::uint8_t CAP_ID_PCIE = 0x10;
constexpr std::uint8_t PCIE_TYPE_RC_INTEGRATED_ENDPOINT = 0x9;
constexpr std::size_t CFG_LEGACY_SIZE = 256; // the capability list never leaves the first 256 bytes

} // namespace

std::optional<std::uint8_t> pcieDeviceType(std::span<const std::uint8_t> config) noexcept
{
	const auto word = [config](std::size_t offset) {
		return static_cast<std::uint16_t>(config[offset] | (config[offset + 1] << 8));
	};
	if (config.size() < CFG_FIRST_CAP || (word(CFG_STATUS) & CFG_STATUS_CAP_LIST) == 0) {
		return std::nullopt;
	}
	// Each capability is at least 4 bytes after the header, so a list longer than this loops.
	constexpr std::size_t maxCapabilities = (CFG_LEGACY_SIZE - CFG_FIRST_CAP) / 4;
	std::size_t offset = config[CFG_CAP_POINTER] & 0xFCU;
	for (std::size_t hop = 0; hop < maxCapabilities && offset >= CFG_FIRST_CAP && offset + 3 < config.size(); ++hop) {
		if (config[offset] == CAP_ID_PCIE) {
			return static_cast<std::uint8_t>((word(offset + 2) >> 4) & 0xFU);
		}
		offset = config[offset + 1] & 0xFCU;
	}
	return std::nullopt;
}

bool isRootComplexIntegrated(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return false;
	}
	// The PCIe capability names the device type. Reading past the first 64 bytes of config
	// space needs CAP_SYS_ADMIN, so an unprivileged caller falls back to the topology below.
	std::array<std::uint8_t, CFG_LEGACY_SIZE> config{};
	std::ifstream file(pciDevRoot / bdf / "config", std::ios::binary);
	file.read(reinterpret_cast<char *>(config.data()),
			  config.size()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): byte buffer
	const auto length = static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0));
	if (const auto type = pcieDeviceType(std::span{config}.first(length))) {
		return *type == PCIE_TYPE_RC_INTEGRATED_ENDPOINT;
	}
	// Without it: an integrated endpoint sits directly under its host bridge (pciDDDD:BB),
	// a discrete one behind a root port.
	std::error_code ec;
	const std::filesystem::path real = std::filesystem::canonical(pciDevRoot / bdf, ec);
	return !ec && real.parent_path().filename().string().starts_with("pci");
}

namespace {

/// Writes @p value to a sysfs attribute; a store reports its failure from write(), which std::ofstream would hide.
[[nodiscard]] std::error_code writeAttribute(const std::filesystem::path &attribute, std::string_view value)
{
	int fd = -1;
	do {
		fd = ::open(attribute.c_str(), O_WRONLY | O_CLOEXEC);
	} while (fd < 0 && errno == EINTR);
	if (fd < 0) {
		return {errno, std::generic_category()};
	}
	ssize_t written = -1;
	do {
		written = ::write(fd, value.data(), value.size());
	} while (written < 0 && errno == EINTR);
	const int writeErrno = errno;
	::close(fd);
	if (written < 0) {
		return {writeErrno, std::generic_category()};
	}
	// A sysfs store takes the whole value in one write; a short count did not apply it.
	if (static_cast<std::size_t>(written) != value.size()) {
		return std::make_error_code(std::errc::io_error);
	}
	return {};
}

} // namespace

std::error_code resetPciFunction(std::string_view bdf, const std::filesystem::path &pciBusRoot)
{
	if (!isValidBdf(bdf)) {
		return std::make_error_code(std::errc::invalid_argument);
	}
	const std::filesystem::path device = pciBusRoot / "devices" / bdf;
	std::error_code ec;
	if (!std::filesystem::exists(device / "reset", ec)) {
		return std::make_error_code(std::errc::not_supported);
	}

	// The driver must let go of the device and probe it again: a reset under a bound
	// driver leaves its software state, such as xe's wedged flag, in place.
	const std::filesystem::path bound = std::filesystem::read_symlink(device / "driver", ec);
	const std::filesystem::path driver = ec ? std::filesystem::path{} : pciBusRoot / "drivers" / bound.filename();
	if (!driver.empty()) {
		if (const auto unbound = writeAttribute(driver / "unbind", bdf)) {
			return unbound;
		}
	}
	const std::error_code reset = writeAttribute(device / "reset", "1");
	if (!driver.empty()) {
		// Rebind even after a failed reset, so the device is not left without its driver.
		if (const auto rebound = writeAttribute(driver / "bind", bdf); rebound && !reset) {
			return rebound;
		}
	}
	return reset;
}

namespace {

/// Whether the device directory has a DRM render node (drm/renderD<N>), the device file
/// the compute runtime opens a GPU through.
[[nodiscard]] bool hasRenderNode(const std::filesystem::path &device)
{
	std::error_code ec;
	std::filesystem::directory_iterator it(device / "drm", ec);
	for (; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
		if (it->path().filename().string().starts_with("renderD")) {
			return true;
		}
	}
	return false;
}

enum class LevelZeroGpu : std::uint8_t
{
	Healthy,
	Survivability,
};

/// Whether Level Zero reports the device, from its driver link and sysfs attributes alone: none
/// of them reads config space, which resumes a suspended device and can block on a stuck one.
[[nodiscard]] std::optional<LevelZeroGpu> levelZeroGpuKind(const std::filesystem::path &device)
{
	std::error_code linkEc;
	const std::string driver = std::filesystem::read_symlink(device / "driver", linkEc).filename().string();
	if (linkEc) {
		return std::nullopt; // no driver bound: neither Level Zero nor sysman can reach it
	}
	std::error_code attrEc;
	if (std::filesystem::exists(device / "survivability_mode", attrEc)) {
		return driver == "xe" ? std::optional{LevelZeroGpu::Survivability} : std::nullopt;
	}
	return isGpuKernelDriver(driver) && hasRenderNode(device) ? std::optional{LevelZeroGpu::Healthy} : std::nullopt;
}

} // namespace

std::vector<std::string> listLevelZeroGpus(const std::filesystem::path &pciDevRoot)
{
	struct Gpu
	{
		bool survivability;
		bool integrated;
		PciAddress address;
		std::string bdf;
	};
	std::vector<Gpu> gpus;

	std::error_code ec;
	std::filesystem::directory_iterator it(pciDevRoot, ec);
	for (; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
		std::string bdf = it->path().filename().string();
		// Parsing the name also keeps anything but a device directory out of the paths below.
		const std::optional<PciAddress> address = PciAddress::parse(bdf);
		if (!address) {
			continue;
		}
		if (const auto kind = levelZeroGpuKind(it->path())) {
			const bool integrated = isRootComplexIntegrated(bdf, pciDevRoot);
			gpus.push_back({*kind == LevelZeroGpu::Survivability, integrated, *address, std::move(bdf)});
		}
	}

	// Discrete GPUs first, then integrated ones, then survivability ones, each group in PCI address
	// order: the Level Zero loader returns discrete GPUs before integrated ones, and xpu-smi
	// numbers survivability devices after all the others.
	std::ranges::sort(gpus, [](const Gpu &a, const Gpu &b) {
		return std::tie(a.survivability, a.integrated, a.address) < std::tie(b.survivability, b.integrated, b.address);
	});
	std::vector<std::string> bdfs;
	bdfs.reserve(gpus.size());
	for (Gpu &gpu : gpus) {
		bdfs.push_back(std::move(gpu.bdf));
	}
	return bdfs;
}

std::size_t countLevelZeroGpus(const std::filesystem::path &pciDevRoot)
{
	std::size_t count = 0;
	std::error_code ec;
	std::filesystem::directory_iterator it(pciDevRoot, ec);
	for (; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
		if (PciAddress::parse(it->path().filename().string()) && levelZeroGpuKind(it->path())) {
			++count;
		}
	}
	return count;
}

std::optional<PciClassCode> getPciClassCode(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	std::ifstream file(pciDevRoot / bdf / "class");
	std::string line;
	if (!std::getline(file, line)) {
		return std::nullopt;
	}
	constexpr std::string_view hexPrefix = "0x";
	std::string_view digits = line;
	if (!digits.starts_with(hexPrefix)) {
		return std::nullopt;
	}
	digits.remove_prefix(hexPrefix.size());
	return parsePciClassCode(digits);
}

std::optional<PciClassCode> getPciClassCode(std::string_view bdf)
{
	return getPciClassCode(bdf, "/sys/bus/pci/devices");
}

std::optional<bool> isPciVirtualFunction(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	const std::filesystem::path device = pciDevRoot / bdf;
	std::error_code ec;
	if (!std::filesystem::exists(device, ec)) {
		return std::nullopt;
	}
	if (std::filesystem::symlink_status(device / "physfn", ec).type() == std::filesystem::file_type::symlink) {
		return true;
	}
	// A VF passed through to a guest has no physfn link, so only an SR-IOV capable function is known physical.
	if (std::filesystem::exists(device / "sriov_totalvfs", ec)) {
		return false;
	}
	return std::nullopt;
}

std::optional<bool> isPciVirtualFunction(std::string_view bdf)
{
	return isPciVirtualFunction(bdf, "/sys/bus/pci/devices");
}

std::vector<PciVirtualFunction> listPciVirtualFunctions(std::string_view pfBdf, const std::filesystem::path &pciDevRoot)
{
	std::vector<PciVirtualFunction> vfs;
	if (!isValidBdf(pfBdf)) {
		return vfs;
	}
	const std::filesystem::path pf = pciDevRoot / pfBdf;
	// A VF removed on its own leaves a gap in the virtfn<N> links, so list what exists and sort by N.
	std::error_code ec;
	for (const auto &entry : std::filesystem::directory_iterator(pf, ec)) {
		const std::string name = entry.path().filename().string();
		constexpr std::string_view prefix = "virtfn";
		if (!name.starts_with(prefix) || name.size() == prefix.size()) {
			continue;
		}
		uint32_t index = 0;
		const char *first = name.data() + prefix.size();
		const char *last = name.data() + name.size();
		if (auto [ptr, err] = std::from_chars(first, last, index); err != std::errc{} || ptr != last) {
			continue;
		}
		std::error_code linkEc;
		std::string bdf = std::filesystem::read_symlink(entry.path(), linkEc).filename().string();
		if (linkEc || !isValidBdf(bdf)) {
			continue;
		}
		const std::string driver =
			std::filesystem::read_symlink(pciDevRoot / bdf / "driver", linkEc).filename().string();
		vfs.push_back({.bdf = std::move(bdf), .vfNumber = index + 1, .driver = linkEc ? std::string{} : driver});
	}
	std::ranges::sort(vfs, {}, &PciVirtualFunction::vfNumber);
	return vfs;
}

std::vector<PciVirtualFunction> listPciVirtualFunctions(std::string_view pfBdf)
{
	return listPciVirtualFunctions(pfBdf, "/sys/bus/pci/devices");
}

namespace {

constexpr std::string_view LIVE_PCI_DEVICES = "/sys/bus/pci/devices";

/** First line of a sysfs attribute, or nothing when it cannot be read. */
[[nodiscard]] std::optional<std::string> readLine(const std::filesystem::path &path)
{
	std::ifstream file(path);
	std::string line;
	if (!std::getline(file, line)) {
		return std::nullopt;
	}
	return line;
}

/** The PCIe generation of a sysfs link speed such as "32.0 GT/s PCIe". */
[[nodiscard]] std::optional<int> generationOfSpeed(std::string_view speed) noexcept
{
	constexpr std::array<std::pair<std::string_view, int>, 7> speeds{{
		{"2.5 GT/s", 1},
		{"5.0 GT/s", 2},
		{"8.0 GT/s", 3},
		{"16.0 GT/s", 4},
		{"32.0 GT/s", 5},
		{"64.0 GT/s", 6},
		{"128.0 GT/s", 7},
	}};
	for (const auto &[text, generation] : speeds) {
		if (speed.starts_with(text)) {
			return generation;
		}
	}
	return std::nullopt;
}

[[nodiscard]] std::optional<int> parseInt(std::string_view text) noexcept
{
	int value = 0;
	const char *const last = text.data() + text.size();
	const auto [end, ec] = std::from_chars(text.data(), last, value);
	if (ec != std::errc{} || end != last) {
		return std::nullopt;
	}
	return value;
}

} // namespace

PcieLinkMax getRootPortMaxLink(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return {};
	}
	std::error_code ec;
	auto port = std::filesystem::canonical(pciDevRoot / bdf, ec);
	if (ec) {
		return {};
	}
	// Up the device tree: the root port is the last PCI function before the host bridge's
	// "pciDDDD:BB" directory.
	for (auto parent = port.parent_path(); isValidBdf(parent.filename().string()); parent = parent.parent_path()) {
		port = parent;
	}
	if (port.filename() == bdf) {
		return {}; // The function is itself on the root bus, with no port above it.
	}
	PcieLinkMax link;
	if (const auto speed = readLine(port / "max_link_speed")) {
		link.generation = generationOfSpeed(*speed);
	}
	if (const auto width = readLine(port / "max_link_width")) {
		link.width = parseInt(*width);
	}
	return link;
}

PcieLinkMax getRootPortMaxLink(std::string_view bdf) { return getRootPortMaxLink(bdf, LIVE_PCI_DEVICES); }

std::optional<PcieAtomicOps> getPcieAtomicOps(std::string_view bdf, const std::filesystem::path &pciDevRoot)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	// Without CAP_SYS_ADMIN the kernel returns only the first 64 bytes, where no PCI Express
	// capability can be.
	constexpr std::size_t configSize = 256;
	std::array<unsigned char, configSize> config{};
	std::ifstream file(pciDevRoot / bdf / "config", std::ios::binary);
	file.read(reinterpret_cast<char *>(config.data()), configSize); // NOLINT: byte buffer for read()
	if (file.gcount() != static_cast<std::streamsize>(configSize)) {
		return std::nullopt;
	}
	const auto byteAt = [&config](std::size_t at) -> uint32_t { return config.at(at); };
	const auto dwordAt = [&byteAt](std::size_t at) -> uint32_t {
		return byteAt(at) | byteAt(at + 1) << 8 | byteAt(at + 2) << 16 | byteAt(at + 3) << 24;
	};
	constexpr std::size_t statusRegister = 0x06;
	constexpr uint32_t capabilitiesListBit = 0x10;
	constexpr std::size_t capabilitiesPointer = 0x34;
	constexpr uint32_t pciExpressCapabilityId = 0x10;
	constexpr std::size_t deviceCapabilities2 = 0x24;
	constexpr std::size_t deviceControl2 = 0x28;
	constexpr int maxCapabilities = 48; // a loop in a corrupt list cannot run forever
	if ((byteAt(statusRegister) & capabilitiesListBit) == 0) {
		return std::nullopt;
	}
	std::size_t at = byteAt(capabilitiesPointer) & ~0x3U;
	for (int i = 0; i < maxCapabilities && at >= 0x40 && at + deviceControl2 + 4 <= configSize; ++i) {
		if (byteAt(at) == pciExpressCapabilityId) {
			const uint32_t caps2 = dwordAt(at + deviceCapabilities2);
			const uint32_t control2 = dwordAt(at + deviceControl2);
			return PcieAtomicOps{.completer32 = (caps2 & (1U << 7)) != 0,
								 .completer64 = (caps2 & (1U << 8)) != 0,
								 .completer128Cas = (caps2 & (1U << 9)) != 0,
								 .requesterEnabled = (control2 & (1U << 6)) != 0};
		}
		at = byteAt(at + 1) & ~0x3U;
	}
	return std::nullopt;
}

std::optional<PcieAtomicOps> getPcieAtomicOps(std::string_view bdf) { return getPcieAtomicOps(bdf, LIVE_PCI_DEVICES); }

namespace {

constexpr uint32_t PCI_TO_PCI_BRIDGE_CLASS = 0x0604;	   // PCI class "bridge device", subclass "PCI-to-PCI"
constexpr uint32_t SEMI_TRANSPARENT_BRIDGE_CLASS = 0x0609; // PCI class "bridge device", subclass "semi-transparent"
constexpr uint32_t DISPLAY_BASE_CLASS = 0x03;			   // PCI base class "display controller"
constexpr uint32_t ACCELERATOR_BASE_CLASS = 0x12;		   // PCI base class "processing accelerator"

/**
 * @brief Whether a function of the sysfs device tree is a PCI-to-PCI bridge, such as a root or switch port
 *
 * Other functions of the bridge class, a non-transparent bridge endpoint for one, have no bus
 * below them and are devices like any other.
 *
 * @param [in] function The function's directory
 * @return true when its PCI class and subclass are PCI-to-PCI or semi-transparent PCI-to-PCI bridge;
 *         false otherwise, including when the class cannot be read
 */
[[nodiscard]] bool isBridge(const std::filesystem::path &function)
{
	const auto classCode = readHexAttribute(function / "class");
	if (!classCode) {
		return false;
	}
	const uint32_t classAndSubclass = *classCode >> 8;
	return classAndSubclass == PCI_TO_PCI_BRIDGE_CLASS || classAndSubclass == SEMI_TRANSPARENT_BRIDGE_CLASS;
}

/**
 * @brief The functions below a directory of the sysfs device tree that are not bridges, walking through bridges
 *
 * Only real directories named by a canonical BDF are functions. Port service devices such as
 * "0000:00:06.0:pcie001", MEI client devices and links such as driver are not.
 *
 * @param [in] top The directory to walk, a root port's for a slot
 * @return The directories of the functions found
 */
[[nodiscard]] std::vector<std::filesystem::path> functionsBelow(const std::filesystem::path &top)
{
	std::vector<std::filesystem::path> functions;
	std::vector<std::filesystem::path> pending{top};
	while (!pending.empty()) {
		const std::filesystem::path dir = std::move(pending.back());
		pending.pop_back();
		std::error_code ec;
		for (std::filesystem::directory_iterator it(dir, ec); !ec && it != std::filesystem::directory_iterator{};
			 it.increment(ec)) {
			std::error_code typeEc;
			if (!isValidBdf(it->path().filename().string()) ||
				!std::filesystem::is_directory(it->symlink_status(typeEc))) {
				continue;
			}
			if (isBridge(it->path())) {
				pending.push_back(it->path());
			} else {
				functions.push_back(it->path());
			}
		}
	}
	return functions;
}

/**
 * @brief The PCIe switch built into a GPU: the upstream port of the downstream port the GPU hangs off
 *
 * Intel discrete GPUs carry a switch of their own. Its downstream ports lead to the GPU and to the
 * card's other functions, such as an HD audio or a security controller, which can also sit on the
 * switch's internal bus. Level Zero Sysman takes the same directory, two levels above the GPU, as the card.
 *
 * @param [in] gpu    The GPU's canonical directory in the sysfs device tree
 * @param [in] vendor The GPU's PCI vendor ID
 * @return The upstream port's directory; empty when there is no switch between the GPU and its root
 *         port, or when a port of it is not @p vendor's or its vendor cannot be read
 */
[[nodiscard]] std::filesystem::path builtInSwitch(const std::filesystem::path &gpu, uint32_t vendor)
{
	const std::filesystem::path downstream = gpu.parent_path();
	const std::filesystem::path upstream = downstream.parent_path();
	// The upstream port needs a port above it: below a root port, or a bridge right below one, a GPU
	// has no switch of its own.
	const bool isSwitch = isValidBdf(downstream.filename().string()) && isValidBdf(upstream.filename().string()) &&
						  isValidBdf(upstream.parent_path().filename().string()) &&
						  readHexAttribute(downstream / "vendor") == vendor &&
						  readHexAttribute(upstream / "vendor") == vendor;
	return isSwitch ? upstream : std::filesystem::path{};
}

/**
 * @brief Whether a PCI function is part of a GPU card, so a cold reset of the card is meant to reset it
 *
 * @param [in] function   The function's directory in the sysfs device tree
 * @param [in] cardSwitch The switch built into the GPU (see builtInSwitch()); empty when the GPU has none
 * @param [in] vendor     The GPU's PCI vendor ID
 * @retval true   the function sits below @p cardSwitch, has @p vendor, is not a virtual function, and is
 *                neither display nor processing accelerator class, so it is not a GPU
 * @retval false  otherwise, including when an attribute or link cannot be read
 */
[[nodiscard]] bool isCardFunction(const std::filesystem::path &function, const std::filesystem::path &cardSwitch,
								  uint32_t vendor)
{
	if (cardSwitch.empty() || !function.native().starts_with(cardSwitch.native() + '/')) {
		return false;
	}
	if (readHexAttribute(function / "vendor") != vendor) {
		return false;
	}
	// A virtual function can be assigned to a virtual machine. A physfn link that cannot be looked up
	// counts as present.
	std::error_code ec;
	if (std::filesystem::symlink_status(function / "physfn", ec).type() != std::filesystem::file_type::not_found) {
		return false;
	}
	const auto classCode = readHexAttribute(function / "class");
	if (!classCode) {
		return false;
	}
	const uint32_t baseClass = *classCode >> 16;
	return baseClass != DISPLAY_BASE_CLASS && baseClass != ACCELERATOR_BASE_CLASS;
}

} // namespace

SlotPeers listSlotPeers(std::string_view gpuBdf, const std::filesystem::path &pciDevRoot)
{
	SlotPeers peers;
	if (!isValidBdf(gpuBdf)) {
		return peers;
	}
	std::error_code ec;
	const std::filesystem::path gpu = std::filesystem::canonical(pciDevRoot / gpuBdf, ec);
	if (ec) {
		return peers;
	}
	// Up the device tree: the root port is the last PCI function before the host bridge's
	// "pciDDDD:BB" directory.
	std::filesystem::path rootPort = gpu;
	for (auto parent = gpu.parent_path(); isValidBdf(parent.filename().string()); parent = parent.parent_path()) {
		rootPort = parent;
	}
	if (rootPort == gpu) {
		return peers; // On the root bus, with no port above it.
	}
	const std::optional<uint32_t> vendor = readHexAttribute(gpu / "vendor");
	const std::filesystem::path cardSwitch = vendor ? builtInSwitch(gpu, *vendor) : std::filesystem::path{};
	for (const std::filesystem::path &function : functionsBelow(rootPort)) {
		std::string bdf = function.filename().string();
		if (bdf == gpuBdf) {
			continue;
		}
		if (vendor && isCardFunction(function, cardSwitch, *vendor)) {
			peers.sameCard.push_back(std::move(bdf));
		} else {
			peers.others.push_back(std::move(bdf));
		}
	}
	std::ranges::sort(peers.others);
	std::ranges::sort(peers.sameCard);
	return peers;
}
