/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include <os.h>
#include <osvf.h>
#include <debug.h>
#include "utility/logger/logger.h"
#include "utility/compat/format.h"
#include <cerrno>
#include <cstring>
#include <fstream>
#include <functional>
#include <vector>
#include "lin.h"
#include <sstream>
#include <pciaccess.h>
#include <dirent.h>
#include <file_io.h>
#include "vf_lmem.h"

#define OFFSET_TOTAL_VF 0x0E
#define OFFSET_INITIAL_VF 0x0C
#define OFFSET_NUM_VF 0x10
#define OFFSET_VF_STRIDE 0x14
#define OFFSET_VF_DEVICE_ID 0x1A
#define OFFSET_FIRST_VF_OFFSET 0x18
#define OFFSET_VF_BAR 0x24
#define PCI_EXT_CAP_START 0x100
#define PCI_EXT_CAP_ID_SRIOV 0x0010
#define VF_DOORBELLS_QUOTA 128
#define VF_CONTEXTS_QUOTA 32768

/**
 * @brief Initialize PCI access system
 * @return true if successful, false otherwise
 */
static bool initializePciSystem()
{
	static bool pciInit = false;

	if (!pciInit) {
		if (pci_system_init() != 0) {
			ERR("Failed to initialize PCI system\n");
			return false;
		}
		pciInit = true;
	}
	return true;
}

/**
 * @brief Read SRIOV capability from PCI config space
 * @param[in] dev PCI device
 * @param[out] info PCI device info to populate
 */
static void readSriovCapability(struct pci_device *dev, PciDeviceInfo &info)
{
	uint16_t capPtr = PCI_EXT_CAP_START;
	uint16_t capReg = 0;
	uint32_t capHeader = 0;
	int maxExtCapWalk = 256;

	// Walk PCIe extended capability list (starting from 0x100) looking for SR-IOV capability.
	while (capPtr != 0 && capPtr < 0x1000 && maxExtCapWalk-- > 0) {
		if (pci_device_cfg_read_u32(dev, &capHeader, capPtr) != 0) {
			break;
		}

		if (capHeader == 0 || capHeader == 0xFFFFFFFF) {
			break;
		}

		uint16_t capId = static_cast<uint16_t>(capHeader & 0xFFFF);
		uint16_t nextCapPtr = static_cast<uint16_t>((capHeader >> 20) & 0x0FFF);

		if (capId == PCI_EXT_CAP_ID_SRIOV) {
			info.isSriovCapable = true;

			// Read SRIOV capabilities
			// Total VFs (offset 0x0E from capability base)
			if (pci_device_cfg_read_u16(dev, &info.totalVFs, capPtr + OFFSET_TOTAL_VF) != 0) {
				info.totalVFs = 0;
			}

			// Initial VFs (offset 0x0C from capability base)
			if (pci_device_cfg_read_u16(dev, &info.initialVFs, capPtr + OFFSET_INITIAL_VF) != 0) {
				info.initialVFs = 0;
			}

			// Current NumVFs (offset 0x10 from capability base)
			if (pci_device_cfg_read_u16(dev, &info.numVFs, capPtr + OFFSET_NUM_VF) != 0) {
				info.numVFs = 0;
			}

			// VF Stride (offset 0x14 from capability base)
			if (pci_device_cfg_read_u16(dev, &capReg, capPtr + OFFSET_VF_STRIDE) != 0) {
				info.vfStride = 0;
			} else {
				info.vfStride = capReg;
			}

			// VF Device ID (offset 0x1A from capability base)
			if (pci_device_cfg_read_u16(dev, &info.vfDeviceId, capPtr + OFFSET_VF_DEVICE_ID) != 0) {
				info.vfDeviceId = 0;
			}

			// First VF Offset (offset 0x18 from capability base)
			if (pci_device_cfg_read_u16(dev, &capReg, capPtr + OFFSET_FIRST_VF_OFFSET) != 0) {
				info.firstVFOffset = 0;
			} else {
				info.firstVFOffset = capReg;
			}

			// VF BARs (offsets 0x24, 0x28, 0x2C, 0x30, 0x34, 0x38)
			for (int i = 0; i < 6; i++) {
				if (pci_device_cfg_read_u32(dev, &info.vfBarSize[i], capPtr + OFFSET_VF_BAR + (i * 4)) != 0) {
					info.vfBarSize[i] = 0;
				}
			}

			break;
		}

		if (nextCapPtr == capPtr || nextCapPtr == 0 || nextCapPtr < PCI_EXT_CAP_START) {
			break;
		}

		capPtr = nextCapPtr;
	}
}

/**
 * @brief Clean up PCI system resources
 *
 * Call this when you're done using PCI functions to clean up resources.
 * Note: This will affect the entire process, so only call if you're sure
 * no other code is using libpciaccess.
 */
static void cleanupPciSystem()
{
	TRACING();
	pci_system_cleanup();
}

/**
 * @brief Query PCI device information using libpciaccess with SRIOV support
 *
 * @param[in] domain PCI domain (usually 0)
 * @param[in] bus PCI bus number
 * @param[in] device PCI device number
 * @param[in] function PCI function number
 * @return PciDeviceInfo structure with device information
 */
static PciDeviceInfo queryPciDevice(uint16_t domain, uint8_t bus, uint8_t device, uint8_t function)
{
	PciDeviceInfo info = {};
	info.valid = false;

	if (!initializePciSystem()) {
		return info;
	}

	// Find the device
	struct pci_device *dev = pci_device_find_by_slot(domain, bus, device, function);
	if (!dev) {
		ERR("PCI device {:04x}:{:02x}:{:02x}.{} not found\n", domain, bus, device, function);
		cleanupPciSystem();
		return info;
	}

	// Probe the device to get detailed information
	if (pci_device_probe(dev) != 0) {
		ERR("Failed to probe PCI device {:04x}:{:02x}:{:02x}.{}\n", domain, bus, device, function);
		cleanupPciSystem();
		return info;
	}

	info.valid = true;
	// Populate basic device information
	info.domain = dev->domain;
	info.bus = dev->bus;
	info.dev = dev->dev;
	info.func = dev->func;
	info.vendorId = dev->vendor_id;
	info.deviceId = dev->device_id;
	info.subvendorId = dev->subvendor_id;
	info.subdeviceId = dev->subdevice_id;
	info.deviceClass = dev->device_class;
	info.revision = dev->revision;

	DBG("PCI Device {:04x}:{:02x}:{:02x}.{}\n", info.domain, info.bus, info.dev, info.func);
	DBG("  Vendor ID: 0x{:04x}\n", info.vendorId);
	DBG("  Device ID: 0x{:04x}\n", info.deviceId);
	DBG("  Class: 0x{:06x}\n", info.deviceClass);
	// Read SRIOV capability
	readSriovCapability(dev, info);

	// Print SRIOV information if available
	if (info.isSriovCapable) {
		DBG("  SRIOV Capable: Yes\n");
		DBG("  Total VFs: {}\n", info.totalVFs);
		DBG("  Initial VFs: {}\n", info.initialVFs);
		DBG("  Current VFs: {}\n", info.numVFs);
		DBG("  VF Stride: {}\n", info.vfStride);
		DBG("  VF Device ID: 0x{:04x}\n", info.vfDeviceId);
		DBG("  First VF Offset: {}\n", info.firstVFOffset);

		for (int i = 0; i < 6; i++) {
			if (info.vfBarSize[i] != 0) {
				DBG("  VF BAR{} Size: 0x{:08x}\n", i, info.vfBarSize[i]);
			}
		}
	} else {
		DBG("  SRIOV Capable: No\n");
	}

	cleanupPciSystem();
	return info;
}

/**
 * @brief Parse BDF string and query PCI device with SRIOV info
 *
 * @param[in] bdf_string BDF string in format "XXXX:XX:XX.X" or "XX:XX.X"
 * @return PciDeviceInfo structure with device information
 */
static PciDeviceInfo queryPciDeviceByBdf(const std::string &bdfString)
{
	uint16_t domain = 0;
	uint8_t bus, device, function;

	// Parse BDF string
	size_t colon1 = bdfString.find(':');
	if (colon1 == std::string::npos) {
		ERR("Invalid BDF format: {} (expected XXXX:XX:XX.X or XX:XX.X)\n", bdfString.c_str());
		return {};
	}

	size_t colon2 = bdfString.find(':', colon1 + 1);
	size_t dot = bdfString.find('.');

	try {
		if (colon2 != std::string::npos && dot != std::string::npos) {
			// Format: XXXX:XX:XX.X
			domain = static_cast<uint16_t>(std::stoul(bdfString.substr(0, colon1), nullptr, 16));
			bus = static_cast<uint8_t>(std::stoul(bdfString.substr(colon1 + 1, colon2 - colon1 - 1), nullptr, 16));
			device = static_cast<uint8_t>(std::stoul(bdfString.substr(colon2 + 1, dot - colon2 - 1), nullptr, 16));
			function = static_cast<uint8_t>(std::stoul(bdfString.substr(dot + 1), nullptr, 16));
		} else if (dot != std::string::npos) {
			// Format: XX:XX.X (domain assumed to be 0)
			domain = 0;
			bus = static_cast<uint8_t>(std::stoul(bdfString.substr(0, colon1), nullptr, 16));
			device = static_cast<uint8_t>(std::stoul(bdfString.substr(colon1 + 1, dot - colon1 - 1), nullptr, 16));
			function = static_cast<uint8_t>(std::stoul(bdfString.substr(dot + 1), nullptr, 16));
		} else {
			ERR("Invalid BDF format: {} (expected XXXX:XX:XX.X or XX:XX.X)\n", bdfString.c_str());
			return {};
		}
	} catch (const std::exception &e) {
		ERR("Error parsing BDF string {}: {}\n", bdfString.c_str(), e.what());
		return {};
	}

	return queryPciDevice(domain, bus, device, function);
}

/**
 * @brief Get the sysfs SR-IOV admin path for a device
 *
 * @param[in] drmCardName DRM card name (e.g., "card0")
 * @return std::string The sriov_admin sysfs base path, or empty string if not available
 */
static std::string getSriovAdminPath(const std::string &drmCardName)
{
	std::string sysfsPath = "/sys/class/drm/" + drmCardName + "/device/sriov_admin";
	if (fileExists(sysfsPath)) {
		DBG("Using sysfs SR-IOV admin path: {}\n", sysfsPath.c_str());
		return sysfsPath;
	}
	INFO("sysfs sriov_admin not found for {}\n", drmCardName.c_str());
	return "";
}

/**
 * @brief Parse a VRAM debugfs line into bytes
 *
 * Accepts raw byte values as well as KiB, MiB, or GiB suffixed values.
 *
 * @param[in] line Debugfs line containing a numeric VRAM value
 * @return uint64_t Parsed size in bytes, or 0 on failure
 */
static uint64_t parseVramValueInBytes(const std::string &line)
{
	size_t valueStart = line.find_first_of("0123456789");
	if (valueStart == std::string::npos) {
		return 0;
	}

	size_t valueEnd = line.find_first_not_of("0123456789", valueStart);
	uint64_t value = 0;
	try {
		value = std::stoull(line.substr(valueStart, valueEnd - valueStart));
	} catch (const std::exception &) {
		return 0;
	}

	if (line.find("GiB") != std::string::npos) {
		return value * 1024ULL * ONE_MB_IN_BYTES;
	}
	if (line.find("MiB") != std::string::npos) {
		return value * ONE_MB_IN_BYTES;
	}
	if (line.find("KiB") != std::string::npos) {
		return value * 1024ULL;
	}
	return value;
}

/**
 * @brief Read free GGTT size from xe debugfs
 *
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @return uint64_t Free GGTT size in bytes, or 0 on failure
 */
static uint64_t readFreeGgttSize(const std::string &bdfAddress)
{
	std::string ggttPath = "/sys/kernel/debug/dri/" + bdfAddress + "/tile0/ggtt";
	std::ifstream ifs(ggttPath);
	std::string line;

	if (!ifs.is_open()) {
		ERR("{} {}\n", errno == EACCES ? "Permission denied opening" : "Failed to open", ggttPath.c_str());
		return 0;
	}

	// Expected line format: "total: 4271898624, used 50671616 free 4221227008"
	while (std::getline(ifs, line)) {
		if (line.length() >= MAX_PATH) {
			break;
		}
		size_t freePos = line.find("free");
		if (line.find("total") == std::string::npos || freePos == std::string::npos) {
			continue;
		}

		return parseVramValueInBytes(line.substr(freePos + 4));
	}

	ERR("Failed to parse free GGTT size from {}\n", ggttPath.c_str());
	return 0;
}

/**
 * @brief Get the amount of free local memory (LMEM) available on the device
 *
 * Reads the visible_avail entry of the device's VRAM manager to determine the
 * amount of visible available memory on the GPU device.
 *
 * The figure is informational - no caller treats its absence as a failure - so an
 * entry that is missing or unreadable is reported at debug level only, on any
 * device type. VF creation budgets LMEM through readVfLmemBudget(), which only
 * falls back to this figure, with a warning, and the spare-resource reads in
 * loadSriovData() still decide whether the device is in SR-IOV mode.
 *
 * @param[in] path The debugfs path for the device (e.g., /sys/kernel/debug/dri/0000:03:00.0)
 * @return uint64_t Free LMEM size in bytes, or 0 if unable to read or parse the information
 */
static uint64_t getFreeLmemSize(const std::string &path)
{
	std::string mmPath = resolveVramMgrDebugfsPath(path);
	std::ifstream ifs(mmPath);
	std::string line;

	if (!ifs.is_open()) {
		DBG("{} {}, continuing with LMEM=0.\n", errno == EACCES ? "Permission denied opening" : "Failed to open",
			mmPath.c_str());
		return 0;
	}

	while (std::getline(ifs, line)) {
		if (line.length() >= MAX_PATH) {
			break;
		}
		if (line.find("visible_avail") == std::string::npos) {
			continue;
		}

		return parseVramValueInBytes(line);
	}

	DBG("Failed to parse visible_avail from {}, continuing with LMEM=0.\n", mmPath.c_str());
	return 0;
}

/**
 * @brief debugfs directory of a VF
 *
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] vfNum VF number, starting at 1
 * @return std::string e.g. /sys/kernel/debug/dri/0000:03:00.0/gt0/vf1
 */
static std::string vfDebugfsPath(const std::string &bdfAddress, uint32_t vfNum)
{
	return "/sys/kernel/debug/dri/" + bdfAddress + "/gt0/vf" + std::to_string(vfNum);
}

/**
 * @brief Path of the file holding a VF's LMEM quota
 *
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty to use debugfs
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] vfNum VF number, starting at 1
 * @return std::string sriov_admin vram_quota, or the debugfs lmem_quota without sriov_admin
 */
static std::string vfLmemQuotaPath(const std::string &sriovAdminPath, const std::string &bdfAddress, uint32_t vfNum)
{
	return sriovAdminPath.empty() ? vfDebugfsPath(bdfAddress, vfNum) + "/lmem_quota"
								  : sriovAdminPath + "/vf" + std::to_string(vfNum) + "/profile/vram_quota";
}

/**
 * @brief Read the LMEM quota currently provisioned to a VF
 *
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty to use debugfs
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] vfNum VF number, starting at 1
 * @param[out] bytes Quota in bytes, 0 if none is provisioned
 * @return bool false if the quota file is missing, unreadable or not a number
 */
static bool readVfLmemQuota(const std::string &sriovAdminPath, const std::string &bdfAddress, uint32_t vfNum,
							uint64_t &bytes)
{
	std::string value;
	if (readFile(vfLmemQuotaPath(sriovAdminPath, bdfAddress, vfNum), value) != 0) {
		return false;
	}
	try {
		size_t parsed = 0;
		bytes = std::stoull(value, &parsed);
		return parsed == value.size();
	} catch (const std::exception &) {
		return false;
	}
}

/**
 * @brief Read the LMEM quota each of VF1..numVfs holds now
 *
 * @return std::vector<uint64_t> Quota in bytes per VF, index 0 is VF1; 0 where unreadable
 */
static std::vector<uint64_t> readVfLmemQuotas(const std::string &sriovAdminPath, const std::string &bdfAddress,
											  uint32_t numVfs)
{
	std::vector<uint64_t> quotas(numVfs, 0);
	for (uint32_t vfNum = 1; vfNum <= numVfs; vfNum++) {
		if (!readVfLmemQuota(sriovAdminPath, bdfAddress, vfNum, quotas[vfNum - 1])) {
			quotas[vfNum - 1] = 0;
		}
	}
	return quotas;
}

/**
 * @brief Release LMEM still reserved for VFs that are not being created
 *
 * A quota written while VFs are disabled (by hand, or by an earlier attempt)
 * survives enabling and disabling a smaller VF count, and keeps its memory out
 * of reach of the VFs being created. The releases are recorded in @p txn so a
 * failed creation restores them.
 *
 * @param[in,out] txn Transaction recording every value changed
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty to use debugfs
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] firstVf First VF number not being created
 * @param[in] totalVfs Highest VF number the device supports
 * @return bool false if a reserved quota could not be released
 */
static bool releaseUnusedVfLmem(SriovConfigTransaction &txn, const std::string &sriovAdminPath,
								const std::string &bdfAddress, uint32_t firstVf, uint32_t totalVfs)
{
	for (uint32_t vfNum = firstVf; vfNum <= totalVfs; vfNum++) {
		uint64_t quota = 0;
		if (!readVfLmemQuota(sriovAdminPath, bdfAddress, vfNum, quota) || quota == 0) {
			continue;
		}
		DBG("Releasing {} bytes of LMEM reserved for unused VF{}\n", quota, vfNum);
		if (!txn.set(vfLmemQuotaPath(sriovAdminPath, bdfAddress, vfNum), "0")) {
			return false;
		}
	}
	return true;
}

/**
 * @brief Determine how much LMEM the driver can provision to the requested VFs
 *
 * Uses the same figures as the xe driver's own limit (pf_query_max_lmem()): free
 * VRAM less the PF spare. Quotas still held by VF1..numVfs are counted as free:
 * the quotas are written shrinking VFs first (vfLmemWriteOrder()), so their
 * memory is released before any VF that grows allocates more.
 *
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty to use debugfs
 * @param[in] numVfs Number of VFs about to be provisioned
 * @param[out] budget Bytes available for VF LMEM quotas
 * @param[out] currentQuotas LMEM VF1..numVfs hold now in bytes, index 0 is VF1
 * @return bool true if the free VRAM could be read
 */
static bool readVfLmemBudget(const std::string &bdfAddress, const std::string &sriovAdminPath, uint32_t numVfs,
							 uint64_t &budget, std::vector<uint64_t> &currentQuotas)
{
	const std::string debugfsPath = "/sys/kernel/debug/dri/" + bdfAddress;
	std::string vramMgr;
	uint64_t freeVram = 0;

	const std::string vramMgrPath = resolveVramMgrDebugfsPath(debugfsPath);
	if (readFile(vramMgrPath, vramMgr) == 0) {
		freeVram = parseVramMgrBuddyFree(vramMgr);
	}
	if (freeVram == 0) {
		freeVram = getFreeLmemSize(debugfsPath);
		if (freeVram == 0) {
			ERR("Cannot read free device memory from {}. Is debugfs mounted?\n", vramMgrPath.c_str());
			return false;
		}
		ERR("Warning: could not read the free VRAM figure from {}. Using the CPU-visible free memory instead, "
			"which can be less than the driver allows for virtual GPUs.\n",
			vramMgrPath.c_str());
	}

	std::string spareString;
	uint64_t pfSpare = 0;
	if (readFile(debugfsPath + "/gt0/pf/lmem_spare", spareString) == 0) {
		try {
			pfSpare = std::stoull(spareString);
		} catch (const std::exception &) {
			pfSpare = 0;
		}
	}

	currentQuotas = readVfLmemQuotas(sriovAdminPath, bdfAddress, numVfs);
	uint64_t reclaimable = 0;
	for (const uint64_t quota : currentQuotas) {
		reclaimable += quota;
	}

	budget = vfLmemBudget(freeVram, reclaimable, pfSpare, VF_LMEM_ALIGNMENT_BYTES);
	DBG("VF LMEM budget: free {} + reclaimable {} - spare {} = {}\n", freeVram, reclaimable, pfSpare, budget);
	return true;
}

/**
 * @brief Describe the provisioning step a transaction failed on
 *
 * @param[in] txn Transaction whose last set() failed
 * @return std::string e.g. "could not write .../vf2/profile/vram_quota: No space left on device"
 */
static std::string describeFailedWrite(const SriovConfigTransaction &txn)
{
	const std::string &path = txn.failedPath();
	const int error = txn.failedErrno();
	const bool isQuota = path.size() >= 10 && (path.compare(path.size() - 10, 10, "vram_quota") == 0 ||
											   path.compare(path.size() - 10, 10, "lmem_quota") == 0);
	// The driver reports a quota it cannot allocate as EIO (sriov_admin) or ENOSPC/ENOMEM (debugfs)
	if (isQuota && (error == EIO || error == ENOSPC || error == ENOMEM)) {
		const size_t vfPos = path.rfind("/vf");
		const std::string vf =
			vfPos == std::string::npos ? "a VF" : "VF" + path.substr(vfPos + 3, path.find('/', vfPos + 1) - vfPos - 3);
		uint64_t bytes = 0;
		try {
			bytes = std::stoull(txn.failedValue());
		} catch (const std::exception &) {
			bytes = 0;
		}
		return xpum::compat::format("the driver could not reserve {} MiB of device memory for {} ({})",
									bytes / ONE_MB_IN_BYTES, vf, strerror(error));
	}

	std::string reason = "could not write " + path;
	if (txn.failedErrno() != 0) {
		reason += ": " + std::string(strerror(txn.failedErrno()));
	}
	return reason;
}

/**
 * @brief Report a rollback that could not restore every setting
 *
 * @param[in] unrestoredPaths Settings the rollback could not restore
 * @param[in] bdfAddress PCI BDF address, for the clean-up hint
 * @param[in] reason Why provisioning failed
 */
static void reportIncompleteRollback(const std::vector<std::string> &unrestoredPaths, const std::string &bdfAddress,
									 const std::string &reason)
{
	ERR("Virtual GPU provisioning failed: {}. Rollback was incomplete; these settings could not be restored:\n",
		reason.c_str());
	for (const auto &path : unrestoredPaths) {
		ERR("  {}\n", path.c_str());
	}
	ERR("Remove the virtual GPUs on {} (vgpu -r) before trying again.\n", bdfAddress.c_str());
}

/**
 * @brief Undo a failed provisioning attempt and tell the user what state the device is in
 *
 * @param[in,out] txn Transaction holding the changes to undo
 * @param[in] bdfAddress PCI BDF address, for the clean-up hint
 * @param[in] reason Why provisioning failed
 */
static void rollbackAndReport(SriovConfigTransaction &txn, const std::string &bdfAddress, const std::string &reason)
{
	if (txn.rollback()) {
		ERR("Virtual GPU provisioning failed: {}. All changes were rolled back.\n", reason.c_str());
		return;
	}
	reportIncompleteRollback(txn.unrestoredPaths(), bdfAddress, reason);
}

/**
 * @brief Write the VF LMEM quotas, shrinking VFs first
 *
 * @param[in,out] txn Transaction recording every value changed
 * @param[in] quotaPath Returns the quota file of a VF, given its number
 * @param[in] current LMEM each VF holds now in bytes, index 0 is VF1
 * @param[in] target LMEM each VF should hold in bytes, index 0 is VF1
 * @return bool false if a quota could not be written
 */
static bool writeVfLmemQuotas(SriovConfigTransaction &txn, const std::function<std::string(uint32_t)> &quotaPath,
							  const std::vector<uint64_t> &current, const std::vector<uint64_t> &target)
{
	for (const size_t index : vfLmemWriteOrder(current, target)) {
		if (index < current.size() && current[index] == target[index]) {
			continue;
		}
		if (!txn.set(quotaPath(static_cast<uint32_t>(index + 1)), std::to_string(target[index]))) {
			return false;
		}
	}
	return true;
}

/**
 * @brief The LMEM quota each VF is to be written with
 *
 * @param[in] lmem Requested LMEM per VF in bytes; empty to let the driver size them
 * @param[in] numVfs Number of Virtual Functions to create
 * @return std::vector<uint64_t> @p lmem, or zero for every VF - an unprovisioned VF
 *         is what makes the driver provision fair shares when the VFs are enabled
 */
static std::vector<uint64_t> vfLmemTargets(const std::vector<uint64_t> &lmem, uint32_t numVfs)
{
	return lmem.empty() ? std::vector<uint64_t>(numVfs, 0) : lmem;
}

/**
 * @brief Provision VF resources through the sysfs sriov_admin interface
 *
 * @param[in,out] txn Transaction recording every value changed
 * @param[in] sriovAdminPath sriov_admin sysfs base path
 * @param[in] numVfs Number of Virtual Functions to create
 * @param[in] lmem Local memory size per VF in bytes, index 0 is VF1; empty to let the driver size them
 * @param[in] currentLmem LMEM each VF holds now in bytes, index 0 is VF1
 * @param[in] isIGPU true if the device is an integrated GPU
 * @return bool true on success, false if any sriov_admin file could not be written
 */
static bool provisionVfsSysfs(SriovConfigTransaction &txn, const std::string &sriovAdminPath, uint32_t numVfs,
							  const std::vector<uint64_t> &lmem, const std::vector<uint64_t> &currentLmem, bool isIGPU)
{
	if (isIGPU) {
		return true;
	}
	return writeVfLmemQuotas(
		txn,
		[&sriovAdminPath](uint32_t vfNum) {
			return sriovAdminPath + "/vf" + std::to_string(vfNum) + "/profile/vram_quota";
		},
		currentLmem, vfLmemTargets(lmem, numVfs));
}

/**
 * @brief Clear the quotas left in every VF's debugfs directory
 *
 * @param[in,out] txn Transaction recording every value changed, so a failed creation puts them back
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @return bool false if a quota could not be cleared
 */
static bool clearVfQuotasDebugfs(SriovConfigTransaction &txn, const std::string &bdfAddress)
{
	for (uint32_t vfNum = 1; fileExists(vfDebugfsPath(bdfAddress, vfNum)); vfNum++) {
		for (const char *quota : {"lmem_quota", "ggtt_quota", "doorbells_quota", "contexts_quota"}) {
			if (!txn.set(vfDebugfsPath(bdfAddress, vfNum) + "/" + quota, "0")) {
				return false;
			}
		}
	}
	return true;
}

/**
 * @brief Ask the driver to size the VFs itself when they are enabled
 *
 * Any value written to a VF's debugfs quota files, even 0 and even long ago,
 * makes the driver treat the VFs as provisioned by hand, and VFs left at 0 are
 * then enabled with no LMEM. Writing sriov/restore_auto_provisioning clears
 * every VF quota and returns the driver to automatic provisioning. This is best
 * effort: without debugfs, readBackVfLmem() catches a VF left without LMEM.
 *
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 */
static void restoreAutoProvisioning(const std::string &bdfAddress)
{
	const std::string restorePath = "/sys/kernel/debug/dri/" + bdfAddress + "/sriov/restore_auto_provisioning";
	if (!fileExists(restorePath) || writeFile(restorePath, "1") != 0) {
		DBG("Could not restore automatic VF provisioning through {}\n", restorePath.c_str());
	}
}

/**
 * @brief Provision VF resources through the legacy debugfs interface
 *
 * Sets each VF's LMEM quota as requested and splits free GGTT, doorbells and
 * contexts equally across the VFs. When the driver is to size the VFs, the
 * quotas left from earlier runs are cleared instead.
 *
 * @param[in,out] txn Transaction recording every value changed
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] numVfs Number of Virtual Functions to create
 * @param[in] lmem Local memory size per VF in bytes, index 0 is VF1; empty to let the driver size them
 * @param[in] currentLmem LMEM each VF holds now in bytes, index 0 is VF1
 * @param[in] isIGPU true if the device is an integrated GPU
 * @return bool true on success, false on failure
 */
static bool provisionVfsDebugfs(SriovConfigTransaction &txn, const std::string &bdfAddress, uint32_t numVfs,
								const std::vector<uint64_t> &lmem, const std::vector<uint64_t> &currentLmem,
								bool isIGPU)
{
	if (numVfs == 0) {
		return false;
	}

	if (isIGPU) {
		return true;
	}

	if (lmem.empty()) {
		return clearVfQuotasDebugfs(txn, bdfAddress);
	}

	const auto vfPath = [&bdfAddress](uint32_t vfNum) { return vfDebugfsPath(bdfAddress, vfNum); };
	if (!writeVfLmemQuotas(
			txn, [&vfPath](uint32_t vfNum) { return vfPath(vfNum) + "/lmem_quota"; }, currentLmem, lmem)) {
		return false;
	}

	const uint64_t totalGgtt = readFreeGgttSize(bdfAddress);
	if (totalGgtt == 0) {
		ERR("Insufficient or unavailable debugfs resources for VF creation\n");
		return false;
	}
	const uint64_t ggttQuota = (totalGgtt / numVfs) / 10 * 9;

	for (uint32_t vfNum = 1; vfNum <= numVfs; vfNum++) {
		if (!txn.set(vfPath(vfNum) + "/ggtt_quota", std::to_string(ggttQuota)) ||
			!txn.set(vfPath(vfNum) + "/doorbells_quota", std::to_string(VF_DOORBELLS_QUOTA / numVfs)) ||
			!txn.set(vfPath(vfNum) + "/contexts_quota", std::to_string(VF_CONTEXTS_QUOTA / numVfs))) {
			return false;
		}
	}
	return true;
}

/**
 * @brief Read back the LMEM the enabled VFs were given
 *
 * The driver enables a VF it has given no LMEM without complaint, and sizes the
 * VFs itself when no quota was written, so the result is checked rather than assumed.
 *
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty to use debugfs
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] numVfs Number of VFs enabled
 * @param[out] actualLmem LMEM per VF in bytes, index 0 is VF1
 * @param[out] reason Why the result is unusable, set only on failure
 * @return bool false if a VF's quota is unreadable or zero
 */
static bool readBackVfLmem(const std::string &sriovAdminPath, const std::string &bdfAddress, uint32_t numVfs,
						   std::vector<uint64_t> &actualLmem, std::string &reason)
{
	actualLmem.assign(numVfs, 0);
	for (uint32_t vfNum = 1; vfNum <= numVfs; vfNum++) {
		if (!readVfLmemQuota(sriovAdminPath, bdfAddress, vfNum, actualLmem[vfNum - 1])) {
			reason = "could not read the device memory given to VF" + std::to_string(vfNum) + " from " +
					 vfLmemQuotaPath(sriovAdminPath, bdfAddress, vfNum);
			return false;
		}
		if (actualLmem[vfNum - 1] == 0) {
			reason = "the driver enabled VF" + std::to_string(vfNum) + " without any device memory";
			return false;
		}
	}
	return true;
}

/**
 * @brief Internal function to create SRIOV Virtual Functions
 *
 * Programs per-VF resources through sriov_admin, falling back to debugfs when the
 * sysfs interface is missing or its files cannot be written (e.g. vram_quota is
 * read-only on devices without LMTT), then enables the requested VF count and,
 * on a discrete GPU, checks the LMEM each VF was given. Without requested
 * sizes, automatic provisioning is restored first.
 * Creation is all-or-nothing: on any failure every value changed in @p txn,
 * including those made by the caller, is restored.
 *
 * @param[in,out] txn Transaction recording every value changed
 * @param[in] drmPath DRM card name (e.g., "card0")
 * @param[in] sriovAdminPath sriov_admin sysfs base path, empty if not available
 * @param[in] bdfAddress PCI BDF address (e.g., "0000:03:00.0")
 * @param[in] numVfs Number of Virtual Functions to create
 * @param[in] lmem Local memory size per VF in bytes, index 0 is VF1; empty on iGPU or to let the driver size them
 * @param[in] currentLmem LMEM each VF holds now in bytes, index 0 is VF1 (empty on iGPU)
 * @param[in] isIGPU true if the device is an integrated GPU
 * @param[out] actualLmem LMEM each VF was given in bytes, index 0 is VF1 (empty on iGPU)
 * @return bool true on success, false on failure
 */
static bool createVfInternal(SriovConfigTransaction &txn, const std::string &drmPath, const std::string &sriovAdminPath,
							 const std::string &bdfAddress, uint32_t numVfs, const std::vector<uint64_t> &lmem,
							 const std::vector<uint64_t> &currentLmem, bool isIGPU, std::vector<uint64_t> &actualLmem)
{
	const std::string devicePathString = std::string("/sys/class/drm/") + drmPath + "/device";
	const size_t provisioningStart = txn.mark();
	bool provisioned = false;

	if (!sriovAdminPath.empty()) {
		provisioned = provisionVfsSysfs(txn, sriovAdminPath, numVfs, lmem, currentLmem, isIGPU);
		if (!provisioned) {
			// Undo the partial sysfs provisioning so the debugfs attempt starts from a clean state
			const std::string reason = describeFailedWrite(txn);
			INFO("sriov_admin provisioning failed ({}), falling back to debugfs\n", reason.c_str());
			if (!txn.rollbackTo(provisioningStart)) {
				// The device is in an unknown state: give up and undo the caller's changes too
				std::vector<std::string> unrestored = txn.unrestoredPaths();
				txn.rollback();
				unrestored.insert(unrestored.end(), txn.unrestoredPaths().begin(), txn.unrestoredPaths().end());
				reportIncompleteRollback(unrestored, bdfAddress, reason);
				return false;
			}
		}
	}

	if (!provisioned && !provisionVfsDebugfs(txn, bdfAddress, numVfs, lmem, currentLmem, isIGPU)) {
		rollbackAndReport(txn, bdfAddress,
						  txn.failedPath().empty() ? "debugfs SR-IOV resources are unavailable"
												   : describeFailedWrite(txn));
		return false;
	}

	if (!isIGPU && lmem.empty()) {
		restoreAutoProvisioning(bdfAddress);
	}

	if (!txn.set(devicePathString + "/sriov_drivers_autoprobe", "0")) {
		rollbackAndReport(txn, bdfAddress, describeFailedWrite(txn));
		return false;
	}

	const std::string numVfsPath = devicePathString + "/sriov_numvfs";
	const int error = writeFile(numVfsPath, std::to_string(numVfs));
	if (error != 0) {
		rollbackAndReport(txn, bdfAddress,
						  "the driver refused to enable " + std::to_string(numVfs) + " VFs" +
							  (error != 0 ? ": " + std::string(strerror(error)) : std::string()));
		return false;
	}

	std::string enabledVfs;
	if (readFile(numVfsPath, enabledVfs) != 0 || enabledVfs != std::to_string(numVfs)) {
		writeFile(numVfsPath, "0");
		rollbackAndReport(txn, bdfAddress,
						  "expected " + std::to_string(numVfs) + " VFs to be enabled but sriov_numvfs reads '" +
							  enabledVfs + "'");
		return false;
	}

	actualLmem.clear();
	std::string reason;
	if (!isIGPU && !readBackVfLmem(sriovAdminPath, bdfAddress, numVfs, actualLmem, reason)) {
		// Disabling the VFs releases their LMEM; the rollback then restores the rest
		writeFile(numVfsPath, "0");
		rollbackAndReport(txn, bdfAddress, reason);
		actualLmem.clear();
		return false;
	}
	return true;
}

/**
 * @brief Load SRIOV-related data and calculate available resources
 *
 * Reads current SRIOV resource availability from debugfs and updates the
 * DeviceSriovInfo structure with free/spare resource counts for LMEM, GGTT,
 * doorbells, and contexts.
 *
 * @param[in,out] data Pointer to DeviceSriovInfo structure to populate with resource information
 * @return bool true on success, false if unable to read resource files
 */
static bool loadSriovData(DeviceSriovInfo *data)
{
	std::string lmem, ggtt, doorbell, context;
	std::string debugfsPath = std::string("/sys/kernel/debug/dri/") + data->bdfAddress;
	data->lmemSizeFree = getFreeLmemSize(debugfsPath);

	std::string pfIovPath = debugfsPath + "/gt" + std::to_string(0) + "/pf/";
	if (data->isIGPU) {
		lmem = "0";
		std::ifstream lmemFile(pfIovPath + "lmem_spare");
		if (lmemFile.is_open()) {
			std::string tmp;
			if (std::getline(lmemFile, tmp) && !tmp.empty()) {
				lmem = tmp;
			}
		}
	} else if (readFile(pfIovPath + "lmem_spare", lmem) != 0) {
		return false;
	}
	if (readFile(pfIovPath + "ggtt_spare", ggtt) != 0) {
		return false;
	}
	if (readFile(pfIovPath + "doorbells_spare", doorbell) != 0) {
		return false;
	}
	if (readFile(pfIovPath + "contexts_spare", context) != 0) {
		return false;
	}
	const uint64_t lmemValue = std::stoul(lmem);
	data->lmemSizeFree = (data->lmemSizeFree >= lmemValue) ? (data->lmemSizeFree - lmemValue) : 0;
	data->ggttSizeFree += std::stoul(ggtt);
	data->contextFree += static_cast<uint32_t>(std::stoul(context));
	data->doorbellFree += static_cast<uint32_t>(std::stoul(doorbell));
	DBG("   lmemSizeFree: {}\n   ggttSizeFree: {}\n   contextFree: {}\n   doorbellFree: {}\n", data->lmemSizeFree,
		data->ggttSizeFree, data->contextFree, data->doorbellFree);

	return true;
}

/**
 * @brief Extract card name from DRM path
 *
 * Parses the DRM device path to extract the card name (e.g., "card0").
 *
 * @param[in] drmPath Full DRM device path (e.g., "/dev/dri/card0")
 * @return std::string Extracted card name
 */
static std::string getCardNameFromDrmPath(const std::string &drmPath)
{
	size_t lastSlash = drmPath.find_last_of('/');
	// Extract card name from drmPath (e.g., "/dev/dri/card1" -> "card1")
	if (lastSlash != std::string::npos && lastSlash + 1 < drmPath.length()) {
		return drmPath.substr(lastSlash + 1);
	} else {
		// Fallback: use the entire drmPath if parsing fails
		return drmPath;
	}
}

/**
 * @brief Create SRIOV Virtual Functions on Linux platform
 *
 * Main entry point for VF creation. Validates the device supports SRIOV,
 * reads configuration, checks resource availability, and creates the
 * requested number of Virtual Functions with appropriate resource allocation.
 * On a discrete GPU, LMEM still reserved for VFs beyond the requested count is
 * released first (and restored if creation fails).
 *
 * @param[in,out] di Pointer to DeviceSriovInfo structure containing device
 *                      information including BDF address, DRM path, and VF requirements.
 *                      On success, vGpuMemorySizes holds the LMEM each VF was given.
 * @return int 0 on success, -1 on failure
 */
int linCreateVFs(DeviceSriovInfo *di)
{
	TRACING();
	std::string numVfsString;
	std::string numVfsPath;
	std::string cardName = getCardNameFromDrmPath(di->drmPath);

	DBG("Creating {} VFs\n", di->vGpuNumber);

	const bool sriovDataLoaded = loadSriovData(di);
	if (!sriovDataLoaded) {
		if (!di->isIGPU) {
			ERR("Failed to load SRIOV data. Is this system in SRIOV mode?\n");
			return -1;
		} else {
			DBG("SR-IOV resource telemetry unavailable; continuing with minimal VF creation checks.\n");
		}
	}

	numVfsPath = "/sys/class/drm/" + cardName + "/device/sriov_numvfs";
	if (readFile(numVfsPath, numVfsString) != 0) {
		return -1;
	}

	const int currentNumVfs = std::stoi(numVfsString);
	if (currentNumVfs > 0) {
		ERR("{} virtual GPUs are already enabled on {}. Remove them (vgpu -r) before creating {} new ones.\n",
			currentNumVfs, di->bdfAddress.c_str(), di->vGpuNumber);
		return -1;
	}

	// Query a specific PCI device by BDF for SRIOV info
	PciDeviceInfo info = {};
	if (di->isIGPU) {
		std::string totalVfsString;
		const std::string totalVfsPath = "/sys/bus/pci/devices/" + di->bdfAddress + "/sriov_totalvfs";
		if (readFile(totalVfsPath, totalVfsString) == 0) {
			const int totalVfs = std::stoi(totalVfsString);
			if (di->vGpuNumber == 0 || static_cast<int>(di->vGpuNumber) > totalVfs) {
				ERR("Number of VFs specified ({}) out of range. Maximum permitted for this device is {}\n",
					di->vGpuNumber, totalVfs);
				return -1;
			}
		}
	} else {
		info = queryPciDeviceByBdf(di->bdfAddress);
		if (info.valid) {
			if (info.isSriovCapable) {
				if (di->vGpuNumber == 0 || di->vGpuNumber > info.totalVFs) {
					ERR("Number of VFs specified ({}) are out of range. Total permitted for this device is {}\n",
						di->vGpuNumber, info.totalVFs);
					return -1;
				}
			} else {
				ERR("Device does not support SRIOV\n");
				return -1;
			}
		}
	}

	const std::string sriovAdminPath = getSriovAdminPath(cardName);
	SriovConfigTransaction txn;
	std::vector<uint64_t> currentLmem;
	if (!di->isIGPU) {
		// An empty list lets the driver size the VFs; otherwise there is one size per VF
		if (!di->vGpuMemorySizes.empty() && di->vGpuMemorySizes.size() != di->vGpuNumber) {
			ERR("Expected {} memory sizes for {} VFs, got {}\n", di->vGpuNumber, di->vGpuNumber,
				di->vGpuMemorySizes.size());
			return -1;
		}

		uint32_t totalVfs = info.valid ? info.totalVFs : 0;
		std::string totalVfsString;
		if (totalVfs == 0 &&
			readFile("/sys/bus/pci/devices/" + di->bdfAddress + "/sriov_totalvfs", totalVfsString) == 0) {
			try {
				totalVfs = static_cast<uint32_t>(std::stoul(totalVfsString));
			} catch (const std::exception &) {
				totalVfs = 0;
			}
		}
		if (totalVfs == 0) {
			// Without the VF count the unused VFs cannot be found, so memory they hold stays reserved
			ERR("Warning: could not read the number of VFs {} supports. Device memory still reserved for "
				"VFs beyond VF{} is not released.\n",
				di->bdfAddress.c_str(), di->vGpuNumber);
		}
		if (!releaseUnusedVfLmem(txn, sriovAdminPath, di->bdfAddress, di->vGpuNumber + 1, totalVfs)) {
			rollbackAndReport(txn, di->bdfAddress,
							  "could not release device memory reserved for unused VFs: " + describeFailedWrite(txn));
			return -1;
		}

		// Only requested sizes need a budget: without them the driver sizes the VFs itself
		if (di->vGpuMemorySizes.empty()) {
			currentLmem = readVfLmemQuotas(sriovAdminPath, di->bdfAddress, di->vGpuNumber);
		} else {
			uint64_t budget = 0;
			if (!readVfLmemBudget(di->bdfAddress, sriovAdminPath, di->vGpuNumber, budget, currentLmem)) {
				if (!txn.rollback()) {
					reportIncompleteRollback(txn.unrestoredPaths(), di->bdfAddress, "free device memory is unreadable");
				}
				return -1;
			}

			std::string budgetError;
			if (!checkVfLmemBudget(di->vGpuMemorySizes, budget, budgetError)) {
				ERR("{}\n", budgetError.c_str());
				if (!txn.rollback()) {
					reportIncompleteRollback(txn.unrestoredPaths(), di->bdfAddress, budgetError);
				}
				return -1;
			}
		}
	}

	std::vector<uint64_t> actualLmem;
	if (!createVfInternal(txn, cardName, sriovAdminPath, di->bdfAddress, di->vGpuNumber, di->vGpuMemorySizes,
						  currentLmem, di->isIGPU, actualLmem)) {
		return -1;
	}
	if (!di->isIGPU) {
		di->vGpuMemorySizes = actualLmem;
	}
	return 0;
}

/**
 * @brief Remove all Virtual Functions from a SRIOV device
 *
 * Disables all VFs by setting sriov_numvfs to 0, which automatically
 * deallocates all VF resources and makes them available to the PF again.
 *
 * @param[in] devInfo Pointer to DeviceSriovInfo structure containing device information
 * @return int 0 on success, -1 on failure
 */
int removeAllVFs(DeviceSriovInfo *devInfo)
{
	TRACING();
	std::stringstream numvfsPath;
	std::string numVfsString;
	const std::string drmPath = devInfo->drmPath.empty() ? getDrmPath(devInfo->bdfAddress) : devInfo->drmPath;
	std::string cardName = getCardNameFromDrmPath(drmPath);

	// Disable all VFs by setting sriov_numvfs to 0
	numvfsPath << "/sys/bus/pci/devices/" << devInfo->bdfAddress << "/sriov_numvfs";
	if (readFile(numvfsPath.str(), numVfsString) != 0) {
		return -1;
	}
	if (getSriovAdminPath(cardName).empty()) {
		const int numVfs = std::stoi(numVfsString);
		const std::string debugfsPath = "/sys/kernel/debug/dri/" + devInfo->bdfAddress + "/gt0";
		for (int vfNum = 1; vfNum <= numVfs; vfNum++) {
			const std::string vfDebugfsPath = debugfsPath + "/vf" + std::to_string(vfNum);
			if (writeFile(vfDebugfsPath + "/lmem_quota", "0") != 0 ||
				writeFile(vfDebugfsPath + "/ggtt_quota", "0") != 0) {
				return -1;
			}
		}
	}
	if (writeFile(numvfsPath.str(), "0") != 0) {
		return -1;
	}

	return 0;
}

/**
 * @brief List all SRIOV Virtual Functions for a device
 *
 * Enumerates the Physical Function and its associated Virtual Functions,
 * retrieving their BDF addresses and resource allocations.
 *
 * @param[in] di Pointer to DeviceSriovInfo structure containing device information
 * @param[out] result Reference to vector to populate with DeviceSriovInfo for each VF
 * @return int 0 on success, -1 on failure
 */
int linListVFs(DeviceSriovInfo *di, std::vector<DeviceSriovInfo> &result)
{
	TRACING();
	std::string numVfsString;
	std::string cardName = getCardNameFromDrmPath(di->drmPath);
	std::string devicePath = std::string("/sys/class/drm/") + cardName;
	std::string sriovAdminPath = getSriovAdminPath(cardName);
	std::stringstream numvfsPath;
	const std::string gtNum = std::to_string(0); // Assuming single GT (gt0)
	int numVfs = 0;

	if (!di->isIGPU && !loadSriovData(di)) {
		ERR("Failed to load SRIOV data for listing VFs. Check: debugfs mounted, SR-IOV enabled, sufficient "
			"privileges.\n");
		return -1;
	}

	DBG("device Path: {}\n", devicePath.c_str());
	numvfsPath << "/sys/bus/pci/devices/" << di->bdfAddress << "/sriov_numvfs";
	if (readFile(numvfsPath.str(), numVfsString) != 0) {
		return -1;
	}

	try {
		numVfs = std::stoi(numVfsString);
	} catch (std::invalid_argument &) {
		return -1;
	}
	DBG("{} VFs detected.", numVfs);
	std::string debugfsPath = std::string("/sys/kernel/debug/dri/") + di->bdfAddress;
	/*
	 *  Put PF info into index 0, and VF1..n into index 1..n respectively
	 */
	for (int functionIndex = 0; functionIndex <= numVfs; functionIndex++) {
		std::string lmemString, ueventPath;
		std::vector<std::string> lmemPaths;
		DeviceSriovInfo info = {};

		// The sriov_admin directory may exist without per-VF vram_quota entries, so
		// fall back to the debugfs quota when the sysfs one cannot be read.
		if (functionIndex == 0) {
			lmemPaths.push_back(debugfsPath + "/gt" + gtNum + "/pf/" + "lmem_spare");
		} else {
			if (!sriovAdminPath.empty()) {
				lmemPaths.push_back(sriovAdminPath + "/vf" + std::to_string(functionIndex) + "/profile/vram_quota");
			}
			lmemPaths.push_back(debugfsPath + "/gt" + gtNum + "/vf" + std::to_string(functionIndex) + "/lmem_quota");
		}

		// iGPU platforms may not expose LMEM quota. Default to 0 unless a value is readable.
		lmemString = "0";
		bool lmemRead = false;
		for (const auto &lmemPath : lmemPaths) {
			std::ifstream lmemFile(lmemPath);
			if (!lmemFile.is_open()) {
				DBG("Unable to open LMEM quota {}\n", lmemPath.c_str());
				continue;
			}
			std::string tmp;
			if (!std::getline(lmemFile, tmp) || tmp.empty()) {
				DBG("Unable to read LMEM quota {}\n", lmemPath.c_str());
				continue;
			}
			lmemString = tmp;
			lmemRead = true;
			break;
		}
		if (!lmemRead && !di->isIGPU) {
			ERR("Failed to read LMEM quota for function {}: {}\n", functionIndex, lmemPaths.back().c_str());
			return -1;
		}
		info.functionType = (functionIndex == 0) ? DEVICE_FUNCTION_TYPE_PHYSICAL : DEVICE_FUNCTION_TYPE_VIRTUAL;
		info.vGpuNumber = static_cast<uint32_t>(functionIndex);
		info.vGpuMemorySize = std::stoul(lmemString);

		if (functionIndex == 0) {
			ueventPath = devicePath + "/device/uevent";
		} else {
			ueventPath = devicePath + "/device/virtfn" + std::to_string(functionIndex - 1) + "/uevent";
		}

		std::ifstream ifs(ueventPath);
		std::string line;
		while (std::getline(ifs, line)) {
			if (line.length() >= MAX_PATH) {
				ERR("Invalid line length in {}", ueventPath.c_str());
				return -1;
			}
			char bdfBuffer[MAX_PATH] = {0};
			// sscanf is required for PCI_SLOT_NAME parsing
			// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
			sscanf(line.c_str(), "PCI_SLOT_NAME=%s", bdfBuffer);
			if (bdfBuffer[0] != 0) {
				info.bdfAddress = bdfBuffer;
				DBG("BDF Address: {}\n", bdfBuffer);
				break;
			}
		}
		result.push_back(info);
	}
	return 0;
}

/**
 * @brief Check if the CPU supports Intel VT-x (VMX) virtualization
 *
 * Reads /proc/cpuinfo to determine if the "vmx" (Intel VT-x) or "svm"
 * (AMD-V) flag is present, indicating support for hardware virtualization.
 *
 * @return bool true if VMX/SVM is supported, false otherwise
 */
bool isVmxSupported()
{
	std::ifstream cpuinfo("/proc/cpuinfo");
	std::string line;

	while (std::getline(cpuinfo, line)) {
		if (line.find("flags") == 0) { // Line starts with "flags"
			return line.find(" vmx ") != std::string::npos || line.find(" vmx\t") != std::string::npos ||
				   line.find(" svm ") != std::string::npos || line.find(" svm\t") != std::string::npos;
		}
	}
	return false;
}

/**
 * @brief Check if an IOMMU device is present on the system
 *
 * Scans the /sys/class/iommu directory to see if any IOMMU instances
 * are listed, indicating that IOMMU is enabled on the system.
 *
 * @return bool true if an IOMMU device is found, false otherwise
 */
bool isIommuSupported()
{
	DIR *dir;
	struct dirent *ent;
	bool result = false;
	/*
	 *   The devices managed by IOMMU will be listed here: /sys/class/iommu/<iommu instance>/devices
	 *   So /sys/class/iommu/ non-empty means IOMMU enabled.
	 *   https://www.kernel.org/doc/Documentation/ABI/testing/sysfs-class-iommu
	 */
	if ((dir = opendir(std::string("/sys/class/iommu").c_str())) != NULL) {
		while ((ent = readdir(dir)) != NULL) {
			if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
				result = true;
				break;
			}
		}
		closedir(dir);
	} else {
		ERR("Failed to open directory /sys/class/iommu\n");
	}
	return result;
}

/**
 * @brief Check if SRIOV is supported on the specified device
 *
 * Reads the sriov_totalvfs sysfs file to determine if the device
 * supports SRIOV by checking if the total number of VFs is greater than zero.
 *
 * @param[in] di Pointer to DeviceSriovInfo structure containing device information
 * @return bool true if SRIOV is supported, false otherwise
 */
bool isSriovSupported(DeviceSriovInfo *di)
{
	TRACING();
	std::string numVfsString;
	std::stringstream numvfsPath;

	numvfsPath << "/sys/bus/pci/devices/" << di->bdfAddress << "/sriov_totalvfs";
	if (readFile(numvfsPath.str(), numVfsString) != 0) {
		return false;
	}

	return std::stoi(numVfsString) > 0 ? true : false;
}
