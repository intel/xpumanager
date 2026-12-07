/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Unit tests for getPciSubsystemDeviceId(), isIntelGpu(), isRootComplexIntegrated(),
 * resetPciFunction(), getPciClassCode(), listLevelZeroGpus() and listSlotPeers(). Each test builds a fake sysfs PCI
 * device tree under a scratch directory, so no GPU is required.
 */

// Empty in clang-tidy passes run without -Dwith_tests, where doctest is not on the include path.
#if __has_include(<doctest/doctest.h>)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "pci_sysfs.h"

#include "bdf.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr const char *BDF = "0000:03:00.0";

/**
 * @brief A fake /sys/bus/pci/devices tree that is removed when the test case ends
 */
class FakePciDevices
{
public:
	fs::path root;

	/**
	 * @brief Creates an empty device directory unique to this test case
	 *
	 * @param [in] tag Test-specific name component, so test cases never share a tree
	 */
	explicit FakePciDevices(const std::string &tag)
		: root(fs::temp_directory_path() / ("xpum_pci_sysfs_" + tag + "_" + std::to_string(::getpid())))
	{
		std::error_code ec;
		fs::remove_all(root, ec);
		fs::create_directories(root);
	}
	/**
	 * @brief Removes the tree and everything the test case wrote into it
	 */
	~FakePciDevices()
	{
		std::error_code ec;
		fs::remove_all(root, ec);
	}
	FakePciDevices(const FakePciDevices &) = delete;
	FakePciDevices &operator=(const FakePciDevices &) = delete;
	FakePciDevices(FakePciDevices &&) = delete;
	FakePciDevices &operator=(FakePciDevices &&) = delete;

	/**
	 * @brief Writes <root>/<dir>/subsystem_device the way the kernel exposes it
	 *
	 * @param [in] dir      Device directory name, normally a BDF
	 * @param [in] contents Attribute contents, trailing newline included as sysfs writes it
	 */
	void setSubsystemDevice(const std::string &dir, const std::string &contents) const
	{
		setAttribute(dir, "subsystem_device", contents);
	}

	/**
	 * @brief Writes <root>/<dir>/<name>
	 *
	 * @param [in] dir      Device directory name, normally a BDF
	 * @param [in] name     Attribute name, e.g. "vendor"
	 * @param [in] contents Attribute contents, trailing newline included as sysfs writes it
	 */
	void setAttribute(const std::string &dir, const std::string &name, const std::string &contents) const
	{
		fs::create_directories(root / dir);
		std::ofstream(root / dir / name) << contents;
	}

	/**
	 * @brief Writes <root>/<dir>/class the way the kernel exposes it
	 *
	 * @param [in] dir      Device directory name, normally a BDF
	 * @param [in] contents Attribute contents, trailing newline included as sysfs writes it
	 */
	void setClass(const std::string &dir, const std::string &contents) const
	{
		fs::create_directories(root / dir);
		std::ofstream(root / dir / "class") << contents;
	}
};

} // namespace

TEST_CASE("getPciSubsystemDeviceId: reads the ID the kernel prints")
{
	const FakePciDevices sysfs("valid");
	sysfs.setSubsystemDevice(BDF, "0x1115\n");
	CHECK(getPciSubsystemDeviceId(BDF, sysfs.root) == uint16_t{0x1115});
}

TEST_CASE("getPciSubsystemDeviceId: accepts both ends of the 16-bit range")
{
	const FakePciDevices sysfs("range");
	sysfs.setSubsystemDevice(BDF, "0xffff\n");
	CHECK(getPciSubsystemDeviceId(BDF, sysfs.root) == uint16_t{0xFFFF});
	sysfs.setSubsystemDevice(BDF, "0x0000\n");
	CHECK(getPciSubsystemDeviceId(BDF, sysfs.root) == uint16_t{0});
}

TEST_CASE("getPciSubsystemDeviceId: nullopt when the device or its attribute is missing")
{
	const FakePciDevices sysfs("missing");
	CHECK_FALSE(getPciSubsystemDeviceId(BDF, sysfs.root).has_value());
	fs::create_directories(sysfs.root / BDF);
	CHECK_FALSE(getPciSubsystemDeviceId(BDF, sysfs.root).has_value());
}

TEST_CASE("getPciSubsystemDeviceId: nullopt for malformed or out-of-range contents")
{
	const FakePciDevices sysfs("malformed");
	for (const char *contents : {"", "\n", "1115\n", "0X1115\n", "0x\n", "0xzzzz\n", "0x1115 \n", "0x10000\n"}) {
		CAPTURE(contents);
		sysfs.setSubsystemDevice(BDF, contents);
		CHECK_FALSE(getPciSubsystemDeviceId(BDF, sysfs.root).has_value());
	}
}

TEST_CASE("getPciSubsystemDeviceId: a malformed BDF cannot reach files outside its device directory")
{
	const FakePciDevices sysfs("escape");
	// Valid attributes that an unchecked BDF could reach: one in the root itself, one under a non-canonical name.
	sysfs.setSubsystemDevice("", "0x1115\n");
	sysfs.setSubsystemDevice("03:00.0", "0x1115\n");
	for (const char *bdf : {"", "..", "03:00.0", "03:00.0/.."}) {
		CAPTURE(bdf);
		CHECK_FALSE(getPciSubsystemDeviceId(bdf, sysfs.root).has_value());
	}
}

namespace {

// The CRI card, the Arrow Lake NPU beside it, and their modalias, as on a CRI host.
constexpr const char *CRI_MODALIAS = "pci:v00008086d0000674Csv00008086sd00001000bc12sc00i00";
constexpr const char *NPU_BDF = "0000:00:0b.0";
constexpr const char *NPU_MODALIAS = "pci:v00008086d0000AD1Dsv00008086sd00007270bc12sc00i00";

/// A modules.alias with the CRI card claimed by xe and the NPU by intel_vpu, as depmod writes it.
[[nodiscard]] fs::path writeModulesAlias(const FakePciDevices &sysfs)
{
	const fs::path aliases = sysfs.root / "modules.alias";
	std::ofstream(aliases) << "# Aliases extracted from modules themselves.\n"
						   << "alias pci:v00008086d0000AD1Dsv*sd*bc*sc*i* intel_vpu\n"
						   << "alias pci:v00008086d0000674Csv*sd*bc*sc*i* xe\n"
						   << "alias pci:v00008086d00007D67sv*sd*bc03sc*i* i915\n";
	return aliases;
}

/// An Intel device of PCI @p classCode, bound to @p driver unless it is empty.
void addIntelDevice(const FakePciDevices &sysfs, const std::string &bdf, const std::string &classCode,
					const std::string &modalias, const std::string &driver)
{
	sysfs.setAttribute(bdf, "vendor", "0x8086\n");
	sysfs.setAttribute(bdf, "class", classCode + "\n");
	sysfs.setAttribute(bdf, "modalias", modalias + "\n");
	if (!driver.empty()) {
		fs::create_directories(sysfs.root / "drivers" / driver);
		fs::create_directory_symlink(fs::path{"../drivers"} / driver, sysfs.root / bdf / "driver");
	}
}

} // namespace

TEST_CASE("isIntelGpu: a display-class Intel device is a GPU")
{
	const FakePciDevices sysfs("gpu");
	const fs::path aliases = writeModulesAlias(sysfs);
	sysfs.setAttribute(BDF, "vendor", "0x8086\n");
	sysfs.setAttribute(BDF, "class", "0x030000\n");
	CHECK(isIntelGpu(BDF, sysfs.root, aliases));
	sysfs.setAttribute(BDF, "class", "0x038000\n"); // display controller, "other" subclass
	CHECK(isIntelGpu(BDF, sysfs.root, aliases));
}

TEST_CASE("isIntelGpu: a processing accelerator is a GPU when xe or i915 is bound to it or claims it")
{
	const FakePciDevices sysfs("accelerator");
	const fs::path aliases = writeModulesAlias(sysfs);

	SUBCASE("bound to xe")
	{
		addIntelDevice(sysfs, BDF, "0x120000", CRI_MODALIAS, "xe");
		CHECK(isIntelGpu(BDF, sysfs.root, aliases));
	}
	SUBCASE("no driver bound, claimed by xe in modules.alias")
	{
		addIntelDevice(sysfs, BDF, "0x120000", CRI_MODALIAS, "");
		CHECK(isIntelGpu(BDF, sysfs.root, aliases));
	}
	SUBCASE("no driver bound and no modules.alias to match")
	{
		addIntelDevice(sysfs, BDF, "0x120000", CRI_MODALIAS, "");
		CHECK_FALSE(isIntelGpu(BDF, sysfs.root, sysfs.root / "no-such-modules.alias"));
	}
}

TEST_CASE("isIntelGpu: the NPU shares the accelerator class but is not a GPU")
{
	const FakePciDevices sysfs("npu");
	const fs::path aliases = writeModulesAlias(sysfs);
	addIntelDevice(sysfs, NPU_BDF, "0x120000", NPU_MODALIAS, "intel_vpu");
	CHECK_FALSE(isIntelGpu(NPU_BDF, sysfs.root, aliases));

	const FakePciDevices unbound("npu-unbound");
	addIntelDevice(unbound, NPU_BDF, "0x120000", NPU_MODALIAS, "");
	CHECK_FALSE(isIntelGpu(NPU_BDF, unbound.root, writeModulesAlias(unbound)));
}

TEST_CASE("isIntelGpu: another vendor, another class, or missing attributes")
{
	const FakePciDevices sysfs("notgpu");
	const fs::path aliases = writeModulesAlias(sysfs);
	CHECK_FALSE(isIntelGpu(BDF, sysfs.root, aliases));
	sysfs.setAttribute(BDF, "vendor", "0x8086\n");
	CHECK_FALSE(isIntelGpu(BDF, sysfs.root, aliases)); // no class, no modalias
	sysfs.setAttribute(BDF, "class", "0x020000\n");	   // network controller
	CHECK_FALSE(isIntelGpu(BDF, sysfs.root, aliases));
	// Another vendor's device is never an Intel GPU, whatever its class or alias.
	sysfs.setAttribute(BDF, "vendor", "0x10de\n");
	sysfs.setAttribute(BDF, "class", "0x030000\n");
	sysfs.setAttribute(BDF, "modalias", std::string{CRI_MODALIAS} + "\n");
	CHECK_FALSE(isIntelGpu(BDF, sysfs.root, aliases));
	CHECK_FALSE(isIntelGpu("../" + std::string{BDF}, sysfs.root, aliases));
}

namespace {

constexpr std::uint8_t PCIE_ENDPOINT = 0x0;
constexpr std::uint8_t PCIE_RC_INTEGRATED_ENDPOINT = 0x9;

/// A 256-byte config space whose capability list is a PM capability followed by a PCIe one of @p type.
[[nodiscard]] std::vector<std::uint8_t> configWithPcieType(std::uint8_t type)
{
	std::vector<std::uint8_t> config(256);
	config[0x06] = 0x10; // status: capability list present
	config[0x34] = 0x40; // capability pointer
	config[0x40] = 0x01; // PM capability ...
	config[0x41] = 0x70; // ... next at 0x70
	config[0x70] = 0x10; // PCI Express capability, last in the list
	config[0x72] = static_cast<std::uint8_t>(type << 4);
	return config;
}

/// Lays out <root>/devices/<parents...>/<bdf> with <root>/bus/<bdf> linking to it, as sysfs does.
void addDevice(const FakePciDevices &sysfs, const std::string &parents, const std::string &bdf,
			   const std::vector<std::uint8_t> &config)
{
	const fs::path real = sysfs.root / "devices" / parents / bdf;
	fs::create_directories(real);
	fs::create_directories(sysfs.root / "bus");
	fs::create_directory_symlink(fs::relative(real, sysfs.root / "bus"), sysfs.root / "bus" / bdf);
	std::ofstream(real / "config", std::ios::binary)
		.write(reinterpret_cast<const char *>(config.data()), static_cast<std::streamsize>(config.size()));
}

} // namespace

TEST_CASE("pcieDeviceType: reads the Device/Port Type from the PCI Express capability")
{
	CHECK(pcieDeviceType(configWithPcieType(PCIE_RC_INTEGRATED_ENDPOINT)) == PCIE_RC_INTEGRATED_ENDPOINT);
	CHECK(pcieDeviceType(configWithPcieType(PCIE_ENDPOINT)) == PCIE_ENDPOINT);
}

TEST_CASE("pcieDeviceType: nullopt when the capability cannot be found")
{
	auto config = configWithPcieType(PCIE_ENDPOINT);
	// What an unprivileged reader gets: the first 64 bytes only.
	CHECK_FALSE(pcieDeviceType(std::span{config}.first(64)).has_value());
	CHECK_FALSE(pcieDeviceType({}).has_value());

	auto noList = config;
	noList[0x06] = 0;
	CHECK_FALSE(pcieDeviceType(noList).has_value());

	auto looping = config;
	looping[0x41] = 0x40; // PM capability points at itself, PCIe never reached
	CHECK_FALSE(pcieDeviceType(looping).has_value());
}

TEST_CASE("isRootComplexIntegrated: the PCIe device type decides, wherever the device sits")
{
	const FakePciDevices sysfs("pcietype");
	addDevice(sysfs, "pci0000:00", "0000:00:02.0", configWithPcieType(PCIE_RC_INTEGRATED_ENDPOINT));
	// A discrete GPU a VM places directly on its root bus is still an endpoint.
	addDevice(sysfs, "pci0000:00", "0000:00:05.0", configWithPcieType(PCIE_ENDPOINT));
	addDevice(sysfs, "pci0000:00/0000:00:01.0", "0000:03:00.0", configWithPcieType(PCIE_ENDPOINT));
	const fs::path bus = sysfs.root / "bus";

	CHECK(isRootComplexIntegrated("0000:00:02.0", bus));
	CHECK_FALSE(isRootComplexIntegrated("0000:00:05.0", bus));
	CHECK_FALSE(isRootComplexIntegrated("0000:03:00.0", bus));
}

TEST_CASE("isRootComplexIntegrated: without config space access, topology decides")
{
	const FakePciDevices sysfs("topology");
	const std::vector<std::uint8_t> unprivileged = [] {
		auto config = configWithPcieType(PCIE_ENDPOINT);
		config.resize(64);
		return config;
	}();
	addDevice(sysfs, "pci0000:00", "0000:00:02.0", unprivileged);
	addDevice(sysfs, "pci0000:00/0000:00:01.0", "0000:03:00.0", unprivileged);
	const fs::path bus = sysfs.root / "bus";

	CHECK(isRootComplexIntegrated("0000:00:02.0", bus));
	CHECK_FALSE(isRootComplexIntegrated("0000:03:00.0", bus));
	CHECK_FALSE(isRootComplexIntegrated("0000:04:00.0", bus)); // not on the bus
	CHECK_FALSE(isRootComplexIntegrated("../0000:00:02.0", bus));
}

namespace {

/// The first line of @p path, or "" when it cannot be read.
[[nodiscard]] std::string firstLine(const fs::path &path)
{
	std::string line;
	std::getline(std::ifstream(path), line);
	return line;
}

} // namespace

TEST_CASE("resetPciFunction: unbinds the driver, resets the function, binds the driver again")
{
	const FakePciDevices sysfs("reset");
	const fs::path device = sysfs.root / "devices" / BDF;
	const fs::path driver = sysfs.root / "drivers" / "xe";
	fs::create_directories(device);
	fs::create_directories(driver);
	for (const char *attribute : {"unbind", "bind"}) {
		std::ofstream(driver / attribute) << "";
	}
	std::ofstream(device / "reset") << "";
	fs::create_directory_symlink("../../drivers/xe", device / "driver");

	CHECK_FALSE(resetPciFunction(BDF, sysfs.root));
	CHECK(firstLine(driver / "unbind") == BDF);
	CHECK(firstLine(device / "reset") == "1");
	CHECK(firstLine(driver / "bind") == BDF);
}

TEST_CASE("resetPciFunction: a device without a driver is only reset")
{
	const FakePciDevices sysfs("unbound");
	const fs::path device = sysfs.root / "devices" / BDF;
	fs::create_directories(device);
	std::ofstream(device / "reset") << "";
	CHECK_FALSE(resetPciFunction(BDF, sysfs.root));
	CHECK(firstLine(device / "reset") == "1");
}

TEST_CASE("resetPciFunction: a failed unbind leaves the device untouched")
{
	const FakePciDevices sysfs("unbindfail");
	const fs::path device = sysfs.root / "devices" / BDF;
	fs::create_directories(device);
	fs::create_directories(sysfs.root / "drivers" / "xe"); // no unbind attribute to write
	std::ofstream(device / "reset") << "";
	fs::create_directory_symlink("../../drivers/xe", device / "driver");
	CHECK(resetPciFunction(BDF, sysfs.root) == std::errc::no_such_file_or_directory);
	CHECK(firstLine(device / "reset").empty());
}

TEST_CASE("resetPciFunction: not supported without a reset attribute, invalid for a malformed BDF")
{
	const FakePciDevices sysfs("noreset");
	fs::create_directories(sysfs.root / "devices" / BDF);
	CHECK(resetPciFunction(BDF, sysfs.root) == std::errc::not_supported);
	for (const char *bdf : {"", "..", "03:00.0", "0000:03:00.0/.."}) {
		CAPTURE(bdf);
		CHECK(resetPciFunction(bdf, sysfs.root) == std::errc::invalid_argument);
	}
}

TEST_CASE("getPciClassCode: splits the class the kernel prints into its three bytes")
{
	const FakePciDevices devices("class_ok");
	devices.setClass(BDF, "0x120000\n");
	CHECK(getPciClassCode(BDF, devices.root) == PciClassCode{.baseClass = 0x12, .subClass = 0x00, .progIf = 0x00});
	devices.setClass(BDF, "0x038001\n");
	CHECK(getPciClassCode(BDF, devices.root) == PciClassCode{.baseClass = 0x03, .subClass = 0x80, .progIf = 0x01});
}

TEST_CASE("getPciClassCode: nullopt when the attribute is missing or malformed, or the BDF is")
{
	const FakePciDevices devices("class_bad");
	CHECK_FALSE(getPciClassCode(BDF, devices.root).has_value());
	for (const char *contents : {"030000\n", "0x0300\n", "0x03000000\n", "0xgg0000\n", "\n"}) {
		devices.setClass(BDF, contents);
		CHECK_MESSAGE(!getPciClassCode(BDF, devices.root).has_value(), contents);
	}
	devices.setClass(BDF, "0x030000\n");
	CHECK_FALSE(getPciClassCode("../" + std::string{BDF}, devices.root).has_value());
}

namespace {

/// A PF at BDF with VFs at 0000:03:00.1 (bound to vfio-pci) and 0000:03:01.0 (function 0, unbound), as SR-IOV
/// lays them out once a VF does not fit into the PF's device number.
void addSriovFunctions(const FakePciDevices &sysfs)
{
	fs::create_directories(sysfs.root / BDF);
	std::ofstream(sysfs.root / BDF / "sriov_totalvfs") << "24\n";
	fs::create_directories(sysfs.root / "drivers" / "vfio-pci");
	const std::array<const char *, 2> vfs{"0000:03:00.1", "0000:03:01.0"};
	for (std::size_t i = 0; i < vfs.size(); ++i) {
		fs::create_directories(sysfs.root / vfs[i]);
		fs::create_directory_symlink(fs::path{".."} / BDF, sysfs.root / vfs[i] / "physfn");
		fs::create_directory_symlink(fs::path{".."} / vfs[i], sysfs.root / BDF / ("virtfn" + std::to_string(i)));
	}
	fs::create_directory_symlink("../drivers/vfio-pci", sysfs.root / vfs[0] / "driver");
}

} // namespace

TEST_CASE("isPciVirtualFunction: a physfn link decides, not the function number")
{
	const FakePciDevices sysfs("sriov_isvf");
	addSriovFunctions(sysfs);
	CHECK(isPciVirtualFunction(BDF, sysfs.root) == false);
	CHECK(isPciVirtualFunction("0000:03:00.1", sysfs.root) == true);
	CHECK(isPciVirtualFunction("0000:03:01.0", sysfs.root) == true);
	CHECK_FALSE(isPciVirtualFunction("0000:04:00.0", sysfs.root).has_value());
	CHECK_FALSE(isPciVirtualFunction("../" + std::string{BDF}, sysfs.root).has_value());
	// A VF passed through to a guest has neither physfn nor sriov_totalvfs, so its type is unknown.
	fs::create_directories(sysfs.root / "0000:05:00.1");
	CHECK_FALSE(isPciVirtualFunction("0000:05:00.1", sysfs.root).has_value());
}

TEST_CASE("listPciVirtualFunctions: follows virtfn links in order, with each VF's bound driver")
{
	const FakePciDevices sysfs("sriov_list");
	addSriovFunctions(sysfs);
	const auto vfs = listPciVirtualFunctions(BDF, sysfs.root);
	REQUIRE(vfs.size() == 2);
	CHECK(vfs[0].bdf == "0000:03:00.1");
	CHECK(vfs[0].vfNumber == 1);
	CHECK(vfs[0].driver == "vfio-pci");
	CHECK(vfs[1].bdf == "0000:03:01.0");
	CHECK(vfs[1].vfNumber == 2);
	CHECK(vfs[1].driver.empty());
	CHECK(listPciVirtualFunctions("0000:03:00.1", sysfs.root).empty());
	CHECK(listPciVirtualFunctions("../" + std::string{BDF}, sysfs.root).empty());
}

TEST_CASE("listPciVirtualFunctions: a VF removed on its own does not hide the ones after it")
{
	const FakePciDevices sysfs("sriov_gap");
	addSriovFunctions(sysfs);
	fs::remove(sysfs.root / BDF / "virtfn0");
	const auto vfs = listPciVirtualFunctions(BDF, sysfs.root);
	REQUIRE(vfs.size() == 1);
	CHECK(vfs[0].bdf == "0000:03:01.0");
	CHECK(vfs[0].vfNumber == 2);
}

TEST_CASE("parsePciClassCode: six hex digits, base class first")
{
	CHECK(parsePciClassCode("030000") == PciClassCode{.baseClass = 0x03, .subClass = 0x00, .progIf = 0x00});
	CHECK(parsePciClassCode("FFFFFF") == PciClassCode{.baseClass = 0xFF, .subClass = 0xFF, .progIf = 0xFF});
	CHECK_FALSE(parsePciClassCode("0300").has_value());
	CHECK_FALSE(parsePciClassCode("03000z").has_value());
	CHECK_FALSE(parsePciClassCode("").has_value());
}

namespace {

/**
 * @brief Lays out the B580-like path pci0000:00/00:01.0 (root port)/01:00.0/02:01.0/<BDF> under
 *        <root>/devices, with <root>/bus/<function> links to each function as the kernel does
 *
 * @param [in] sysfs The scratch tree.
 * @return The bus directory to pass as pciDevRoot.
 */
fs::path layOutPath(const FakePciDevices &sysfs)
{
	const auto rootPort = sysfs.root / "devices" / "pci0000:00" / "0000:00:01.0";
	const auto device = rootPort / "0000:01:00.0" / "0000:02:01.0" / BDF;
	fs::create_directories(device);
	fs::create_directories(sysfs.root / "bus");
	for (auto dir = device; dir != rootPort.parent_path(); dir = dir.parent_path()) {
		fs::create_directory_symlink(dir, sysfs.root / "bus" / dir.filename());
	}
	std::ofstream(rootPort / "max_link_speed") << "32.0 GT/s PCIe\n";
	std::ofstream(rootPort / "max_link_width") << "16\n";
	std::ofstream(rootPort / "0000:01:00.0" / "max_link_speed") << "16.0 GT/s PCIe\n";
	return sysfs.root / "bus";
}

} // namespace

TEST_CASE("getRootPortMaxLink: reads the root port above any switch, as a generation")
{
	const FakePciDevices sysfs("root_port");
	const auto bus = layOutPath(sysfs);
	const auto link = getRootPortMaxLink(BDF, bus);
	CHECK(link.generation == 5);
	CHECK(link.width == 16);
	// The root port itself has none above it.
	const auto own = getRootPortMaxLink("0000:00:01.0", bus);
	CHECK_FALSE(own.generation.has_value());
	CHECK_FALSE(getRootPortMaxLink("../x", bus).generation.has_value());
}

TEST_CASE("getPcieAtomicOps: decodes Device Capabilities 2 and Control 2, nullopt on a short read")
{
	const FakePciDevices sysfs("atomic");
	const auto bus = layOutPath(sysfs);
	std::array<unsigned char, 256> config{};
	config[0x06] = 0x10; // capabilities list present
	config[0x34] = 0x40; // first capability
	config[0x40] = 0x01; // power management, next at 0x50
	config[0x41] = 0x50;
	config[0x50] = 0x10;			// PCI Express
	config[0x50 + 0x24 + 0] = 0x80; // DevCap2 bit 7: 32-bit completer
	config[0x50 + 0x24 + 1] = 0x01; // DevCap2 bit 8: 64-bit completer
	config[0x50 + 0x28 + 0] = 0x40; // DevCtl2 bit 6: requester enable
	std::ofstream(bus / BDF / "config", std::ios::binary)
		.write(reinterpret_cast<const char *>(config.data()), config.size()); // NOLINT: byte buffer
	const auto ops = getPcieAtomicOps(BDF, bus);
	REQUIRE(ops.has_value());
	CHECK(ops->completer32);
	CHECK(ops->completer64);
	CHECK_FALSE(ops->completer128Cas);
	CHECK(ops->requesterEnabled);

	// What an unprivileged read returns: only the first 64 bytes.
	std::ofstream(bus / BDF / "config", std::ios::binary | std::ios::trunc)
		.write(reinterpret_cast<const char *>(config.data()), 64); // NOLINT: byte buffer
	CHECK_FALSE(getPcieAtomicOps(BDF, bus).has_value());
}

namespace {

/**
 * @brief Lays out a GPU under @p sysfs the way listLevelZeroGpus() reads it
 *
 * @param [in] sysfs         Fake PCI device tree
 * @param [in] bdf           Device directory name
 * @param [in] driver        Name of the bound driver, or nullptr for an unbound device
 * @param [in] renderNode    Whether the device has a DRM render node (drm/renderD128)
 * @param [in] survivability Whether the device carries xe's survivability_mode attribute
 */
void addGpu(const FakePciDevices &sysfs, const std::string &bdf, const char *driver, bool renderNode,
			bool survivability = false)
{
	const fs::path device = sysfs.root / bdf;
	fs::create_directories(device);
	if (driver != nullptr) {
		fs::create_directory_symlink(fs::path("../../../bus/pci/drivers") / driver, device / "driver");
	}
	if (renderNode) {
		fs::create_directories(device / "drm" / "renderD128");
		fs::create_directories(device / "drm" / "card0");
	}
	if (survivability) {
		std::ofstream(device / "survivability_mode") << "Survivability mode type: Boot\n";
	}
}

} // namespace

TEST_CASE("listLevelZeroGpus: GPUs come out in PCI address order, not directory order")
{
	const FakePciDevices sysfs("l0order");
	for (const char *bdf : {"0000:4e:00.0", "0000:cd:00.0", "0000:18:00.0", "0000:ab:00.0", "0000:3c:00.0",
							"0000:9a:00.0", "0000:bc:00.0", "0000:2a:00.0"}) {
		addGpu(sysfs, bdf, "xe", true);
	}
	CHECK(listLevelZeroGpus(sysfs.root) == std::vector<std::string>{"0000:18:00.0", "0000:2a:00.0", "0000:3c:00.0",
																	"0000:4e:00.0", "0000:9a:00.0", "0000:ab:00.0",
																	"0000:bc:00.0", "0000:cd:00.0"});
}

TEST_CASE("listLevelZeroGpus: survivability GPUs follow the others, each group in PCI address order")
{
	const FakePciDevices sysfs("l0surv");
	addGpu(sysfs, "0000:9a:00.0", "xe", true);
	addGpu(sysfs, "0000:2a:00.0", "xe", false, true);
	addGpu(sysfs, "0000:18:00.0", "xe", true);
	addGpu(sysfs, "0000:05:00.0", "xe", true, true); // a render node does not make it healthy
	CHECK(listLevelZeroGpus(sysfs.root) ==
		  std::vector<std::string>{"0000:18:00.0", "0000:9a:00.0", "0000:05:00.0", "0000:2a:00.0"});
}

TEST_CASE("listLevelZeroGpus: only GPUs Level Zero can reach are listed")
{
	const FakePciDevices sysfs("l0filter");
	addGpu(sysfs, "0000:00:02.0", "i915", true);		  // i915 with a render node: listed
	addGpu(sysfs, "0000:03:00.0", "xe", true);			  // listed
	addGpu(sysfs, "0000:04:00.0", nullptr, false);		  // no driver bound
	addGpu(sysfs, "0000:05:00.0", "vfio-pci", false);	  // passed through to a VM
	addGpu(sysfs, "0000:06:00.0", "xe", false);			  // xe without a render node or survivability
	addGpu(sysfs, "0000:07:00.0", "i915", false, true);	  // survivability is an xe attribute
	addGpu(sysfs, "0000:08:00.0", "snd_hda_intel", true); // not a GPU driver
	fs::create_directories(sysfs.root / "not-a-bdf" / "drm" / "renderD129");
	CHECK(listLevelZeroGpus(sysfs.root) == std::vector<std::string>{"0000:00:02.0", "0000:03:00.0"});
}

TEST_CASE("listLevelZeroGpus: discrete GPUs come before integrated ones, as Level Zero returns them")
{
	// The order xpu-smi discovery showed on a machine with an iGPU and a dGPU with one VF:
	// the iGPU has the lowest address but comes last.
	const FakePciDevices sysfs("l0igpu");
	addDevice(sysfs, "pci0000:00", "0000:00:02.0", configWithPcieType(PCIE_RC_INTEGRATED_ENDPOINT));
	addDevice(sysfs, "pci0000:00/0000:00:01.0", "0000:03:00.0", configWithPcieType(PCIE_ENDPOINT));
	addDevice(sysfs, "pci0000:00/0000:00:01.0", "0000:03:00.1", configWithPcieType(PCIE_ENDPOINT));
	const fs::path bus = sysfs.root / "bus";
	for (const char *bdf : {"0000:00:02.0", "0000:03:00.0", "0000:03:00.1"}) {
		fs::create_directory_symlink("../../../bus/pci/drivers/xe", bus / bdf / "driver");
		fs::create_directories(bus / bdf / "drm" / "renderD128");
	}
	CHECK(listLevelZeroGpus(bus) == std::vector<std::string>{"0000:03:00.0", "0000:03:00.1", "0000:00:02.0"});

	// A survivability GPU still comes after the integrated one.
	addDevice(sysfs, "pci0000:00/0000:00:1c.0", "0000:01:00.0", configWithPcieType(PCIE_ENDPOINT));
	fs::create_directory_symlink("../../../bus/pci/drivers/xe", bus / "0000:01:00.0" / "driver");
	std::ofstream(bus / "0000:01:00.0" / "survivability_mode") << "Survivability mode type: Boot\n";
	CHECK(listLevelZeroGpus(bus) ==
		  std::vector<std::string>{"0000:03:00.0", "0000:03:00.1", "0000:00:02.0", "0000:01:00.0"});
}

TEST_CASE("listLevelZeroGpus: domains wider than four digits sort by value")
{
	const FakePciDevices sysfs("l0domain");
	addGpu(sysfs, "10000:01:00.0", "xe", true); // behind VMD
	addGpu(sysfs, "a000:01:00.0", "xe", true);
	addGpu(sysfs, "0000:ff:00.0", "xe", true);
	CHECK(listLevelZeroGpus(sysfs.root) == std::vector<std::string>{"0000:ff:00.0", "a000:01:00.0", "10000:01:00.0"});
}

TEST_CASE("listLevelZeroGpus: empty when the tree is missing or has no GPUs")
{
	const FakePciDevices sysfs("l0empty");
	CHECK(listLevelZeroGpus(sysfs.root).empty());
	CHECK(listLevelZeroGpus(sysfs.root / "missing").empty());
}

TEST_CASE("countLevelZeroGpus: counts what listLevelZeroGpus lists")
{
	const FakePciDevices sysfs("l0count");
	CHECK(countLevelZeroGpus(sysfs.root) == 0);
	CHECK(countLevelZeroGpus(sysfs.root / "missing") == 0);
	addGpu(sysfs, "0000:00:02.0", "i915", true);
	addGpu(sysfs, "0000:03:00.0", "xe", true);
	addGpu(sysfs, "0000:04:00.0", nullptr, false);
	addGpu(sysfs, "0000:05:00.0", "vfio-pci", false);
	addGpu(sysfs, "0000:06:00.0", "xe", false);
	addGpu(sysfs, "0000:07:00.0", "i915", false, true);
	addGpu(sysfs, "0000:2a:00.0", "xe", false, true);
	fs::create_directories(sysfs.root / "not-a-bdf" / "drm" / "renderD129");
	CHECK(countLevelZeroGpus(sysfs.root) == 3);
	CHECK(countLevelZeroGpus(sysfs.root) == listLevelZeroGpus(sysfs.root).size());
}

TEST_CASE("countLevelZeroGpus: never reads config space")
{
	// A FIFO without a writer blocks any read, as config space does on a device that does not
	// resume; the count must return without touching it.
	const FakePciDevices sysfs("l0countcfg");
	addGpu(sysfs, "0000:03:00.0", "xe", true);
	REQUIRE(::mkfifo((sysfs.root / "0000:03:00.0" / "config").c_str(), 0600) == 0);
	CHECK(countLevelZeroGpus(sysfs.root) == 1);
}

namespace {

constexpr const char *INTEL = "0x8086";
constexpr const char *PCI_BRIDGE = "0x060400";

/**
 * @brief One entry of a fake sysfs device tree
 */
struct FakeFunction
{
	std::string path;	   ///< Directory below <root>/devices, e.g. "pci0000:00/0000:00:01.0"
	std::string vendor;	   ///< Contents of the vendor attribute, e.g. "0x8086"; no attribute when empty
	std::string classCode; ///< Contents of the class attribute, e.g. "0x060400"; no attribute when empty
};

/**
 * @brief Lays out @p functions under <root>/devices, with <root>/bus/<bdf> linking to each function as the
 *        kernel does
 *
 * An entry not named by a BDF, such as a port service device, gets a directory but no link.
 *
 * @param [in] sysfs     The scratch tree
 * @param [in] functions The entries, each after its parent
 * @return The bus directory to pass as pciDevRoot
 */
fs::path layOutTree(const FakePciDevices &sysfs, const std::vector<FakeFunction> &functions)
{
	const fs::path bus = sysfs.root / "bus";
	fs::create_directories(bus);
	for (const FakeFunction &function : functions) {
		const fs::path real = sysfs.root / "devices" / function.path;
		fs::create_directories(real);
		if (!function.vendor.empty()) {
			std::ofstream(real / "vendor") << function.vendor << '\n';
		}
		if (!function.classCode.empty()) {
			std::ofstream(real / "class") << function.classCode << '\n';
		}
		if (const std::string name = real.filename().string(); isValidBdf(name)) {
			fs::create_directory_symlink(fs::relative(real, bus), bus / name);
		}
	}
	return bus;
}

} // namespace

TEST_CASE("listSlotPeers: every function below the root port but the GPU and the bridges is another device")
{
	// A GPU directly below its root port has no switch of its own, so no function is the card's.
	const FakePciDevices sysfs("slot_direct");
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
										   {"pci0000:00/0000:00:01.0/0000:00:01.0:pcie001", "", ""},
										   {"pci0000:00/0000:00:01.0/0000:01:00.0", INTEL, "0x030000"},
										   {"pci0000:00/0000:00:01.0/0000:01:00.1", INTEL, "0x040300"},
										   {"pci0000:00/0000:00:02.0", INTEL, "0x030000"},
									   });
	const SlotPeers peers = listSlotPeers("0000:01:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:01:00.1"});
	CHECK(peers.sameCard.empty());
}

TEST_CASE("listSlotPeers: below a switch of another vendor, every other function is another device")
{
	// A server's PCIe switch belongs to the platform, and a power cycle of the root port's slot resets all of it.
	const FakePciDevices sysfs("slot_server_switch");
	const std::string port = "pci0000:00/0000:00:01.0";
	const std::string server = port + "/0000:01:00.0";
	const auto bus = layOutTree(sysfs, {
										   {port, INTEL, PCI_BRIDGE},
										   {server, "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:00.0", "0x1000", "0x088000"},
										   {server + "/0000:02:01.0", "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:01.0/0000:03:00.0", INTEL, "0x030000"},
										   {server + "/0000:02:02.0", "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:02.0/0000:04:00.0", INTEL, "0x040300"},
									   });
	const SlotPeers peers = listSlotPeers("0000:03:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:02:00.0", "0000:04:00.0"});
	CHECK(peers.sameCard.empty());
}

TEST_CASE("listSlotPeers: empty for a malformed BDF, a GPU not in the tree and one on the root bus")
{
	const FakePciDevices sysfs("slot_none");
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
										   {"pci0000:00/0000:00:01.0/0000:01:00.0", INTEL, "0x030000"},
										   {"pci0000:00/0000:00:01.0/0000:01:00.1", INTEL, "0x040300"},
										   {"pci0000:00/0000:00:02.0", INTEL, "0x030000"},
									   });
	// What "../0000:01:00.0" would reach if it were used as a path: the GPU below the root port, with a peer.
	fs::create_directory_symlink(sysfs.root / "devices" / "pci0000:00" / "0000:00:01.0" / "0000:01:00.0",
								 sysfs.root / "0000:01:00.0");
	REQUIRE(listSlotPeers("0000:01:00.0", bus).others == std::vector<std::string>{"0000:01:00.1"});
	for (const char *gpu : {"../0000:01:00.0", "0000:00:02.0", "0000:05:00.0", ""}) {
		CAPTURE(gpu);
		const SlotPeers peers = listSlotPeers(gpu, bus);
		CHECK(peers.others.empty());
		CHECK(peers.sameCard.empty());
	}
	CHECK(listSlotPeers("0000:01:00.0", sysfs.root / "missing").others.empty());
}

TEST_CASE("listSlotPeers: a bridge-class function with no bus below it is another device")
{
	// A non-transparent bridge endpoint of a server's switch loses power with the slot like any device. A
	// semi-transparent PCI-to-PCI bridge is walked through like a switch port.
	const FakePciDevices sysfs("slot_ntb");
	const std::string server = "pci0000:00/0000:00:01.0/0000:01:00.0";
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
										   {server, "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:00.0", "0x1000", "0x068000"},
										   {server + "/0000:02:01.0", "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:01.0/0000:03:00.0", INTEL, "0x030000"},
										   {server + "/0000:02:02.0", "0x1000", "0x060940"},
										   {server + "/0000:02:02.0/0000:04:00.0", "0x15b3", "0x020000"},
									   });
	const SlotPeers peers = listSlotPeers("0000:03:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:02:00.0", "0000:04:00.0"});
	CHECK(peers.sameCard.empty());
}

// XPUM-1688: --coldreset refused on every BMG and CRI card, because it counted the card's own functions as other
// devices sharing the GPU's slot.
TEST_CASE("listSlotPeers: a BMG card's audio controller is the card's own")
{
	// The layout of an Arc Pro B60: the card's switch holds the GPU and its HD audio controller.
	const FakePciDevices sysfs("slot_bmg");
	const std::string card = "pci0000:00/0000:00:1b.4/0000:05:00.0";
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:1b.4", INTEL, PCI_BRIDGE},
										   {"pci0000:00/0000:00:1b.4/0000:00:1b.4:pcie001", "", ""},
										   {card, INTEL, PCI_BRIDGE},
										   {card + "/0000:06:01.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:06:01.0/0000:07:00.0", INTEL, "0x030000"},
										   {card + "/0000:06:02.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:06:02.0/0000:08:00.0", INTEL, "0x040300"},
									   });
	const SlotPeers peers = listSlotPeers("0000:07:00.0", bus);
	CHECK(peers.others.empty());
	CHECK(peers.sameCard == std::vector<std::string>{"0000:08:00.0"});
}

TEST_CASE("listSlotPeers: a CRI card's security controller is the card's own, wherever on the card's switch it sits")
{
	// Behind a second downstream port of the card's switch, with MEI client devices below it.
	const FakePciDevices behindPort("slot_cri");
	const std::string card = "pci0000:00/0000:00:06.0/0000:01:00.0";
	const auto bus = layOutTree(
		behindPort, {
						{"pci0000:00/0000:00:06.0", INTEL, PCI_BRIDGE},
						{card, INTEL, PCI_BRIDGE},
						{card + "/0000:02:01.0", INTEL, PCI_BRIDGE},
						{card + "/0000:02:01.0/0000:03:00.0", INTEL, "0x120000"},
						{card + "/0000:02:04.0", INTEL, PCI_BRIDGE},
						{card + "/0000:02:04.0/0000:04:00.0", INTEL, "0x108000"},
						{card + "/0000:02:04.0/0000:04:00.0/0000:04:00.0-00000000-0000-0000-0000-000000000001", "", ""},
					});
	const SlotPeers peers = listSlotPeers("0000:03:00.0", bus);
	CHECK(peers.others.empty());
	CHECK(peers.sameCard == std::vector<std::string>{"0000:04:00.0"});

	// On the switch's internal bus, next to its downstream ports.
	const FakePciDevices onBus("slot_cri_internal");
	const auto internalBus =
		layOutTree(onBus, {
							  {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
							  {"pci0000:00/0000:00:01.0/0000:01:00.0", INTEL, PCI_BRIDGE},
							  {"pci0000:00/0000:00:01.0/0000:01:00.0/0000:02:01.0", INTEL, PCI_BRIDGE},
							  {"pci0000:00/0000:00:01.0/0000:01:00.0/0000:02:01.0/0000:03:00.0", INTEL, "0x120000"},
							  {"pci0000:00/0000:00:01.0/0000:01:00.0/0000:02:04.0", INTEL, "0x108000"},
						  });
	const SlotPeers internal = listSlotPeers("0000:03:00.0", internalBus);
	CHECK(internal.others.empty());
	CHECK(internal.sameCard == std::vector<std::string>{"0000:02:04.0"});
}

TEST_CASE("listSlotPeers: behind a server switch, only the card's own functions are the card's")
{
	// Two identical cards and a NIC behind a server's switch below one root port. A power cycle of that slot resets
	// all of them, so only the target card's security controller is left out.
	const FakePciDevices sysfs("slot_two_cards");
	const std::string server = "pci0000:00/0000:00:01.0/0000:01:00.0";
	const std::string cardA = server + "/0000:02:01.0/0000:03:00.0";
	const std::string cardB = server + "/0000:02:02.0/0000:07:00.0";
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
										   {server, "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:00.0", "0x1000", "0x088000"},
										   {server + "/0000:02:01.0", "0x1000", PCI_BRIDGE},
										   {cardA, INTEL, PCI_BRIDGE},
										   {cardA + "/0000:04:01.0", INTEL, PCI_BRIDGE},
										   {cardA + "/0000:04:01.0/0000:05:00.0", INTEL, "0x120000"},
										   {cardA + "/0000:04:04.0", INTEL, PCI_BRIDGE},
										   {cardA + "/0000:04:04.0/0000:06:00.0", INTEL, "0x108000"},
										   {server + "/0000:02:02.0", "0x1000", PCI_BRIDGE},
										   {cardB, INTEL, PCI_BRIDGE},
										   {cardB + "/0000:08:01.0", INTEL, PCI_BRIDGE},
										   {cardB + "/0000:08:01.0/0000:09:00.0", INTEL, "0x120000"},
										   {cardB + "/0000:08:04.0", INTEL, PCI_BRIDGE},
										   {cardB + "/0000:08:04.0/0000:0a:00.0", INTEL, "0x108000"},
										   {server + "/0000:02:03.0", "0x1000", PCI_BRIDGE},
										   {server + "/0000:02:03.0/0000:0b:00.0", "0x15b3", "0x020000"},
									   });
	const SlotPeers peers = listSlotPeers("0000:05:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:02:00.0", "0000:09:00.0", "0000:0a:00.0", "0000:0b:00.0"});
	CHECK(peers.sameCard == std::vector<std::string>{"0000:06:00.0"});
}

TEST_CASE("listSlotPeers: GPUs, virtual functions, other vendors and unreadable functions are never the card's own")
{
	// Every function here sits below the card's own switch, yet must not be reset without a warning. The audio
	// controller at 0000:09:00.0 shows that the switch is recognized.
	const FakePciDevices sysfs("slot_guards");
	const std::string card = "pci0000:00/0000:00:01.0/0000:01:00.0";
	const auto bus = layOutTree(sysfs, {
										   {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
										   {card, INTEL, PCI_BRIDGE},
										   {card + "/0000:02:01.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:01.0/0000:03:00.0", INTEL, "0x030000"},
										   {card + "/0000:02:01.0/0000:03:00.1", INTEL, "0x040300"},
										   {card + "/0000:02:02.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:02.0/0000:04:00.0", INTEL, "0x038000"},
										   {card + "/0000:02:03.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:03.0/0000:05:00.0", INTEL, "0x120000"},
										   {card + "/0000:02:04.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:04.0/0000:06:00.0", "0x15b3", "0x020000"},
										   {card + "/0000:02:05.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:05.0/0000:07:00.0", "", "0x040300"},
										   {card + "/0000:02:06.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:06.0/0000:08:00.0", INTEL, ""},
										   {card + "/0000:02:07.0", INTEL, PCI_BRIDGE},
										   {card + "/0000:02:07.0/0000:09:00.0", INTEL, "0x040300"},
									   });
	// 0000:03:00.1 is a virtual function of the GPU.
	fs::create_directory_symlink("../0000:03:00.0",
								 sysfs.root / "devices" / card / "0000:02:01.0" / "0000:03:00.1" / "physfn");
	const SlotPeers peers = listSlotPeers("0000:03:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:03:00.1", "0000:04:00.0", "0000:05:00.0", "0000:06:00.0",
												   "0000:07:00.0", "0000:08:00.0"});
	CHECK(peers.sameCard == std::vector<std::string>{"0000:09:00.0"});
}

namespace {

/**
 * @brief Lays out a root port, a two-port switch below it, and below that a GPU and an audio controller
 *
 * @param [in] sysfs          The scratch tree
 * @param [in] upstreamVendor Vendor attribute of the switch's upstream port; none when empty
 * @param [in] gpuPortVendor  Vendor attribute of the downstream port above the GPU; none when empty
 * @return The bus directory to pass as pciDevRoot
 */
fs::path layOutCard(const FakePciDevices &sysfs, const std::string &upstreamVendor, const std::string &gpuPortVendor)
{
	const std::string card = "pci0000:00/0000:00:01.0/0000:01:00.0";
	return layOutTree(sysfs, {
								 {"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
								 {card, upstreamVendor, PCI_BRIDGE},
								 {card + "/0000:02:01.0", gpuPortVendor, PCI_BRIDGE},
								 {card + "/0000:02:01.0/0000:03:00.0", INTEL, "0x030000"},
								 {card + "/0000:02:02.0", INTEL, PCI_BRIDGE},
								 {card + "/0000:02:02.0/0000:04:00.0", INTEL, "0x040300"},
							 });
}

} // namespace

TEST_CASE("listSlotPeers: no switch of the GPU's own when a port is another vendor's or unreadable, or it is the "
		  "root port's only bridge")
{
	const std::vector<std::string> audio{"0000:04:00.0"};

	const FakePciDevices otherUpstream("slot_other_upstream");
	CHECK(listSlotPeers("0000:03:00.0", layOutCard(otherUpstream, "0x1000", INTEL)).others == audio);
	const FakePciDevices otherDownstream("slot_other_downstream");
	CHECK(listSlotPeers("0000:03:00.0", layOutCard(otherDownstream, INTEL, "0x1000")).others == audio);
	const FakePciDevices unreadableUpstream("slot_unreadable_upstream");
	CHECK(listSlotPeers("0000:03:00.0", layOutCard(unreadableUpstream, "", INTEL)).others == audio);
	const FakePciDevices unreadableDownstream("slot_unreadable_downstream");
	CHECK(listSlotPeers("0000:03:00.0", layOutCard(unreadableDownstream, INTEL, "")).others == audio);

	// A single bridge right below the root port is not a switch: its upstream side is the root port.
	const FakePciDevices bridge("slot_bridge");
	const auto bus = layOutTree(bridge, {
											{"pci0000:00/0000:00:01.0", INTEL, PCI_BRIDGE},
											{"pci0000:00/0000:00:01.0/0000:01:00.0", INTEL, PCI_BRIDGE},
											{"pci0000:00/0000:00:01.0/0000:01:00.0/0000:02:00.0", INTEL, "0x030000"},
											{"pci0000:00/0000:00:01.0/0000:01:00.0/0000:02:00.1", INTEL, "0x040300"},
										});
	const SlotPeers peers = listSlotPeers("0000:02:00.0", bus);
	CHECK(peers.others == std::vector<std::string>{"0000:02:00.1"});
	CHECK(peers.sameCard.empty());
}

#endif // __has_include(<doctest/doctest.h>)
