/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include <os.h>
#include "process_platform.h"
#include "progress_block.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <debug.h>
#include "utility/logger/logger.h"
#include <fcntl.h>
#include <filesystem>
#include "utility/compat/format.h"
#include <fstream>
#include <grp.h>
#include <iostream>
#include <pwd.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <system_error>
#include <sys/wait.h>
#include <syncstream>
#include <termios.h>
#include <unistd.h>
#include <vector>

#include "lin.h"
#include "terminal.h"
#include "pci_database.h"
#include "pci_sysfs.h"
#include "dmi_reader.h"
#include "bdf.h"

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include <hwloc.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/**
 * @brief A class to encapsulate the result of executing a system command
 *
 * This class stores both the output and exit status of a system command
 * execution, providing a clean interface to access command results.
 * It's used by the execCommand function to return structured results.
 */

/**
 * @brief Execute a system command and capture its output
 *
 * Spawns /bin/sh -c to execute the command string via posix_spawn.
 * The shell is still in the execution path, so callers must ensure command
 * components are not derived from untrusted input. All current call sites
 * use hardcoded paths and hardware-derived values (hex BDF addresses).
 *
 * @param command The shell command string to execute
 * @return SystemCommandResult containing the command output and exit status
 */
SystemCommandResult execCommand(const std::string &command)
{
	std::array<int, 2> pipeFds{};
	if (pipe(pipeFds.data()) != 0) {
		return {"Failed to create pipe", -1};
	}

	posix_spawn_file_actions_t actions;
	const int initResult = posix_spawn_file_actions_init(&actions);
	int fileActionsResult = initResult;
	if (fileActionsResult == 0) {
		fileActionsResult = posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
	}
	if (fileActionsResult == 0) {
		fileActionsResult = posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDERR_FILENO);
	}
	if (fileActionsResult == 0) {
		fileActionsResult = posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
	}
	if (fileActionsResult == 0) {
		fileActionsResult = posix_spawn_file_actions_addclose(&actions, pipeFds[1]);
	}
	if (fileActionsResult != 0) {
		if (initResult == 0) {
			posix_spawn_file_actions_destroy(&actions);
		}
		close(pipeFds[0]);
		close(pipeFds[1]);
		return {"posix_spawn file actions setup failed", -1};
	}

	// posix_spawn requires a mutable argv array
	char shPath[] = "/bin/sh";
	char shFlag[] = "-c";
	std::string cmdCopy = command;
	char *argv[] = {shPath, shFlag, cmdCopy.data(), nullptr}; // NOLINT(cppcoreguidelines-avoid-c-arrays)

	pid_t pid = -1;
	const int spawnResult = posix_spawn(&pid, "/bin/sh", &actions, nullptr, argv, environ);
	posix_spawn_file_actions_destroy(&actions);

	close(pipeFds[1]);

	if (spawnResult != 0) {
		close(pipeFds[0]);
		return {"posix_spawn failed", -1};
	}

	std::string result;
	constexpr size_t kReadBufferSize = 65536;
	std::vector<char> buffer(kReadBufferSize);
	bool readError = false;
	while (true) {
		const ssize_t bytesRead = read(pipeFds[0], buffer.data(), buffer.size());
		if (bytesRead > 0) {
			result.append(buffer.data(), static_cast<size_t>(bytesRead));
		} else if (bytesRead == 0) {
			break;
		} else if (errno != EINTR) {
			// std::system_category() is thread safe, unlike strerror().
			ERR("read() failed during command execution: {}\n", std::system_category().message(errno));
			readError = true;
			break;
		}
	}
	close(pipeFds[0]);

	int status = 0;
	pid_t waitResult = -1;
	do {
		waitResult = waitpid(pid, &status, 0);
	} while (waitResult < 0 && errno == EINTR);
	if (waitResult < 0) {
		ERR("waitpid failed: {}\n", std::system_category().message(errno));
		return {result, -1};
	}
	const int exitcode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

	return {result, readError ? -1 : exitcode};
}

/**
 * @brief Gets a single character from standard input without echo
 *
 * This function reads a single character from standard input without waiting
 * for Enter and without echoing the character to the terminal. It temporarily
 * modifies terminal attributes to achieve this behavior.
 *
 * @return char The character read from standard input
 */
char getch()
{
	char buf = 0;
	struct termios old = {};
	if (tcgetattr(STDIN_FILENO, &old) < 0)
		perror("tcsetattr()");
	old.c_lflag &= ~ICANON;
	old.c_lflag &= ~ECHO;
	old.c_cc[VMIN] = 1;
	old.c_cc[VTIME] = 0;
	// Noted before the change, so a watchdog exit at any point after it restores the mode.
	noteRawInput(true);
	if (tcsetattr(STDIN_FILENO, TCSANOW, &old) < 0)
		perror("tcsetattr ICANON");
	if (read(STDIN_FILENO, &buf, 1) < 0)
		perror("read()");
	old.c_lflag |= ICANON;
	old.c_lflag |= ECHO;
	if (tcsetattr(STDIN_FILENO, TCSADRAIN, &old) < 0)
		perror("tcsetattr ~ICANON");
	noteRawInput(false);
	return buf;
}

/**
 * @brief Restores terminal settings to canonical mode with echo enabled
 *
 * This function ensures the terminal is returned to its normal state,
 * particularly useful after detaching input threads that may have left
 * the terminal in raw mode. Only operates on TTY devices.
 */
void restoreTerminal()
{
	if (isatty(STDIN_FILENO)) {
		struct termios term;
		if (tcgetattr(STDIN_FILENO, &term) == 0) {
			term.c_lflag |= ICANON | ECHO;
			tcsetattr(STDIN_FILENO, TCSANOW, &term);
		}
	}
}

/**
 * @brief Creates a new thread.
 *
 * @param thread Function pointer to the thread function.
 * @param args Arguments to pass to the thread function.
 * @return A pointer to the thread_id object representing the created thread.
 */
thread_id *create_thread(funcptr thread, void *args)
{
	pthread_t threadHdl;
	pthread_create(&threadHdl, NULL, thread, args);

	DBG("{}: thread handle is {}\n", __func__, threadHdl);
	thread_id *newThreadId = new thread_id(threadHdl);
	return newThreadId;
}

/**
 * @brief Waits for the specified thread to complete.
 *
 * @param tid Pointer to the thread_id object representing the thread to wait for.
 */
void wait_for_thread(thread_id *tid)
{
	if (tid->ret_thread_uid()) {
		DBG("{}: thread handle is {}\n", __func__, tid->ret_thread_uid());
		pthread_join(tid->ret_thread_uid(), NULL);
		delete tid; // Clean up the thread_id object after waiting
	}
}

/**
 * @brief Checks if the current user has privilege to access XPUM resources
 *
 * This function verifies whether the current user has the necessary privileges
 * to access XPUM resources. It checks if the user is root or belongs to the
 * 'xpum' group, which grants the required permissions.
 *
 * @return bool True if user has privileges, false otherwise
 */
bool privilegeCheck()
{
	uid_t uid = getuid();
	if (uid == 0) {
		return true;
	}
	struct passwd *pw = getpwuid(uid);
	if (pw == NULL) {
		ERR("getpwuid error\n");
		return false;
	}
	int ngroups = 0;
	getgrouplist(pw->pw_name, pw->pw_gid, NULL, &ngroups);
	if (ngroups == 0) {
		return false;
	}
	std::vector<gid_t> groups(ngroups);
	int rc = getgrouplist(pw->pw_name, pw->pw_gid, groups.data(), &ngroups);
	if (rc < 0) {
		ERR("getgrouplist ngroups is too small\n");
		return false;
	}
	std::string xpumGrp("xpum");
	bool hasPrivilege = false;
	for (int i = 0; i < ngroups; i++) {
		struct group *gr = getgrgid(groups[i]);
		if (gr == NULL) {
			ERR("getgrgid error\n");
			return false;
		}
		std::string grpName(gr->gr_name);
		if (grpName == xpumGrp) {
			hasPrivilege = true;
		}
	}

	return hasPrivilege;
}

/**
 * @brief Retrieves the process name for a given process ID
 *
 * This function reads the command line information from the Linux /proc filesystem
 * to obtain the process name associated with the specified process ID. It provides
 * process identification capabilities for system monitoring and management operations.
 *
 * @param processId 32-bit unsigned integer representing the target process ID
 * @return std::string Process name if found, empty string if process not found or error occurs
 */
std::string getProcessName(uint32_t processId)
{
	std::string processName = "";
	std::ifstream pinfo;
	std::string path = xpum::compat::format("/proc/{}/cmdline", processId);
	pinfo.open(path);
	if (pinfo.is_open()) {
		std::getline(pinfo, processName);
		pinfo.close();
	}
	return processName;
}

/**
 * @brief Returns the process ID of the calling (current) process.
 *
 * @return uint32_t The current process ID.
 */
uint32_t getCurrentProcessId() { return static_cast<uint32_t>(getpid()); }

/**
 * @brief Generates a timestamp string for logging and diagnostic purposes
 *
 * This function creates a formatted timestamp string using the current system
 * time. It provides consistent time formatting for logging, debugging, and
 * diagnostic operations throughout the XPUM system.
 *
 * @return std::string Formatted timestamp string representing current system time
 */
std::string timestamp()
{
	std::string timestampStr = "";
	time_t now;
	struct tm *timeInfo;

	// Get current time in seconds since the epoch
	now = time(NULL);

	timeInfo = localtime(&now);
	if (timeInfo == NULL) {
		ERR("localtime failed\n");
		return timestampStr;
	}

	struct timeval tv;
	if (gettimeofday(&tv, NULL) == -1) {
		ERR("gettimeofday failed\n");
		return timestampStr;
	}
	timestampStr = xpum::compat::format("{:02d}:{:02d}:{:02d}.{:03d}", timeInfo->tm_hour, timeInfo->tm_min,
										timeInfo->tm_sec, (int)tv.tv_usec / 1000);
	return timestampStr;
}

/**
 * @brief Reads a line from a sysfs file for a given PCI device
 *
 * This function constructs a path to a sysfs file for a specific PCI device
 * using the Bus:Device:Function (BDF) address and a suffix, then reads the
 * first line from that file. It provides generic sysfs access capabilities
 * for PCI device information retrieval.
 *
 * @param bdf String containing the PCI Bus:Device:Function address
 * @param suffix String containing the sysfs file suffix to append to the device path
 * @return std::string Content of the first line from the sysfs file, empty string if file cannot be read
 */
std::string getSysfsLine(const std::string &bdf, const std::string &suffix)
{
	TRACING();
	if (!isValidBdf(bdf)) {
		ERR("Rejecting suspicious BDF address: {}\n", bdf.c_str());
		return "";
	}
	std::string affinity = "";
	std::ifstream infile;
	std::string file = std::string("/sys/bus/pci/devices/") + bdf + suffix;

	infile.open(file.data());
	if (infile.is_open()) {
		std::getline(infile, affinity);
	}

	infile.close();
	return affinity;
}

/**
 * @brief Retrieves the local CPU affinity mask for a PCI device
 *
 * This function reads the local_cpus sysfs attribute for a given PCI device,
 * which contains a CPU affinity mask indicating which CPUs are local to the
 * device. It provides NUMA topology information for optimal CPU-device affinity.
 *
 * @param bdf String containing the PCI Bus:Device:Function address
 * @return std::string CPU affinity mask as hexadecimal string, empty string if not available
 */
std::string getLocalCpus(const std::string &bdf)
{
	TRACING();
	return getSysfsLine(bdf, "/local_cpus");
}

/**
 * @brief Retrieves the local CPU list for a PCI device
 *
 * This function reads the local_cpulist sysfs attribute for a given PCI device,
 * which contains a human-readable list of CPU IDs that are local to the device.
 * It provides NUMA topology information in a more readable format than the CPU mask.
 *
 * @param bdf String containing the PCI Bus:Device:Function address
 * @return std::string Comma-separated list of local CPU IDs, empty string if not available
 */
std::string getCpuList(const std::string &bdf)
{
	TRACING();
	return getSysfsLine(bdf, "/local_cpulist");
}

/**
 * @brief Checks if a hardware object represents a PCIe switch device
 *
 * This function determines whether the given hwloc object represents a PCIe switch
 * by looking up its vendor ID and device ID in the PCI device database. PCIe switches
 * are used to expand the number of PCIe slots and enable complex topologies.
 *
 * @param obj Hardware locality object representing a PCI device
 * @return bool True if the object represents a PCIe switch device, false otherwise
 */
bool isSwitchDevice(hwloc_obj_t obj)
{
	int vendorId = obj->attr->pcidev.vendor_id;
	int deviceId = obj->attr->pcidev.device_id;
	const PcieDevice *pDevice = PciDatabase::instance().getDevice(vendorId, deviceId);
	return (pDevice != nullptr);
}

/**
 * @brief Counts the number of PCIe switches in the path to a device
 *
 * This function traverses the hardware topology hierarchy from a given PCI device
 * up to the root complex, counting the number of PCIe switches encountered along
 * the path. It helps determine the complexity of the device's connectivity path.
 *
 * @param pcidev Hardware locality object representing the target PCI device
 * @return int Number of PCIe switches between the device and root complex
 */
int getSwitchCount(hwloc_obj_t pcidev)
{
	hwloc_obj_t obj = pcidev->parent;
	int count = 0;
	uint32_t preVendorId = -1, preDeviceId = -1;
	while (obj != nullptr) {
		if (obj->type == HWLOC_OBJ_BRIDGE) {
			/* only host->pci and pci->pci bridge supported so far */
			if (obj->attr->bridge.upstream_type == HWLOC_OBJ_BRIDGE_HOST) {
				assert(obj->attr->bridge.downstream_type == HWLOC_OBJ_BRIDGE_PCI);
				obj = obj->parent;
				continue;
			} else {
				assert(obj->attr->bridge.upstream_type == HWLOC_OBJ_BRIDGE_PCI);
				assert(obj->attr->bridge.downstream_type == HWLOC_OBJ_BRIDGE_PCI);

				if (preVendorId == obj->attr->bridge.upstream.pci.vendor_id &&
					preDeviceId == obj->attr->bridge.upstream.pci.device_id) {
					obj = obj->parent;
					continue;
				}
				if (isSwitchDevice(obj)) {
					preVendorId = obj->attr->bridge.upstream.pci.vendor_id;
					preDeviceId = obj->attr->bridge.upstream.pci.device_id;
					count++;
					DBG("Found Switch count {}.\n", count);
				}
			}
		} else {
			DBG("Unknown hwloc-obj type  {}.\n", obj->type);
		}
		obj = obj->parent;
	}
	return count;
}

/**
 * @brief Converts a hardware object's PCI information to a BDF string representation
 *
 * This function extracts the PCI Bus:Device:Function (BDF) information from a
 * hardware locality object and formats it as a standardized string in the format
 * "DDDD:BB:DD.F" where D=domain, B=bus, D=device, F=function (all in hexadecimal).
 *
 * @param obj Hardware locality object containing PCI device information
 * @return std::string Formatted BDF string representation
 */
std::string pci2RegxString(hwloc_obj_t obj)
{
	std::ostringstream os;
	os << std::setfill('0') << std::setw(4) << std::hex << (uint32_t)obj->attr->pcidev.domain << std::string(":")
	   << std::setw(2) << (uint32_t)obj->attr->pcidev.bus << std::string(":") << std::setw(2)
	   << (uint32_t)obj->attr->pcidev.dev << std::string(".") << (uint32_t)obj->attr->pcidev.func;
	return os.str();
}

/**
 * @brief Finds the sysfs device path for a given BDF address
 *
 * This function searches the Linux sysfs filesystem (/sys/devices) to locate
 * the device directory corresponding to a specific PCI Bus:Device:Function address.
 * It performs a recursive search through the device hierarchy to find the matching path.
 *
 * @param bdf_address String containing the PCI BDF address to search for
 * @return std::string Full path to the device directory in sysfs, empty string if not found
 */
std::string getDevicePath(const std::string &bdfAddress)
{
	std::string result;
	namespace stdfs = std::filesystem;

	try {
		for (stdfs::recursive_directory_iterator iter{"/sys/devices", stdfs::directory_options::skip_permission_denied};
			 iter != stdfs::recursive_directory_iterator{}; ++iter) {
			// Match on the exact path component, not a substring, to prevent
			// partial BDF collisions (e.g. "0000:02:00.0" vs "0000:02:00.00")
			if (stdfs::is_directory(*iter) && iter->path().filename().string() == bdfAddress) {
				result = iter->path().string();
				break;
			}
		}
	} catch (const stdfs::filesystem_error &e) {
		ERR("Error searching /sys/devices for {}: {}\n", bdfAddress.c_str(), e.what());
	}

	return result;
}

/**
 * @brief Retrieves the device path for the first PCIe switch in the topology
 *
 * This function traverses the hardware topology hierarchy from a given PCI device
 * up towards the root complex and finds the sysfs device path for the first PCIe
 * switch encountered. This is useful for accessing switch-specific information
 * and configuration.
 *
 * @param par_obj Hardware locality object representing the starting PCI device
 * @param switchDevicePath Pointer to string where the switch device path will be stored
 */
void getSwitchDevicePath(hwloc_obj_t parObj, std::string *switchDevicePath)
{
	hwloc_obj_t obj = parObj->parent;
	uint32_t preVendorId = -1, preDeviceId = -1;
	while (obj != nullptr) {
		if (obj->type == HWLOC_OBJ_BRIDGE) {
			/* only host->pci and pci->pci bridge supported so far */
			if (obj->attr->bridge.upstream_type == HWLOC_OBJ_BRIDGE_HOST) {
				assert(obj->attr->bridge.downstream_type == HWLOC_OBJ_BRIDGE_PCI);
				obj = obj->parent;
				continue;
			} else {
				assert(obj->attr->bridge.upstream_type == HWLOC_OBJ_BRIDGE_PCI);
				assert(obj->attr->bridge.downstream_type == HWLOC_OBJ_BRIDGE_PCI);
				if (preVendorId == obj->attr->bridge.upstream.pci.vendor_id &&
					preDeviceId == obj->attr->bridge.upstream.pci.device_id) {
					obj = obj->parent;
					continue;
				}
				if (isSwitchDevice(obj)) {
					preVendorId = obj->attr->bridge.upstream.pci.vendor_id;
					preDeviceId = obj->attr->bridge.upstream.pci.device_id;
					std::string address = pci2RegxString(obj);
					if (address.length() > 0) {
						std::string path = getDevicePath(address);
						if (path.length() > 0) {
							*switchDevicePath = path;
						}
					}
				}
			}
		} else {
			ERR("Unknown hwloc-obj type  {}.\n", obj->type);
		}
		obj = obj->parent;
	}
}

// PCI Express Capability structure fields (PCI Express Base Specification). Offsets are
// relative to the start of the capability, which lives in the legacy capability list
// within the first 256 bytes -- not in the 4 KiB extended region, whose separate 16-bit
// ID space uses 0x10 for SR-IOV.
static constexpr uint8_t PCI_CAP_ID_EXP = 0x10;		   // PCI Express Capability ID
static constexpr uint8_t PCI_EXP_FLAGS_OFFSET = 0x02;  // PCI Express Capabilities Register
static constexpr uint16_t PCI_EXP_FLAGS_VERS = 0x000F; // Capability Version field (bits 3:0)
static constexpr uint16_t PCI_EXP_FLAGS_TYPE = 0x00F0; // Device/Port Type field (bits 7:4)
static constexpr uint8_t PCI_EXP_TYPE_SHIFT = 4;	   // Right-shift to extract the type
static constexpr uint8_t PCI_EXP_TYPE_UPSTREAM = 0x5;  // Upstream Port of a PCIe Switch

// Capabilities may only live in 0x40-0xFF; below that is the standard config header.
static constexpr uint8_t PCI_CAP_LIST_MIN_OFFSET = 0x40;

// PCI sysfs max_link_width when a device has no valid PCIe Link Capabilities width
static constexpr int PCIE_LINK_WIDTH_UNKNOWN = 0xFF;

// True if a raw (unmasked) capability pointer could name a real capability. Rejects
// pointers into the config header and 0xFF (an aborted read). Zero is excluded here
// because it is the spec's end-of-list terminator, which callers handle separately.
static bool isPlausibleCapPtr(uint8_t capPtr) { return capPtr >= PCI_CAP_LIST_MIN_OFFSET && capPtr != 0xFF; }

// Negative results of readPciePortType(), kept distinct because they demand different
// handling: no PCIe capability means definitively not a switch, whereas unreadable means
// unclassifiable, so the caller must fall back to the PCI ID database.
static constexpr int PCIE_PORT_TYPE_READ_ERROR = -1; // config space could not be read
static constexpr int PCIE_PORT_TYPE_NO_CAP = -2;	 // conventional PCI device, no PCIe capability

/**
 * @brief Reads the PCIe "Device/Port Type" for a PCI function from sysfs config space.
 *
 * Walks the legacy capability list (the 8-bit-ID chain rooted at offset 0x34, entirely
 * within the first 256 bytes) in @c /sys/bus/pci/devices/<bdf>/config to find the PCI
 * Express Capability, then returns its Device/Port Type field. Every PCIe function is
 * required to place that capability in this chain, so the 4 KiB extended region -- which
 * carries no Device/Port Type -- is not needed.
 *
 * This is the authoritative, vendor-independent way to classify a PCIe port:
 * 0x4 = root port, 0x5 = switch upstream port, 0x6 = switch downstream port,
 * 0x0/0x1 = endpoint, 0x7/0x8 = PCIe-to-PCI/PCI-to-PCIe bridge. It requires no
 * vendor/device ID database, so it recognizes any spec-conforming switch (Broadcom,
 * Intel, ...) without configuration updates.
 *
 * The capability normally sits beyond offset 0x40, and the kernel exposes only the first
 * 64 bytes to unprivileged readers, so expect @c PCIE_PORT_TYPE_READ_ERROR without
 * CAP_SYS_ADMIN.
 *
 * @param bdf BDF string of the PCI function (e.g. "0000:01:00.0").
 * @return The 4-bit Device/Port Type on success, @c PCIE_PORT_TYPE_NO_CAP if the device
 *         has no PCIe capability, or @c PCIE_PORT_TYPE_READ_ERROR if config space could
 *         not be read, its capability list is unusable, or the capabilities register
 *         holds an implausible value (all-ones or an invalid Capability Version).
 */
static int readPciePortType(const std::string &bdf)
{
	if (!isValidBdf(bdf)) {
		return PCIE_PORT_TYPE_READ_ERROR;
	}

	std::ifstream config("/sys/bus/pci/devices/" + bdf + "/config", std::ios::binary);
	if (!config) {
		return PCIE_PORT_TYPE_READ_ERROR;
	}

	uint8_t capPtr = 0;
	config.seekg(PCI_CAPABILITY_LIST);
	config.read(reinterpret_cast<char *>(&capPtr), sizeof(capPtr));
	if (!config) {
		return PCIE_PORT_TYPE_READ_ERROR;
	}
	if (capPtr == 0) {
		return PCIE_PORT_TYPE_NO_CAP; // declares no capabilities at all
	}
	if (!isPlausibleCapPtr(capPtr)) {
		DBG("readPciePortType: implausible capability pointer {:#04x} for {}\n", capPtr, bdf);
		return PCIE_PORT_TYPE_READ_ERROR;
	}
	capPtr &= 0xFC; // capability pointers are DWORD-aligned (bits 1:0 = 0)

	// A capability list can only occupy the 48 DWORD-aligned offsets in 0x40-0xFC, so one
	// 64-bit word tracks every offset already visited. Rejecting a repeat catches firmware
	// that chains backwards or in a cycle, and bounds the walk without a separate iteration
	// cap: each pass consumes one of the 48 bits, so the loop cannot run longer than that.
	uint64_t visited = 0;
	while (true) {
		const uint64_t visitedBit = 1ULL << ((capPtr - PCI_CAP_LIST_MIN_OFFSET) / 4);
		if ((visited & visitedBit) != 0) {
			DBG("readPciePortType: capability list of {} revisits offset {:#04x}\n", bdf, capPtr);
			return PCIE_PORT_TYPE_READ_ERROR;
		}
		visited |= visitedBit;

		uint8_t capId = 0;
		config.seekg(capPtr);
		config.read(reinterpret_cast<char *>(&capId), sizeof(capId));
		if (!config) {
			return PCIE_PORT_TYPE_READ_ERROR;
		}

		if (capId == PCI_CAP_ID_EXP) {
			uint16_t flags = 0; // config space is little-endian, matching x86 host order
			config.seekg(capPtr + PCI_EXP_FLAGS_OFFSET);
			config.read(reinterpret_cast<char *>(&flags), sizeof(flags));
			if (!config) {
				return PCIE_PORT_TYPE_READ_ERROR;
			}
			// All-ones means an aborted read (device removed mid-walk) and a zero
			// Capability Version is invalid, so the type bits are garbage either way --
			// 0x0000 would otherwise decode as a plausible-looking "endpoint".
			if (flags == 0xFFFF || (flags & PCI_EXP_FLAGS_VERS) == 0) {
				DBG("readPciePortType: implausible PCIe capabilities register {:#06x} for {}\n", flags, bdf);
				return PCIE_PORT_TYPE_READ_ERROR;
			}
			return (flags & PCI_EXP_FLAGS_TYPE) >> PCI_EXP_TYPE_SHIFT;
		}

		uint8_t nextPtr = 0;
		config.seekg(capPtr + 1);
		config.read(reinterpret_cast<char *>(&nextPtr), sizeof(nextPtr));
		if (!config) {
			return PCIE_PORT_TYPE_READ_ERROR;
		}
		if (nextPtr == 0) {
			// Walked the entire list without finding a PCI Express Capability.
			return PCIE_PORT_TYPE_NO_CAP;
		}
		if (!isPlausibleCapPtr(nextPtr)) {
			DBG("readPciePortType: implausible next-capability pointer {:#04x} for {}\n", nextPtr, bdf);
			return PCIE_PORT_TYPE_READ_ERROR;
		}
		capPtr = nextPtr & 0xFC;
	}
}

/**
 * @brief Counts PCIe switches between a device and the root complex using sysfs.
 *
 * Resolves the canonical sysfs path of @p gpuBdf and walks upward through its PCI
 * ancestors. Each ancestor whose PCIe Device/Port Type is "switch upstream port"
 * (0x5) marks exactly one physical switch: a switch presents a single upstream
 * port toward the root regardless of how many downstream ports it fans out to, so
 * counting upstream ports counts switches without double-counting.
 *
 * Fully dynamic — relies on the standardized PCIe capability structure rather than
 * a vendor/device ID database, so it recognizes any conforming switch without
 * configuration file updates.
 *
 * @param[in]  gpuBdf           BDF string of the GPU device.
 * @param[out] switchDevicePath Set to the sysfs path of the switch upstream port
 *                              closest to the GPU, if one is found. Left untouched
 *                              when its current value is not the "N/A" sentinel, and
 *                              when -1 is returned.
 * @return Number of PCIe switches in the path (>= 0), or -1 if the topology could not be
 *         classified: the sysfs path did not resolve, or an ancestor's port type was
 *         unreadable (typically without CAP_SYS_ADMIN). The caller must then fall back to
 *         the database method rather than treat the result as a count.
 */
static int countSwitchesDynamic(const std::string &gpuBdf, std::string *switchDevicePath)
{
	namespace fs = std::filesystem;

	if (!isValidBdf(gpuBdf)) {
		return -1;
	}

	std::error_code ec;
	fs::path realPath = fs::canonical("/sys/bus/pci/devices/" + gpuBdf, ec);
	if (ec) {
		DBG("countSwitchesDynamic: cannot resolve sysfs path for {}: {}\n", gpuBdf, ec.message());
		return -1;
	}

	int count = 0;
	// Local so that bailing out mid-walk leaves the caller's value untouched for the
	// fallback path, keeping the reported count and switch path consistent.
	std::string nearestSwitchPath;
	// Walk up through PCI ancestors until the parent is a PCI domain root
	// ("pciDDDD:BB"), i.e. we have passed the root port. A device on the root bus
	// (e.g. an iGPU) has no such ancestors and correctly counts 0.
	for (fs::path current = realPath.parent_path();
		 current.has_parent_path() && !current.filename().string().starts_with("pci");
		 current = current.parent_path()) {
		const std::string name = current.filename().string();
		if (!isValidBdf(name)) {
			continue;
		}
		const int portType = readPciePortType(name);
		if (portType == PCIE_PORT_TYPE_READ_ERROR) {
			// An unclassifiable ancestor may itself be a switch upstream port, so the count
			// would be too low. Defer to the database method instead.
			DBG("countSwitchesDynamic: cannot read PCIe port type of ancestor {} of {}\n", name, gpuBdf);
			return -1;
		}
		if (portType == PCI_EXP_TYPE_UPSTREAM) {
			++count;
			DBG("countSwitchesDynamic: switch upstream port {} (count {})\n", name, count);
			if (nearestSwitchPath.empty()) {
				nearestSwitchPath = current.string();
			}
		}
	}

	if (switchDevicePath != nullptr && *switchDevicePath == "N/A" && !nearestSwitchPath.empty()) {
		*switchDevicePath = nearestSwitchPath;
	}

	return count;
}

/**
 * @brief Analyzes system topology and counts PCIe switches for a specific device
 *
 * Primary path: dynamic detection that walks the device's sysfs ancestry and
 * classifies each bridge by its standardized PCIe Device/Port Type read from
 * config space (see countSwitchesDynamic). This is vendor-independent and needs
 * no PCI ID database.
 *
 * Fallback path (only when config space cannot be read): the legacy hwloc
 * traversal combined with the pci.ids/pci.conf switch-ID database.
 *
 * @param bdf BDF ID structure containing the PCI coordinates of the target device
 * @return int Number of PCIe switches in the path to the specified device
 */
int getTopology(bdfID bdf, std::string *switchDevicePath)
{
	// Build the canonical BDF string (DDDD:BB:DD.F) for sysfs lookups.
	const std::string bdfStr =
		xpum::compat::format("{:04x}:{:02x}:{:02x}.{:x}", bdf.domain, bdf.bus, bdf.device, bdf.function);

	// Primary: dynamic, database-free detection via PCIe port type in sysfs.
	const int dynamicCount = countSwitchesDynamic(bdfStr, switchDevicePath);
	if (dynamicCount >= 0) {
		return dynamicCount;
	}

	DBG("getTopology: dynamic detection unavailable for {}, falling back to PCI ID database\n", bdfStr);

	// Fallback: hwloc traversal + pci.ids/pci.conf database lookup.
	hwloc_topology_t topology;
	SETENV("HWLOC_COMPONENTS", "linux,stop");
	hwloc_topology_init(&topology);
	hwloc_topology_set_io_types_filter(topology, HWLOC_TYPE_FILTER_KEEP_ALL);
	hwloc_topology_load(topology);
	int switchCount = 0;

	// Get the first PCI device
	hwloc_obj_t pcidev = hwloc_get_next_pcidev(topology, nullptr);

	// Iterate over all PCI devices
	while (pcidev != nullptr) {

		if (pcidev->attr->pcidev.domain == bdf.domain && pcidev->attr->pcidev.bus == bdf.bus &&
			pcidev->attr->pcidev.dev == bdf.device && pcidev->attr->pcidev.func == bdf.function) {
			switchCount = getSwitchCount(pcidev);
			if (switchCount > 0) {
				getSwitchDevicePath(pcidev, switchDevicePath);
			}
			break;
		}

		// Get the next PCI device
		pcidev = hwloc_get_next_pcidev(topology, pcidev);
	}

	// Destroy the topology object
	hwloc_topology_destroy(topology);
	return switchCount;
}

/**
 * @brief Gets the DRM device path for a specific BDF
 *
 * This function searches the /sys/class/drm directory to find the DRM device
 * path that corresponds to the given PCI Bus:Device:Function (BDF) address.
 * It looks for DRM card entries and matches their associated PCI device to the
 * specified BDF.
 *
 * @param bdf BDF string (e.g., "0000:02:00.0")
 * @return std::string DRM device path (e.g., "/dev/dri/card0")
 */
std::string getDrmPath(const std::string &bdf)
{
	// Go through /sys/class/drm to find all card that do not have a '-'
	// in their names (e.g. card0, card1, etc.)
	std::string drmPath = "";
	try {
		for (const auto &entry : std::filesystem::directory_iterator("/sys/class/drm")) {
			std::string cardName = entry.path().filename().string();
			// cardName must start with "card"
			if (cardName.find("card") != 0) {
				continue;
			}
			// and cardName must not contain a '-'
			if (cardName.find('-') == std::string::npos) {
				// Found a card without a '-' in its name
				drmPath = entry.path().string();

				// Once found, go in this directory and get the basename of the "device" symlink
				std::string deviceLink = drmPath + "/device";
				if (std::filesystem::exists(deviceLink) && std::filesystem::is_symlink(deviceLink)) {
					std::string devicePath = std::filesystem::read_symlink(deviceLink).string();
					std::string deviceBdf = std::filesystem::path(devicePath).filename().string();
					if (deviceBdf == bdf) {
						// Return /dev/dri/cardX
						drmPath = "/dev/dri/" + cardName;
						return drmPath;
					}
				}
			}
		}
	} catch (const std::filesystem::filesystem_error &e) {
		// Handle filesystem errors (e.g. permission denied)
		ERR("Error accessing /sys/class/drm: {}\n", e.what());
	}

	return drmPath;
}

/**
 * @brief Sets the progress of a firmware update operation.
 *
 * This function updates the progress of a firmware update operation by printing
 * the progress to the console. It uses ANSI escape codes to control the cursor
 * position in the terminal.
 *
 * @param devIndex The device index.
 * @param lineNum The line number to update (1-based).
 * @param totalThreads The total number of threads (or steps) in the update process.
 * @param progress The current progress percentage (0-100).
 * @param label Optional text identifying what is being flashed, shown alongside the device index.
 *              Used when a single update flashes several images in sequence, so the progress bar
 *              restarting from 0% is attributable. Ignored when null.
 */
void setProgress(int devIndex, int lineNum, int totalThreads, uint32_t progress, const char *label)
{
	TRACING();
	std::lock_guard<std::mutex> lock(progressPrintMutex);
	progressRemember(devIndex, lineNum, totalThreads, progress, label);

	// Use std::osyncstream for thread-safe output (C++20)
	std::osyncstream syncOut(std::cout);

	// POSIX/Linux ANSI escape sequences
	// Save cursor position
	syncOut << "\033[s";
	// Move cursor up to the correct line
	// We need to move up (totalThreads - lineNum) lines
	int linesUp = totalThreads - lineNum;
	syncOut << "\033[" << linesUp << "A\r";
	// Erase the line before redrawing: a sequence of images flashed on one line restarts the bar
	// at 0%, and without this the bars drawn for the previous image would stay on screen.
	syncOut << "\033[2K";
	syncOut << progressLineText(devIndex, progress, label);
	// Restore cursor position
	syncOut << "\033[u";
	syncOut.flush();
}

/**
 * @brief Move the cursor to the first of the `lines` lines above it and blank them and what follows
 *
 * @param lines Number of lines of the progress bar block
 */
void progressClearBlock(int lines)
{
	std::cout << "\033[" << lines << "A\r\033[J";
	std::cout.flush();
}

/**
 * @brief Width of the terminal stdout writes to
 *
 * @return int Columns, or 0 when stdout is not a terminal
 */
int progressTerminalColumns()
{
	struct winsize ws = {};
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
		return ws.ws_col;
	}
	return 0;
}

/**
 * @brief Find a resource file using an explicit allow-list of search roots
 *
 * Searches the following locations in order; no other paths are ever tried:
 *   1. Relative to the current working directory  (in-tree / development builds)
 *   2. Relative to the running executable          (portable / staged installs)
 *   3. Under XPUM_DATA_DIR                         (package-manager installs;
 *                                                   compile-time constant injected
 *                                                   by Meson from datadir/xpum)
 *
 * The exe-relative candidate is canonicalised and checked for containment within
 * the exe directory so that symlinks in the resource tree cannot redirect reads
 * outside that directory.
 *
 * @param relativePath Relative path to the resource (e.g. "resources/config/pci.ids").
 *                     Must not contain ".." components intended to escape a search root.
 * @return Absolute path to the first matching file/directory, or "" if not found.
 *         Callers must treat an empty return as a hard failure.
 */
std::string findResourceFile(const std::string &relativePath)
{
	namespace fs = std::filesystem;
	std::error_code ec;

	// Reject absolute paths and any traversal component before touching the filesystem.
	if (relativePath.empty() || fs::path(relativePath).is_absolute()) {
		ERR("findResourceFile: relativePath must be a non-empty relative path: {}\n", relativePath.c_str());
		return "";
	}
	for (const auto &component : fs::path(relativePath)) {
		if (component == "..") {
			ERR("findResourceFile: relativePath contains traversal component: {}\n", relativePath.c_str());
			return "";
		}
	}

	// Explicit allow-list of search roots, tried in priority order.
	// If the resource files are not within these locations, they are
	// considered malicious and disregarded.
	// (1) and (2) allow for flexible deployment layouts, while (3) is intended
	// for standard release
	//
	//  1. Current working directory   — development / in-tree builds
	//  2. Executable-relative path    — portable / staged installs
	//  3. XPUM_DATA_DIR               — package-manager install (compile-time constant)

	// --- 1. CWD-relative ---
	fs::path cwdCandidate = fs::current_path(ec) / relativePath;
	if (!ec && fs::exists(cwdCandidate, ec) && !ec) {
		return cwdCandidate.string();
	}

	// --- 2. Exe-relative ---
	try {
		fs::path exeDir = fs::path(fs::read_symlink("/proc/self/exe")).parent_path();
		// operator/ normalises the path
		fs::path candidate = exeDir / relativePath;

		fs::path canonicalCandidate = fs::canonical(candidate, ec);
		fs::path canonicalExeDir = fs::canonical(exeDir, ec);
		if (!ec && fs::exists(canonicalCandidate, ec) && !ec) {
			auto [mismatch_it, _] =
				std::mismatch(canonicalExeDir.begin(), canonicalExeDir.end(), canonicalCandidate.begin());
			if (mismatch_it == canonicalExeDir.end()) {
				return canonicalCandidate.string();
			}
			ERR("findResourceFile: exe-relative path escapes exe directory: {}\n", canonicalCandidate.c_str());
		}
	} catch (...) {
		DBG("Could not read /proc/self/exe to determine executable path\n");
	}

	// --- 3. System data directory (set by Meson at build time) ---
	// Provide a fallback of "" for unconfigured dev builds; if constexpr
	// elides the block when the path is empty so no string literal
	// leaks into the binary or ELF .rodata section.
#ifndef XPUM_DATA_DIR
#define XPUM_DATA_DIR ""
#endif
	static constexpr std::string_view kXpumDataDir = XPUM_DATA_DIR;
	if constexpr (!kXpumDataDir.empty()) {
		fs::path sysCandidate = fs::path(kXpumDataDir) / relativePath;
		if (fs::exists(sysCandidate, ec) && !ec) {
			return sysCandidate.string();
		}
		// If DATA_DIR has no "local" component (e.g. /usr/share/xpum), also probe /usr/local.
		if constexpr (kXpumDataDir.find("local") == std::string_view::npos) {
			std::string localDataDir{kXpumDataDir};
			constexpr std::string_view kUsrSlash = "/usr/";
			if (localDataDir.starts_with(kUsrSlash)) {
				localDataDir.insert(kUsrSlash.size(), "local/");
				fs::path localCandidate = fs::path(localDataDir) / relativePath;
				if (fs::exists(localCandidate, ec) && !ec) {
					return localCandidate.string();
				}
			}
		}
	}

	// Callers should guard against a non-empty string as well as `exists` to handle the case where a file is found but
	// becomes inaccessible (e.g. permissions change, NFS issue, etc.)
	ERR("findResourceFile: resource not found in any allowed location: {}\n", relativePath.c_str());
	return "";
}

/**
 * @brief Get the kernel version string
 *
 * @return std::string Kernel version (e.g., "5.15.0-56-generic") or empty string on failure
 */
std::string getKernelVersion()
{
	struct utsname unameData;
	if (uname(&unameData) == 0) {
		return std::string(unameData.release);
	}
	return "";
}

/**
 * @brief Get the release version of the kernel-mode driver behind a GPU
 *
 * Reports the driver's release version, the `version` field of `modinfo xe`. The
 * backported out-of-tree driver installed via DKMS carries one and it names the
 * driver package outright (e.g. "xeb_v7.1.4.31_260728.26"), which is what a reader
 * can act on.
 *
 * The in-tree driver declares no MODULE_VERSION and so has no release version, but
 * it ships with the kernel, so the kernel's version identifies it. That is reported
 * instead, shortened to its version and distro build number and marked as in-tree
 * (e.g. "6.8.0-45 (in-tree)" for "6.8.0-45-generic"), so every caller presents the
 * same value under the same "KMD Version" label. The build number stays because a
 * distro backports driver code without changing the base version.
 *
 * @param bdf PCI BDF address of the device, or "" to use whichever Intel GPU module is loaded
 * @return std::string release version (e.g. "xeb_v7.1.4.31_260728.26"), the in-tree
 *         kernel version (e.g. "6.8.0-45 (in-tree)"), or an empty string when the driver
 *         cannot be identified
 */
std::string getKernelDriverVersion(const std::string &bdf)
{
	if (std::string version = getKernelDriverModuleVersion(bdf); !version.empty()) {
		return version;
	}
	if (std::string inTree = getInTreeKernelDriverVersion(bdf, getKernelVersion()); !inTree.empty()) {
		return inTree.append(KMD_IN_TREE_SUFFIX);
	}
	return {};
}

/**
 * @brief Checks whether the current kernel matches the known-broken xe debug pattern.
 *
 * @param [in] release Kernel release string returned by getKernelVersion().
 * @return true when the release matches the affected lgci xe debug kernels.
 * @return false otherwise.
 */
bool isLgciXeDebugKernel(const std::string &release)
{
	return release.find("lgci-xe-kernel-") != std::string::npos && release.find("nodebug") == std::string::npos &&
		   (release.find("intern") != std::string::npos || release.find("-debug") != std::string::npos);
}

/**
 * @brief Determines whether EU metrics can be safely enabled on the current system.
 *
 * Affected lgci xe debug kernels are marked unsafe. Users may also set
 * `XPU_SMI_DISABLE_EU_METRICS` to force EU metrics off on any kernel.
 *
 * @param [out] unsafeKernelRelease Optional output for the kernel release when EU metrics are
 * unsafe because of the known-broken kernel path.
 * @return true when EU metrics may be enabled.
 * @return false when EU metrics must remain disabled.
 */
bool euMetricsSafeOnThisKernel(std::string *unsafeKernelRelease)
{
	if (hasEnv("XPU_SMI_DISABLE_EU_METRICS")) {
		return false;
	}
	const std::string release = getKernelVersion();
	const bool isLgciXeDebug{isLgciXeDebugKernel(release)};
	if (isLgciXeDebug && unsafeKernelRelease != nullptr) {
		*unsafeKernelRelease = release;
	}
	return !isLgciXeDebug;
}

/**
 * @brief Whether xpu-smi may open the Level Zero sysman engine counters on this host.
 *
 * On Linux, sysman's engine handles are the xe engine-activity perf events
 * (engine-active-ticks / engine-total-ticks). Level Zero opens them for every engine when
 * engine groups are enumerated, before any activity is read, and keeps them until the
 * process exits. xe keeps a GT out of C6 for as long as one of them is open, and an event
 * on a media-GT engine keeps both GTs awake. An xpu-smi monitoring loop would therefore
 * hold GTs awake that would otherwise idle, for its whole run, changing the power state of
 * the device it is only meant to observe. This interaction between the monitoring path and
 * GT power management was identified during early development on an engineering-sample
 * SKU. There, while the media GT was held awake, the primary GT delivered a lower clock, so
 * a compute workload running alongside the loop took longer per iteration; it returned to
 * its normal rate as soon as the counters were closed. Other configurations measured showed
 * little or no effect. So by default none are opened, and engine utilization comes from DRM
 * fdinfo instead.
 *
 * @c XPU_SMI_SYSMAN_ENGINE_UTIL opts back in, accepting that side effect, for example
 * inside a container: fdinfo sees only processes in this PID namespace, while the counters
 * are device-wide.
 *
 * @retval true  @c XPU_SMI_SYSMAN_ENGINE_UTIL is set
 * @retval false otherwise
 */
bool sysmanEngineCountersAllowed() { return hasEnv("XPU_SMI_SYSMAN_ENGINE_UTIL"); }

/**
 * @brief Get the PCI slot label/designation for a device
 *
 * This function attempts to retrieve the physical slot designation for a PCI device
 * using multiple fallback strategies:
 * 1. Read from sysfs /label attribute (fast path, rarely populated)
 * 2. Query SMBIOS/DMI tables via DmiReader (more reliable, works on most systems)
 *
 * @param[in]  bdf              PCI BDF address string in format "SSSS:BB:DD.F"
 * @param[out] permissionDenied Optional; set to true only when the slot could not be looked up
 *                              because the caller may not read the SMBIOS/DMI tables.
 * @return std::string PCI slot designation/label or empty string if not available
 *
 * @note SMBIOS lookup provides slot information on most systems where sysfs label is absent
 * @note DMI reader is instantiated on-demand and may require elevated permissions
 */
std::string getPciSlotLabel(const std::string &bdf, bool *permissionDenied)
{
	if (permissionDenied != nullptr) {
		*permissionDenied = false;
	}

	if (!isValidBdf(bdf)) {
		ERR("Rejecting suspicious BDF address: {}\n", bdf.c_str());
		return "";
	}

	// Try sysfs label first (fast path but rarely populated)
	std::string labelPath = xpum::compat::format("/sys/bus/pci/devices/{}/label", bdf);
	std::ifstream labelFile(labelPath);

	if (labelFile.is_open()) {
		std::string label;
		std::getline(labelFile, label);
		if (!label.empty()) {
			return label;
		}
	}

	// Fallback to SMBIOS/DMI tables, which are readable by root only
	if (access("/sys/firmware/dmi/tables/DMI", R_OK) != 0 && (errno == EACCES || errno == EPERM)) {
		DBG("Reading the SMBIOS slot of {} requires root privileges\n", bdf.c_str());
		if (permissionDenied != nullptr) {
			*permissionDenied = true;
		}
		return "";
	}

	try {
		static DmiReader dmiReader; // Only read tables once

		if (dmiReader.isValid()) {
			if (auto slot = dmiReader.findSlotForDevice(bdf)) {
				return slot->designation;
			}
		}
	} catch (const std::exception &e) {
		// DMI reader initialization failed, continue with empty result
		ERR("DMI reader failed for {}: {}\n", bdf.c_str(), e.what());
	}

	return "";
}

/**
 * @brief Derive PCIe generation number from link speed in GT/s
 *
 * Maps the raw transfer rate advertised by sysfs max_link_speed to the
 * corresponding PCIe generation number per the PCIe Base Specification.
 *
 * @param speedGTs Transfer rate in GT/s (e.g. 32.0 for Gen 5)
 * @return int PCIe generation (1–6), or 0 if the speed is unrecognised
 */
static int pcieSpeedToGeneration(double speedGTs)
{
	if (speedGTs >= 64.0)
		return 6;
	if (speedGTs >= 32.0)
		return 5;
	if (speedGTs >= 16.0)
		return 4;
	if (speedGTs >= 8.0)
		return 3;
	if (speedGTs >= 5.0)
		return 2;
	if (speedGTs >= 2.5)
		return 1;
	return 0;
}

/**
 * @brief Calculate PCIe maximum unidirectional bandwidth in GB/s
 *
 * Uses the per-lane transfer rate and the link width to compute the
 * theoretical peak bandwidth, accounting for the encoding overhead:
 *  - PCIe 1.x / 2.x : 8b/10b -> 80 % efficiency
 *  - PCIe 3.x and above : 128b/130b -> ~98.5 % efficiency
 *
 * @param[in] speedGTs Transfer rate per lane in GT/s
 * @param[in] width    Number of lanes (e.g. 16)
 * @return double  Peak bandwidth in GB/s
 */
static double pcieBandwidthGBps(double speedGTs, int width)
{
	if (speedGTs <= 0.0 || width <= 0)
		return 0.0;
	const double encoding = (speedGTs >= 8.0) ? (128.0 / 130.0) : (8.0 / 10.0);
	return speedGTs * static_cast<double>(width) * encoding / 8.0;
}

/**
 * @brief Discover xe-bound PCI devices and collect their PCIe properties
 *
 * Scans /sys/bus/pci/drivers/xe for symlinks representing devices bound to
 * the "xe" kernel driver.  For every valid BDF address found the function
 * reads the following properties directly from sysfs / SMBIOS:
 *
 *  - PCI slot label   : /sys/bus/pci/devices/<bdf>/label  (fallback: SMBIOS)
 *  - PCIe generation  : derived from the slot link's max_link_speed in sysfs
 *                       (minimum of the root port and its link partner)
 *  - Max link width   : slot link's max_link_width in sysfs (same minimum)
 *  - Max bandwidth    : computed from speed × width × encoding efficiency
 *
 * Example values for a Gen-5 ×16 slot:
 *   pciSlot        = "PCIEX16(G5)"
 *   pcieGeneration = 5
 *   maxLinkWidth   = 16
 *   maxBandwidthGBps = 63.02
 *
 * @param pciPropsList [out] Vector to which one xeDevPciInfo entry per
 *                          discovered device is appended.
 * @return int  0 on success, -1 if /sys/bus/pci/drivers/xe cannot be accessed
 */
int getXeDevPciProps(std::vector<xeDevPciInfo> *pciPropsList)
{
	constexpr std::string_view kXeDriverPath = "/sys/bus/pci/drivers/xe";

	namespace fs = std::filesystem;
	std::error_code ec;

	try {
		for (const auto &entry : fs::directory_iterator(kXeDriverPath, fs::directory_options::skip_permission_denied)) {
			if (!fs::is_symlink(entry.symlink_status(ec)) || ec)
				continue;

			// Consume the symlink to confirm it resolves; ignore errors
			auto targetPath = fs::read_symlink(entry.path(), ec);
			if (ec || targetPath.empty())
				continue;

			const std::string bdf = entry.path().filename().string();
			if (!isValidBdf(bdf))
				continue;

			xeDevPciInfo info;
			info.bdf = bdf;

			// --- PCI slot label ------------------------------------------------
			info.pciSlot = getPciSlotLabel(bdf);

			// --- Resolve the slot link for accurate PCIe link attributes ------
			// Intel Xe GPU endpoints (and PCIe switch downstream ports) may
			// report incorrect Gen/width in their own LnkCap registers, so use
			// the link between the root port and the card instead.  A link
			// trains to the lower capability of its two ends, so take the
			// minimum of the root port (first BDF in the symlink path) and its
			// link partner (second BDF: the card's switch upstream port, or the
			// GPU itself when it is attached directly):
			//   ../../../../devices/pci0000:00/0000:00:06.0/0000:02:00.0/0000:03:01.0/0000:04:00.0
			//                                  ^^^^^^^^^^^^ ^^^^^^^^^^^^
			//                                  root port    link partner
			std::vector<std::string> linkBdfs;
			for (const auto &component : targetPath) {
				const std::string name = component.string();
				if (isValidBdf(name)) {
					linkBdfs.push_back(name);
					if (linkBdfs.size() == 2)
						break;
				}
			}
			if (linkBdfs.empty())
				linkBdfs.push_back(bdf);

			double speedGTs = 0.0;
			info.maxLinkWidth = 0;
			for (const auto &linkBdf : linkBdfs) {
				DBG("Using BDF {} for link attributes of {}\n", linkBdf.c_str(), bdf.c_str());

				// --- PCIe max link speed -------------------------------------
				// sysfs format: "32.0 GT/s PCIe"  →  stod stops at the first
				// non-numeric character, giving us the GT/s value directly.
				const std::string speedStr = getSysfsLine(linkBdf, "/max_link_speed");
				if (!speedStr.empty()) {
					if (speedStr == "Unknown") {
						DBG("max_link_speed for {} is Unknown\n", linkBdf.c_str());
					} else {
						try {
							const double s = std::stod(speedStr);
							if (s > 0.0 && (speedGTs <= 0.0 || s < speedGTs))
								speedGTs = s;
						} catch (const std::exception &) {
							ERR("Failed to parse max_link_speed for {}: \"{}\"\n", linkBdf.c_str(), speedStr.c_str());
						}
					}
				}

				// --- PCIe max link width -------------------------------------
				// sysfs format: "16"
				const std::string widthStr = getSysfsLine(linkBdf, "/max_link_width");
				if (!widthStr.empty()) {
					try {
						const int w = std::stoi(widthStr);
						if (w > 0 && (info.maxLinkWidth <= 0 || w < info.maxLinkWidth)) {
							if (PCIE_LINK_WIDTH_UNKNOWN == w) {
								info.maxLinkWidth = 0;
							} else {
								info.maxLinkWidth = w;
							}
						}
					} catch (const std::exception &) {
						ERR("Failed to parse max_link_width for {}: \"{}\"\n", linkBdf.c_str(), widthStr.c_str());
					}
				}
			}
			info.pcieGeneration = pcieSpeedToGeneration(speedGTs);

			// --- Max bandwidth (derived) ---------------------------------------
			info.maxBandwidthGBps = pcieBandwidthGBps(speedGTs, info.maxLinkWidth);

			pciPropsList->push_back(std::move(info));
		}
	} catch (const fs::filesystem_error &e) {
		ERR("Error accessing {}: {}\n", kXeDriverPath.data(), e.what());
		return -1;
	}

	return 0;
}

/**
 * @brief List GPU BDFs in xpu-smi device-index order, without Level Zero
 *
 * See listLevelZeroGpus() for how the order is derived from sysfs.
 *
 * @param bdfList [out] Receives the BDFs; bdfList[i] is the GPU xpu-smi numbers as device i.
 * @return int  Number of GPUs found (0 when none are)
 */
int getLevelZeroGpuOrder(std::vector<std::string> *bdfList)
{
	*bdfList = listLevelZeroGpus();
	for (size_t i = 0; i < bdfList->size(); ++i) {
		DBG("Device {}: {}\n", i, (*bdfList)[i].c_str());
	}
	return static_cast<int>(bdfList->size());
}

// Offset of Slot Capabilities register within the PCIe Capability structure
static constexpr uint8_t PCI_EXP_SLTCAP_OFFSET = 0x14;

// Slot Capabilities register bits
static constexpr uint32_t PCI_EXP_SLTCAP_PCP = 0x0002;	   // Power Controller Present (bit 1)
static constexpr uint32_t PCI_EXP_SLTCAP_HPC = 0x0040;	   // Hot-Plug Capable (bit 6)
static constexpr uint32_t PCI_EXP_SLTCAP_PSN = 0xFFF80000; // Physical Slot Number (bits 31:19)

/**
 * @brief Finds the root port BDF for a given GPU PCI device by walking the sysfs topology
 *
 * Traverses parent directories in /sys/bus/pci/devices/<gpuBdf>/ upward until
 * reaching the root port (the bridge whose parent is a PCI domain root).
 *
 * @param gpuBdf BDF string of the GPU device (e.g., "0000:4d:00.0")
 * @param rootPortBdf Output string to store the root port BDF
 * @return true if the root port was found, false otherwise
 */
static bool findRootPortBdf(const std::string &gpuBdf, std::string &rootPortBdf)
{
	if (!isValidBdf(gpuBdf)) {
		ERR("Rejecting invalid BDF address: {}\n", gpuBdf);
		return false;
	}

	std::error_code ec;
	std::filesystem::path devPath = "/sys/bus/pci/devices/" + gpuBdf;

	if (!std::filesystem::exists(devPath, ec)) {
		ERR("GPU sysfs path not found: {}\n", devPath.string());
		return false;
	}

	// Resolve symlink to physical path, e.g. /sys/devices/pci0000:00/0000:00:01.0/0000:4d:00.0
	std::filesystem::path realPath = std::filesystem::canonical(devPath, ec);
	if (ec) {
		ERR("Failed to resolve sysfs path for {}: {}\n", gpuBdf, ec.message());
		return false;
	}

	// Walk up from the GPU device through parent bridges.
	// The root port is the first bridge whose parent directory name starts with "pci"
	std::filesystem::path current = realPath;
	std::filesystem::path candidate;

	while (current.has_parent_path() && current != current.parent_path()) {
		std::filesystem::path parent = current.parent_path();
		std::string parentName = parent.filename().string();

		if (parentName.starts_with("pci")) {
			candidate = current;
			break;
		}
		std::string currentName = current.filename().string();
		if (isValidBdf(currentName)) {
			candidate = current;
		}
		current = parent;
	}

	if (candidate.empty()) {
		ERR("Could not find root port for {}\n", gpuBdf);
		return false;
	}

	rootPortBdf = candidate.filename().string();
	DBG("Root port for {} is {}\n", gpuBdf, rootPortBdf);
	return true;
}

/**
 * @brief Reads the PCIe Slot Capabilities register from a root port's config space
 *
 * Walks the PCI capability list to find the PCIe Capability (ID 0x10),
 * then reads the Slot Capabilities register at offset (+0x14) within that capability.
 *
 * @param rootPortBdf BDF string of the root port
 * @param slotCap Output for the 32-bit Slot Capabilities register value
 * @return true if the register was read successfully, false otherwise
 */
static bool readSlotCapabilities(const std::string &rootPortBdf, uint32_t &slotCap)
{
	std::string configPath = "/sys/bus/pci/devices/" + rootPortBdf + "/config";

	std::ifstream config(configPath, std::ios::binary);
	if (!config) {
		ERR("Cannot open PCI config space: {}\n", configPath);
		return false;
	}

	uint8_t capPtr = 0;
	config.seekg(PCI_CAPABILITY_LIST);
	config.read(reinterpret_cast<char *>(&capPtr), sizeof(capPtr));
	if (!config) {
		ERR("Failed to read capability pointer from {}\n", configPath);
		return false;
	}

	// PCI spec requires capability pointers to be DWORD-aligned (bits 1:0 = 0)
	capPtr &= 0xFC;

	// Standard PCI config space is 256 bytes; cap list cannot have more than ~48 entries.
	// Bound iterations to detect corrupted/looping capability lists.
	constexpr int maxCapEntries = 48;
	int iterations = 0;

	while (capPtr != 0 && iterations++ < maxCapEntries) {
		uint8_t capId = 0;
		config.seekg(capPtr);
		config.read(reinterpret_cast<char *>(&capId), sizeof(capId));
		if (!config) {
			ERR("Failed to read capability ID at offset {:#04x}\n", capPtr);
			return false;
		}

		if (capId == PCI_CAP_ID_EXP) {
			// Found PCIe Capability - read Slot Capabilities register
			config.seekg(capPtr + PCI_EXP_SLTCAP_OFFSET);
			config.read(reinterpret_cast<char *>(&slotCap), sizeof(slotCap));
			if (!config) {
				ERR("Failed to read Slot Capabilities register\n");
				return false;
			}
			return true;
		}

		uint8_t nextPtr = 0;
		config.seekg(capPtr + 1);
		config.read(reinterpret_cast<char *>(&nextPtr), sizeof(nextPtr));
		if (!config) {
			return false;
		}
		capPtr = nextPtr & 0xFC;
	}

	if (iterations >= maxCapEntries) {
		ERR("Capability list walk exceeded {} entries for {} (corrupted?)\n", maxCapEntries, rootPortBdf);
	} else {
		ERR("PCIe Capability not found for {}\n", rootPortBdf);
	}
	return false;
}

// Cold reset timing constants
static constexpr int POWER_CYCLE_DELAY_US = 1000000; // 1s for power rail discharge
static constexpr int POLL_INTERVAL_MS = 200;		 // Re-enumeration poll interval
static constexpr int REENUM_TIMEOUT_MS = 10000;		 // 10s max wait for re-enumeration
static constexpr int BIND_TIMEOUT_MS = 5000;		 // 5s max wait for driver auto-bind

/**
 * @brief Writes a PCI BDF to a driver sysfs control file (bind or unbind)
 *
 * @param driverName Kernel driver name (e.g. "xe")
 * @param action     "bind" or "unbind"
 * @param bdf        PCI BDF to write
 * @return true on success
 */
static bool writeToPciDriverFile(const std::string &driverName, const std::string &action, const std::string &bdf)
{
	std::string path = "/sys/bus/pci/drivers/" + driverName + "/" + action;
	std::ofstream f(path, std::ios::trunc);
	if (!f) {
		ERR("Failed to open {} for writing\n", path);
		return false;
	}
	f << bdf;
	if (!f) {
		ERR("Failed to write '{}' to {}\n", bdf, path);
		return false;
	}
	return true;
}

/**
 * @brief The sysfs directory of a PCI slot, which pciehp names after the slot's Physical Slot Number
 *
 * @param [in] physicalSlot Physical Slot Number from the Slot Capabilities register
 * @return The path `/sys/bus/pci/slots/<physicalSlot>`
 */
static std::string slotSysfsDir(uint32_t physicalSlot) { return "/sys/bus/pci/slots/" + std::to_string(physicalSlot); }

/**
 * @brief Reads whether the PCIe slot of a GPU can be power-cycled through sysfs
 *
 * Makes the first checks of coldResetViaSysfs(): finds the GPU's root port, decodes its
 * Slot Capabilities register, and looks for the slot's power control,
 * `/sys/bus/pci/slots/<Physical Slot Number>/power`. It does not compare the slot's address
 * with the root port, which coldResetViaSysfs() also does before it writes anything. Only
 * reads; findRootPortBdf() and readSlotCapabilities() log why they fail.
 *
 * @param [in] gpuBdf BDF string of the GPU device (e.g., "0000:4d:00.0")
 * @return The root port and its slot capabilities, with the verdict in SlotPowerInfo::support;
 *         SlotPowerSupport::Unknown when the root port or its Slot Capabilities cannot be read
 */
SlotPowerInfo getSlotPowerSupport(const std::string &gpuBdf)
{
	SlotPowerInfo slot;
	uint32_t slotCap = 0;
	if (!findRootPortBdf(gpuBdf, slot.rootPortBdf) || !readSlotCapabilities(slot.rootPortBdf, slotCap)) {
		return slot;
	}
	slot.powerController = (slotCap & PCI_EXP_SLTCAP_PCP) != 0;
	slot.hotPlugCapable = (slotCap & PCI_EXP_SLTCAP_HPC) != 0;
	slot.physicalSlot = (slotCap & PCI_EXP_SLTCAP_PSN) >> 19;

	DBG("Root port {}: PwrCtrl={}, HotPlug={}, SlotNum={}\n", slot.rootPortBdf, slot.powerController,
		slot.hotPlugCapable, slot.physicalSlot);

	if (!slot.powerController || !slot.hotPlugCapable) {
		slot.support = SlotPowerSupport::NoPowerController;
		return slot;
	}
	slot.powerControl = slotSysfsDir(slot.physicalSlot) + "/power";
	std::error_code ec;
	slot.support =
		std::filesystem::exists(slot.powerControl, ec) ? SlotPowerSupport::Supported : SlotPowerSupport::NoSlotControl;
	return slot;
}

/**
 * @brief Performs a cold reset on a GPU via the sysfs slot power interface
 *
 * This function:
 * 1. Checks the GPU's slot with getSlotPowerSupport(): the root port's Slot Capabilities must
 *    report a power controller and hot-plug support, and the slot must have a sysfs power control
 * 2. Power-cycles the slot via `/sys/bus/pci/slots/<slot>/power` (echo 0, then echo 1)
 *
 * @param gpuBdf BDF string of the GPU device (e.g., "0000:4d:00.0")
 * @return 0 on success, -1 if sysfs cold reset is not supported (caller may
 *         fall back to AMC), 1 if the slot's capabilities could not be read or
 *         the operation failed
 */
int coldResetViaSysfs(const std::string &gpuBdf)
{
	const SlotPowerInfo slot = getSlotPowerSupport(gpuBdf);
	if (slot.support == SlotPowerSupport::Unknown) {
		return 1;
	}
	if (slot.support == SlotPowerSupport::NoPowerController) {
		INFO("Cold reset via sysfs not supported for {} (PwrCtrl={}, HotPlug={})\n", gpuBdf, slot.powerController,
			 slot.hotPlugCapable);
		return -1;
	}

	const std::string &rootPortBdf = slot.rootPortBdf;
	const uint32_t slotNum = slot.physicalSlot;
	std::string slotDir = slotSysfsDir(slotNum);
	std::string slotPowerPath = slotDir + "/power";

	if (slot.support == SlotPowerSupport::NoSlotControl) {
		ERR("Slot power sysfs path not found: {}\n", slotPowerPath);
		return -1;
	}

	// Verify the sysfs slot belongs to our root port by checking the address file.
	// This prevents rare case of power-cycling the wrong slot when Physical Slot
	// Number defaults to 0 or collides with another slot.
	{
		std::string slotAddrPath = slotDir + "/address";
		std::ifstream addrFile(slotAddrPath);
		std::string slotAddr;
		if (!addrFile || !std::getline(addrFile, slotAddr)) {
			ERR("Cannot read slot address from {}\n", slotAddrPath);
			return 1;
		}
		// rootPortBdf is "DDDD:BB:DD.F", slot address is "DDDD:BB:DD" (no function)
		std::string rootPortPrefix = rootPortBdf.substr(0, rootPortBdf.rfind('.'));
		if (slotAddr != rootPortPrefix) {
			ERR("Slot {} address mismatch: expected {}, got {}\n", slotNum, rootPortPrefix, slotAddr);
			return 1;
		}
	}

	INFO("Performing cold reset on {} via slot {} power cycle\n", gpuBdf, slotNum);

	// Unbind the kernel driver before power-off
	std::string driverName = getBoundPciDriverName(gpuBdf);
	if (!driverName.empty()) {
		INFO("Unbinding driver '{}' from {} before reset\n", driverName, gpuBdf);
		if (!writeToPciDriverFile(driverName, "unbind", gpuBdf)) {
			ERR("Driver unbind failed for {}; aborting cold reset\n", gpuBdf);
			return 1;
		}
	} else {
		DBG("No driver bound to {}; skipping unbind\n", gpuBdf);
	}

	// Power off
	{
		std::ofstream powerFile(slotPowerPath, std::ios::trunc);
		if (!powerFile) {
			ERR("Failed to open {} for writing\n", slotPowerPath);
			return 1;
		}
		powerFile << "0";
		if (!powerFile) {
			ERR("Failed to write '0' to {}\n", slotPowerPath);
			return 1;
		}
	}

	// Wait for power rails to fully discharge.
	// PCIe spec requires minimum 100ms for PCIe Reset, but 1s is recommended
	// by platform vendors for full power rail discharge.
	usleep(POWER_CYCLE_DELAY_US);

	// Confirm power-off by reading back the slot power state
	{
		std::ifstream powerRead(slotPowerPath);
		std::string state;
		if (powerRead && std::getline(powerRead, state) && state == "0") {
			DBG("Slot {} power confirmed off\n", slotNum);
		} else {
			ERR("Slot {} power state not confirmed off (read: '{}')\n", slotNum, state);
			return 1;
		}
	}

	// Power on
	{
		std::ofstream powerFile(slotPowerPath, std::ios::trunc);
		if (!powerFile) {
			ERR("Failed to open {} for writing\n", slotPowerPath);
			return 1;
		}
		powerFile << "1";
		if (!powerFile) {
			ERR("Failed to write '1' to {}\n", slotPowerPath);
			return 1;
		}
	}

	// Wait for device to re-enumerate after power-on.
	// The device needs time for link training and PCI enumeration.
	std::string gpuSysfsPath = "/sys/bus/pci/devices/" + gpuBdf;
	int elapsed = 0;

	while (elapsed < REENUM_TIMEOUT_MS) {
		usleep(POLL_INTERVAL_MS * 1000);
		elapsed += POLL_INTERVAL_MS;

		std::error_code devEc;
		if (std::filesystem::exists(gpuSysfsPath, devEc)) {
			INFO("Device {} re-enumerated after {} ms\n", gpuBdf, elapsed);
			break;
		}
	}

	if (elapsed >= REENUM_TIMEOUT_MS) {
		ERR("Device {} did not re-enumerate within {} ms after power-on\n", gpuBdf, REENUM_TIMEOUT_MS);
		return 1;
	}

	// After re-enumeration, the PCI subsystem normally auto-binds the matching
	// driver. If it does not happen within the timeout, fall back
	// to an explicit bind. Skipped if no driver was bound originally.
	if (!driverName.empty()) {
		int bindElapsed = 0;
		std::string boundDriver;
		while (bindElapsed < BIND_TIMEOUT_MS) {
			boundDriver = getBoundPciDriverName(gpuBdf);
			if (!boundDriver.empty()) {
				break;
			}
			usleep(POLL_INTERVAL_MS * 1000);
			bindElapsed += POLL_INTERVAL_MS;
		}

		if (boundDriver.empty()) {
			INFO("Driver '{}' did not auto-bind to {}; performing explicit bind\n", driverName, gpuBdf);
			if (!writeToPciDriverFile(driverName, "bind", gpuBdf)) {
				ERR("Explicit driver bind failed for {}\n", gpuBdf);
				return 1;
			}
		} else {
			DBG("Driver '{}' bound to {} after {} ms\n", boundDriver, gpuBdf, bindElapsed);
		}
	}

	INFO("Cold reset completed for {} via slot {}\n", gpuBdf, slotNum);
	return 0;
}

// PCIe extended capability list, the 4 KiB config region the `setpci ECAP_*` names resolve
// against. It starts at 0x100 and every header packs the 16-bit capability ID into bits 15:0
// and the offset of the next capability into bits 31:20.
static constexpr uint16_t PCI_EXT_CAP_START = 0x100;
static constexpr uint16_t PCI_EXT_CAP_LIMIT = 0x1000;
static constexpr uint16_t PCI_EXT_CAP_ID_AER = 0x0001; // Advanced Error Reporting (ECAP_AER)

// Register offsets within the AER capability, and the Surprise Down Error bit that the
// status and mask registers both carry at bit 5.
static constexpr uint16_t AER_UNCOR_STATUS_OFFSET = 0x04;
static constexpr uint16_t AER_UNCOR_MASK_OFFSET = 0x08;
static constexpr uint32_t AER_UNCOR_SURPRISE_DOWN = 0x20;

// Bus rescan retry policy: one rescan up front plus two retries, spaced a second apart.
static constexpr int PCI_RESCAN_ATTEMPTS = 3;
static constexpr int PCI_RESCAN_RETRY_DELAY_US = 1000000;

static constexpr const char *PCI_RESCAN_PATH = "/sys/bus/pci/rescan";

/**
 * @brief Reads a 32-bit word from an open sysfs PCI config space
 *
 * pread is used rather than an fstream so each access is a single aligned DWORD
 * transaction, which is what the kernel's config space accessors expect.
 *
 * @param [in]  fd     Descriptor on /sys/bus/pci/devices/<bdf>/config
 * @param [in]  offset Byte offset within config space (must be DWORD aligned)
 * @param [out] value  Register contents on success
 * @return true if the full word was read
 */
static bool readPciConfigDword(int fd, off_t offset, uint32_t &value)
{
	ssize_t bytes = pread(fd, &value, sizeof(value), offset);
	if (bytes != static_cast<ssize_t>(sizeof(value))) {
		ERR("Failed to read config space at offset {:#06x}: {}\n", offset, std::system_category().message(errno));
		return false;
	}
	return true;
}

/**
 * @brief Writes a 32-bit word to an open sysfs PCI config space
 *
 * @param [in] fd     Descriptor on /sys/bus/pci/devices/<bdf>/config
 * @param [in] offset Byte offset within config space (must be DWORD aligned)
 * @param [in] value  Value to write
 * @return true if the full word was written
 */
static bool writePciConfigDword(int fd, off_t offset, uint32_t value)
{
	ssize_t bytes = pwrite(fd, &value, sizeof(value), offset);
	if (bytes != static_cast<ssize_t>(sizeof(value))) {
		ERR("Failed to write {:#010x} to config space offset {:#06x}: {}\n", value, offset,
			std::system_category().message(errno));
		return false;
	}
	return true;
}

/**
 * @brief Locates the AER extended capability in a PCI function's config space
 *
 * Walks the extended capability list looking for capability ID 0x0001, the offset
 * `setpci` refers to as ECAP_AER.
 *
 * @param [in]  fd        Descriptor on the function's config space
 * @param [in]  bdf       BDF of that function, for logging
 * @param [out] aerOffset Offset of the AER capability header
 * @return true if the capability was found
 */
static bool findAerCapOffset(int fd, const std::string &bdf, uint16_t &aerOffset)
{
	uint16_t capPtr = PCI_EXT_CAP_START;

	// The list can hold at most one header per DWORD of the extended region, so this
	// bounds a list that chains in a cycle.
	int maxWalk = (PCI_EXT_CAP_LIMIT - PCI_EXT_CAP_START) / 4;

	while (capPtr >= PCI_EXT_CAP_START && capPtr < PCI_EXT_CAP_LIMIT && maxWalk-- > 0) {
		uint32_t header = 0;
		if (!readPciConfigDword(fd, capPtr, header)) {
			return false;
		}

		// A function with no extended capabilities reads all-zero; all-ones is an
		// aborted read, which happens if the device disappears mid-walk.
		if (header == 0 || header == 0xFFFFFFFF) {
			break;
		}

		if ((header & 0xFFFF) == PCI_EXT_CAP_ID_AER) {
			aerOffset = capPtr;
			DBG("AER capability of {} is at offset {:#06x}\n", bdf, aerOffset);
			return true;
		}

		uint16_t nextPtr = static_cast<uint16_t>((header >> 20) & 0xFFC);
		if (nextPtr == capPtr) {
			break; // self-referencing header
		}
		capPtr = nextPtr;
	}

	ERR("AER capability not found in config space of {}\n", bdf);
	return false;
}

/**
 * @brief Opens the config space of a PCI port and locates its AER capability
 *
 * @param [in]  portBdf   BDF of the root port or switch downstream port
 * @param [out] aerOffset Offset of the port's AER capability
 * @return An open read-write descriptor on the port's config space, or -1 on failure.
 *         The caller owns the descriptor and must close it.
 */
static int openPortAerConfig(const std::string &portBdf, uint16_t &aerOffset)
{
	if (!isValidBdf(portBdf)) {
		ERR("Rejecting invalid BDF address: {}\n", portBdf);
		return -1;
	}

	std::string configPath = "/sys/bus/pci/devices/" + portBdf + "/config";
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg) — open() is variadic by POSIX
	int fd = open(configPath.c_str(), O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		ERR("Cannot open {} for read-write access: {}\n", configPath, std::system_category().message(errno));
		return -1;
	}

	if (!findAerCapOffset(fd, portBdf, aerOffset)) {
		close(fd);
		return -1;
	}
	return fd;
}

/**
 * @brief Reports whether a PCI device is enumerated and its link is trained
 *
 * The sysfs directory reappearing is not on its own proof that the link came back:
 * the kernel keeps the node in place with current_link_speed reading "Unknown" and
 * current_link_width reading 0 when training fails, so both are checked. Devices that
 * do not export the link attributes at all are judged by presence alone.
 *
 * @param bdf BDF string of the device (e.g. "0000:4d:00.0")
 * @return true if the device is present with a usable link
 */
static bool isPcieLinkUp(const std::string &bdf)
{
	std::string devPath = "/sys/bus/pci/devices/" + bdf;

	std::error_code ec;
	if (!std::filesystem::exists(devPath, ec)) {
		DBG("Device {} is not enumerated\n", bdf);
		return false;
	}

	std::string speedPath = devPath + "/current_link_speed";
	if (!std::filesystem::exists(speedPath, ec)) {
		DBG("Device {} exports no link attributes; treating presence as link up\n", bdf);
		return true;
	}

	std::ifstream speedFile(speedPath);
	std::string speed;
	if (!speedFile || !std::getline(speedFile, speed) || speed.empty() || speed == "Unknown") {
		DBG("Device {} link speed reads '{}'\n", bdf, speed);
		return false;
	}

	std::ifstream widthFile(devPath + "/current_link_width");
	std::string width;
	if (!widthFile || !std::getline(widthFile, width) || width.empty() || width == "0" || width == "Unknown") {
		DBG("Device {} link width reads '{}'\n", bdf, width);
		return false;
	}

	DBG("Device {} link is up at {} x{}\n", bdf, speed, width);
	return true;
}

/**
 * @brief Finds the BDF of the port directly above a GPU's switch upstream port
 *
 * For a GPU behind an on-card PCIe switch the hierarchy runs
 *   <port> -> switch upstream port -> switch downstream port -> GPU,
 * and this returns that outermost <port>. Depending on the topology it is either a root
 * port or, when switches are cascaded, the downstream port of the next switch out. The
 * walk stops one level above the nearest upstream port rather than continuing to the
 * root complex.
 *
 * That port is where the AER registers governing a GPU power-down have to be programmed;
 * masking Surprise Down on the switch ports below it was tried and did not suppress the
 * error.
 *
 * A GPU with no switch above it hangs straight off a root port, in which case that root
 * port -- the GPU's own parent -- is returned.
 *
 * Classifying ports means reading each ancestor's PCIe capability, which needs
 * CAP_SYS_ADMIN. Without it the nearest switch cannot be identified, so the walk falls
 * back to the root port, the same answer whenever only one switch is in the path.
 *
 * Resolve this before removing the GPU, since the walk starts at its own sysfs node.
 *
 * @param gpuBdf BDF string of the GPU (e.g. "0000:03:00.0")
 * @return BDF of the port above the nearest switch upstream port, or an empty string if
 *         it could not be determined
 */
std::string getParentOfUpstreamPortBdf(const std::string &gpuBdf)
{
	namespace fs = std::filesystem;

	if (!isValidBdf(gpuBdf)) {
		ERR("Rejecting invalid BDF address: {}\n", gpuBdf);
		return "";
	}

	std::error_code ec;
	fs::path realPath = fs::canonical("/sys/bus/pci/devices/" + gpuBdf, ec);
	if (ec) {
		ERR("Failed to resolve sysfs path for {}: {}\n", gpuBdf, ec.message());
		return "";
	}

	// Walk up through the GPU's PCI ancestors, stopping once the parent directory is a
	// PCI domain root ("pciDDDD:BB"), i.e. once the root port has been passed.
	for (fs::path current = realPath.parent_path();
		 current.has_parent_path() && !current.filename().string().starts_with("pci");
		 current = current.parent_path()) {
		const std::string name = current.filename().string();
		if (!isValidBdf(name)) {
			continue;
		}

		const int portType = readPciePortType(name);
		if (portType == PCIE_PORT_TYPE_READ_ERROR) {
			// Without port types the nearest switch cannot be located. The root port is
			// the right answer for a single switch, so use it instead of failing outright.
			INFO("Cannot read PCIe port type of {}, an ancestor of {}; falling back to the root port\n", name, gpuBdf);
			std::string rootPortBdf;
			return findRootPortBdf(gpuBdf, rootPortBdf) ? rootPortBdf : "";
		}

		if (portType != PCI_EXP_TYPE_UPSTREAM) {
			continue;
		}

		// Nearest switch upstream port found, so its parent is the port being looked for.
		std::string parentName = current.parent_path().filename().string();
		if (!isValidBdf(parentName)) {
			ERR("Switch upstream port {} above GPU {} has no parent port (sysfs parent is {})\n", name, gpuBdf,
				parentName);
			return "";
		}

		DBG("GPU {} sits behind switch upstream port {}, whose parent port is {}\n", gpuBdf, name, parentName);
		return parentName;
	}

	// No switch in the path, so the GPU is attached straight to a root port.
	std::string parentName = realPath.parent_path().filename().string();
	if (!isValidBdf(parentName)) {
		ERR("No PCIe port above GPU {} (sysfs parent is {})\n", gpuBdf, parentName);
		return "";
	}

	DBG("GPU {} has no switch above it; using its root port {}\n", gpuBdf, parentName);
	return parentName;
}

/**
 * @brief Masks Surprise Link Down reporting on a root port
 *
 * Sets bit 5 of the port's AER Uncorrectable Error Mask register, the equivalent of:
 *   VAL=$(setpci -s <port> ECAP_AER+8.L)
 *   setpci -s <port> ECAP_AER+8.L=$(printf "%08x" $((16#$VAL | 0x20)))
 *
 * Call this before an operation that powers the GPU down. With the bit clear, the
 * resulting Surprise Down is reported as a fatal uncorrectable error and raises a
 * runtime exception for what is in fact a deliberate removal.
 *
 * @param portBdf BDF of the root port, from getParentOfUpstreamPortBdf()
 * @param [out] wasAlreadyMasked Set to true when the bit was already masked before this
 *                               call, meaning the port was configured that way by someone
 *                               else and unmaskSLDInPCIeConfig() must leave it alone.
 *                               Pass to unmaskSLDInPCIeConfig() as its keepMasked argument.
 * @return 0 on success, -1 on failure
 */
int maskSLDInPCIeConfig(const std::string &portBdf, bool *wasAlreadyMasked)
{
	if (wasAlreadyMasked != nullptr) {
		*wasAlreadyMasked = false;
	}

	uint16_t aerOffset = 0;
	int fd = openPortAerConfig(portBdf, aerOffset);
	if (fd < 0) {
		return -1;
	}

	int ret = -1;
	uint32_t mask = 0;
	if (readPciConfigDword(fd, aerOffset + AER_UNCOR_MASK_OFFSET, mask)) {
		if ((mask & AER_UNCOR_SURPRISE_DOWN) != 0) {
			// Already masked by platform policy or an earlier caller, so there is nothing to
			// change here. Reported back so the matching unmask does not undo that policy.
			if (wasAlreadyMasked != nullptr) {
				*wasAlreadyMasked = true;
			}
			INFO("Surprise Link Down is already masked on {} (uncorrectable error mask {:#010x}); leaving it as is\n",
				 portBdf, mask);
			ret = 0;
		} else {
			const uint32_t newMask = mask | AER_UNCOR_SURPRISE_DOWN;
			if (writePciConfigDword(fd, aerOffset + AER_UNCOR_MASK_OFFSET, newMask)) {
				INFO("Masked Surprise Link Down on {} (uncorrectable error mask {:#010x} -> {:#010x})\n", portBdf, mask,
					 newMask);
				ret = 0;
			}
		}
	}

	close(fd);
	return ret;
}

/**
 * @brief Clears the Surprise Link Down status and unmasks its reporting on a port
 *
 * Equivalent of:
 *   setpci -s <port> ECAP_AER+4.L=00000020
 *   VAL=$(setpci -s <port> ECAP_AER+8.L)
 *   setpci -s <port> ECAP_AER+8.L=$(printf "%08x" $((16#$VAL & ~0x20 & 0xffffffff)))
 *
 * The status register is write-1-to-clear, so writing only the Surprise Down bit leaves
 * every other logged error untouched. Clearing it before unmasking keeps the error the
 * operation deliberately caused from being reported the moment reporting resumes. The bit
 * is cleared even when keepMasked keeps reporting off: the removal was ours, and the write
 * is a no-op if nothing got logged.
 *
 * Only the Surprise Down bit is touched, so error mask bits changed by anyone else
 * between the mask and the unmask survive.
 *
 * @param portBdf BDF of the root port, from getParentOfUpstreamPortBdf()
 * @param keepMasked Pass the flag maskSLDInPCIeConfig() reported through its
 *                   wasAlreadyMasked argument. When true the bit was masked before this
 *                   code path ran, so it stays masked and the port keeps the AER policy
 *                   it came with.
 * @return 0 on success, -1 on failure
 */
int unmaskSLDInPCIeConfig(const std::string &portBdf, bool keepMasked)
{
	uint16_t aerOffset = 0;
	int fd = openPortAerConfig(portBdf, aerOffset);
	if (fd < 0) {
		return -1;
	}

	int ret = -1;
	if (writePciConfigDword(fd, aerOffset + AER_UNCOR_STATUS_OFFSET, AER_UNCOR_SURPRISE_DOWN)) {
		if (keepMasked) {
			INFO("Cleared Surprise Link Down status on {}; leaving it masked as it was found\n", portBdf);
			ret = 0;
		} else {
			uint32_t mask = 0;
			if (readPciConfigDword(fd, aerOffset + AER_UNCOR_MASK_OFFSET, mask)) {
				const uint32_t newMask = mask & ~AER_UNCOR_SURPRISE_DOWN;
				if (writePciConfigDword(fd, aerOffset + AER_UNCOR_MASK_OFFSET, newMask)) {
					INFO("Unmasked Surprise Link Down on {} (uncorrectable error mask {:#010x} -> {:#010x})\n", portBdf,
						 mask, newMask);
					ret = 0;
				}
			}
		}
	}

	close(fd);
	return ret;
}

/**
 * @brief Detaches a PCI device from the bus via sysfs
 *
 * Equivalent to `echo 1 > /sys/bus/pci/devices/<bdf>/remove`. This unbinds the driver
 * and tears down the device node, so the kernel stops touching hardware that is about
 * to go away.
 *
 * @param bdf BDF string of the device to remove (e.g. "0000:4d:00.0")
 * @return 0 on success, -1 on failure
 */
int removePCIeDevice(const std::string &bdf)
{
	if (!isValidBdf(bdf)) {
		ERR("Rejecting invalid BDF address: {}\n", bdf);
		return -1;
	}

	std::string removePath = "/sys/bus/pci/devices/" + bdf + "/remove";

	std::error_code ec;
	if (!std::filesystem::exists(removePath, ec)) {
		ERR("PCI remove sysfs path not found: {}\n", removePath);
		return -1;
	}

	std::ofstream removeFile(removePath, std::ios::trunc);
	if (!removeFile) {
		ERR("Failed to open {} for writing\n", removePath);
		return -1;
	}
	removeFile << "1";
	removeFile.flush();
	if (!removeFile) {
		ERR("Failed to write '1' to {}\n", removePath);
		return -1;
	}

	INFO("Removed PCI device {} from the bus\n", bdf);
	return 0;
}

/**
 * @brief Rescans the PCI bus and waits for a device to come back with a trained link
 *
 * Equivalent to `echo 1 > /sys/bus/pci/rescan`, followed by a link check on the device
 * that was removed. A rescan right after a reset can run before the endpoint answers
 * config reads, so the sequence is retried a couple of times a second apart.
 *
 * @param [in] bdf       BDF string of the device expected to reappear
 * @param [in] deviceUid Device UID of the same device. Accepted for callers that
 *                       identify GPUs that way; not used yet.
 * @return 0 once the device is back, -1 if it did not return
 */
int rescanPCIeDevice(const std::string &bdf, UNUSED const std::string &deviceUid)
{
	if (!isValidBdf(bdf)) {
		ERR("Rejecting invalid BDF address: {}\n", bdf);
		return -1;
	}

	for (int attempt = 1; attempt <= PCI_RESCAN_ATTEMPTS; attempt++) {
		std::ofstream rescanFile(PCI_RESCAN_PATH, std::ios::trunc);
		if (!rescanFile) {
			ERR("Failed to open {} for writing\n", PCI_RESCAN_PATH);
			return -1;
		}
		rescanFile << "1";
		rescanFile.flush();
		if (!rescanFile) {
			ERR("Failed to write '1' to {}\n", PCI_RESCAN_PATH);
			return -1;
		}

		if (isPcieLinkUp(bdf)) {
			INFO("Device {} is back on the bus after rescan attempt {}\n", bdf, attempt);
			return 0;
		}

		if (attempt < PCI_RESCAN_ATTEMPTS) {
			DBG("Device {} not back after rescan attempt {}; retrying\n", bdf, attempt);
			usleep(PCI_RESCAN_RETRY_DELAY_US);
		}
	}

	ERR("Device {} did not come back after {} bus rescans\n", bdf, PCI_RESCAN_ATTEMPTS);
	return -1;
}

/**
 * @brief Enumerates processes using a GPU device by scanning /proc for open DRM FDs
 *
 * Maps the GPU's PCI BDF to its /dev/dri/ device nodes (card<N>, renderD<N>),
 * then scans every process in /proc/ checking /proc/<pid>/fd/ symlinks for
 * references to those device nodes. This approach works without depending on
 * Level Zero (which may fail on a wedged GPU).
 *
 * The calling process is excluded from the result, since xpu-smi itself
 * holds Level Zero handles on the GPU.
 *
 * @param gpuBdf BDF string of the GPU device (e.g., "0000:4d:00.0")
 * @return Vector of PIDs (other than the caller) using the device (empty on error)
 */
std::vector<uint32_t> getGpuProcessesByBdf(const std::string &gpuBdf)
{
	std::vector<uint32_t> pids;
	namespace fs = std::filesystem;

	if (!isValidBdf(gpuBdf)) {
		ERR("Rejecting invalid BDF: {}\n", gpuBdf);
		return pids;
	}

	std::vector<std::string> deviceNodes = deviceNodesForBdf(gpuBdf);
	std::error_code ec;

	if (deviceNodes.empty()) {
		ERR("No DRM device nodes found for BDF {}\n", gpuBdf);
		return pids;
	}

	DBG("Device nodes for {}:", gpuBdf);
	for (const auto &dn : deviceNodes) {
		DBG("  {}", dn);
	}

	// Scan /proc/ for all PIDs, then check their open FDs.
	const pid_t selfPid = getpid();
	for (const auto &procEntry : fs::directory_iterator("/proc", ec)) {
		std::string pidName = procEntry.path().filename().string();

		// Only numeric directories are PIDs
		if (pidName.empty() || !std::isdigit(static_cast<unsigned char>(pidName[0])))
			continue;

		uint32_t pid = 0;
		try {
			unsigned long parsed = std::stoul(pidName);
			if (parsed > UINT32_MAX)
				continue;
			pid = static_cast<uint32_t>(parsed);
		} catch (...) {
			continue;
		}

		if (static_cast<pid_t>(pid) == selfPid)
			continue;

		// Scan /proc/<pid>/fd/ for symlinks pointing to our device nodes
		fs::path fdDir = procEntry.path() / "fd";
		std::error_code fdEc;
		bool found = false;

		for (const auto &fdEntry : fs::directory_iterator(fdDir, fs::directory_options::skip_permission_denied, fdEc)) {
			fs::path target = fs::read_symlink(fdEntry.path(), fdEc);
			if (fdEc)
				continue;

			std::string targetStr = target.string();
			for (const auto &devNode : deviceNodes) {
				if (targetStr == devNode) {
					pids.push_back(pid);
					found = true;
					break;
				}
			}
			if (found)
				break;
		}
	}

	DBG("Found {} processes using GPU {}\n", pids.size(), gpuBdf);
	return pids;
}

/**
 * @brief Enumerates the other PCI devices that a cold reset of a GPU's PCIe slot would reset
 *
 * A PCIe slot is rooted at a single root port, so a slot power cycle resets every
 * function below that port. listSlotPeers() walks that subtree. The GPU card's own
 * functions, such as its audio or security controller, are reset with it by design,
 * so they are only logged, not returned.
 *
 * @param [in] gpuBdf BDF string of the GPU device (e.g., "0000:4d:00.0")
 * @return BDFs of the other devices below the root port, sorted (empty if none or on error)
 */
std::vector<std::string> getDevicesSharingSlotWith(const std::string &gpuBdf)
{
	SlotPeers peers = listSlotPeers(gpuBdf);
	for (const std::string &function : peers.sameCard) {
		DBG("{} is a function of the card of GPU {} and is reset with it\n", function, gpuBdf);
	}
	DBG("Found {} other devices sharing the slot with {}\n", peers.others.size(), gpuBdf);
	return std::move(peers.others);
}
