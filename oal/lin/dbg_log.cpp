/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <iostream>
#include <fstream>
#include <array>
#include <filesystem>
#include <vector>
#include <debug.h>
#include <cstring>
#include <cerrno>
#include "lin.h"

#define ERR_UUID -1
#define ERR_TMP_DIR -2
#define ERR_COPY_FILES -3
#define ERR_GEN_OUT -5
#define ERR_WRITE_FILE -6

namespace {

class TempDirectory
{
	std::filesystem::path dirPath;
	bool shouldCleanup = true;
	bool createdSuccessfully = false;

public:
	explicit TempDirectory(std::string_view uuid) : dirPath{std::string("/var/tmp/xpum-") + std::string(uuid)}
	{
		std::error_code ec;
		createdSuccessfully = std::filesystem::create_directory(dirPath, ec);

		if (!createdSuccessfully) {
			ERR("Failed to create directory {}: {}\n", dirPath.string().c_str(), ec.message().c_str());
		}
	}

	~TempDirectory()
	{
		if (shouldCleanup && createdSuccessfully) {
			std::error_code ec;
			std::filesystem::remove_all(dirPath, ec);
			if (ec) {
				ERR("Warning: Failed to cleanup {}: {}\n", dirPath.string().c_str(), ec.message().c_str());
			}
		}
	}

	TempDirectory(const TempDirectory &) = delete;
	TempDirectory &operator=(const TempDirectory &) = delete;
	TempDirectory(TempDirectory &&other) noexcept
		: dirPath(std::move(other.dirPath)), shouldCleanup(other.shouldCleanup),
		  createdSuccessfully(other.createdSuccessfully)
	{
		other.shouldCleanup = false;
	}
	TempDirectory &operator=(TempDirectory &&other) noexcept
	{
		if (this != &other) {
			dirPath = std::move(other.dirPath);
			shouldCleanup = other.shouldCleanup;
			createdSuccessfully = other.createdSuccessfully;
			other.shouldCleanup = false;
		}
		return *this;
	}

	const std::filesystem::path &path() const { return dirPath; }
	std::string uuid() const
	{
		return dirPath.filename().string().substr(5);
	} // Remove "xpum-", left with just the UUID
	bool isValid() const { return createdSuccessfully; }
	void keep() { shouldCleanup = false; } // Don't cleanup on destruction

	explicit operator bool() const { return createdSuccessfully; }
};
} // namespace

/**
 * @brief Safely copies a file while handling special kernel debug files
 *
 * This function attempts to copy a file from source to destination with
 * enhanced error handling for special kernel debug files that may not be
 * readable through standard file operations. It performs readability checks
 * before attempting the copy operation.
 *
 * @param source The source file path to copy from
 * @param destination The destination file path to copy to
 * @return true if the file was successfully copied, false otherwise
 *
 * @note Special kernel debug files in /sys/kernel/debug may not be readable
 *       and will be safely skipped without crashing the application
 */
static bool safeCopyFile(const std::string &source, const std::string &destination)
{
	try {
		// First check if the file is readable by trying to open it
		std::ifstream sourceFile(source, std::ios::binary);
		if (!sourceFile.is_open()) {
			// File is not readable, skip it
			return false;
		}

		// Check if we can read from it without throwing an exception
		sourceFile.peek();
		if (sourceFile.bad()) {
			sourceFile.close();
			return false;
		}

		// Copy by streaming until EOF rather than std::filesystem::copy_file().
		// sysfs/debugfs files report a size (e.g. 4096) that differs from what a
		// read returns, and older libstdc++ (GCC PR108178) treats the resulting
		// short sendfile() as an I/O error.
		std::ofstream destFile(destination, std::ios::binary | std::ios::trunc);
		if (!destFile.is_open()) {
			ERR("Cannot copy {}: failed to open {} for writing\n", source.c_str(), destination.c_str());
			return false;
		}

		// An empty source would make operator<< set failbit on destFile, so only
		// stream when there is data.
		if (sourceFile.peek() != std::ifstream::traits_type::eof()) {
			destFile << sourceFile.rdbuf();
		}
		// Close explicitly so a failure flushing the buffered tail (e.g. ENOSPC)
		// sets failbit before we check, instead of being lost in the destructor.
		destFile.close();
		if (sourceFile.bad() || !destFile) {
			ERR("Cannot copy {} to {}: stream copy failed\n", source.c_str(), destination.c_str());
			return false;
		}
		return true;
	} catch (const std::exception &ex) {
		// Log the error but don't terminate the program
		ERR("Cannot copy {}: {}\n", source.c_str(), ex.what());
		return false;
	}
}

/**
 * @brief Copies all regular files from a source directory to a destination directory
 *
 * This function iterates through all regular files in the source directory and
 * copies them to the destination directory using the safeCopyFile function.
 * It automatically creates the destination directory if it doesn't exist.
 *
 * @param sourceDir The source directory path to copy files from
 * @param destDir The destination directory path to copy files to
 *
 * @note This function only copies regular files, not subdirectories
 * @note Uses safeCopyFile to handle special kernel debug files gracefully
 */
// Helper function to copy all regular files from a source directory to destination directory
static void copyFilesFromDirectory(const std::string &sourceDir, const std::string &destDir)
{
	try {
		if (!std::filesystem::exists(sourceDir) || !std::filesystem::is_directory(sourceDir)) {
			return;
		}

		// Create destination directory if it doesn't exist
		std::filesystem::create_directories(destDir);

		for (const auto &entry : std::filesystem::directory_iterator(sourceDir)) {
			if (entry.is_regular_file()) {
				const auto destFile = std::filesystem::path(destDir) / entry.path().filename();
				DBG("Copying {} to {}\n", entry.path().string().c_str(), destFile.string().c_str());
				safeCopyFile(entry.path().string(), destFile);
			}
		}
	} catch (const std::filesystem::filesystem_error &ex) {
		ERR("Error accessing directory {}: {}\n", sourceDir.c_str(), ex.what());
	}
}

/**
 * @brief Copies files from all subdirectories within a base directory
 *
 * This function iterates through all subdirectories in the base directory
 * and copies regular files from each subdirectory to corresponding locations
 * in the destination directory structure. This is equivalent to the shell
 * script's copy_files_d2 function.
 *
 * @param baseDir The base directory to scan for subdirectories
 * @param destBaseDir The destination base directory where files will be copied
 *
 * @note The destination directory structure mirrors the source structure
 * @note Only processes immediate subdirectories, not nested subdirectories
 */
// Helper function to copy files from all subdirectories (equivalent to copy_files_d2)
static void copyFilesFromSubdirectories(const std::string &baseDir, const std::string &destBaseDir)
{
	try {
		if (!std::filesystem::exists(baseDir) || !std::filesystem::is_directory(baseDir)) {
			return;
		}

		for (const auto &entry : std::filesystem::directory_iterator(baseDir)) {
			if (entry.is_directory()) {
				std::string subDirName = entry.path().filename().string();
				std::string destSubDir = destBaseDir + baseDir + "/" + subDirName;
				copyFilesFromDirectory(entry.path().string(), destSubDir);
			}
		}
	} catch (const std::filesystem::filesystem_error &ex) {
		ERR("Error accessing base directory {}: {}\n", baseDir.c_str(), ex.what());
	}
}

/**
 * @brief Copies specific named directories from subdirectories within a base directory
 *
 * This function searches through all subdirectories within the base directory
 * and copies any subdirectory that matches the target directory name. This is
 * equivalent to the shell script's copy_a_dir function and is used for copying
 * specific directories like "xe_params".
 *
 * @param baseDir The base directory to search for subdirectories
 * @param targetDirName The specific directory name to look for and copy
 * @param destBaseDir The destination base directory where directories will be copied
 *
 * @note Uses recursive copy options to copy entire directory trees
 * @note Creates the destination directory structure as needed
 */
// Helper function to copy specific named directories (equivalent to copy_a_dir)
static void copySpecificDirectories(const std::string &baseDir, const std::string &targetDirName,
									const std::string &destBaseDir)
{
	try {
		if (!std::filesystem::exists(baseDir) || !std::filesystem::is_directory(baseDir)) {
			return;
		}

		for (const auto &entry : std::filesystem::directory_iterator(baseDir)) {
			if (entry.is_directory()) {
				std::string subDir = entry.path().string();

				// Look for the target directory within this subdirectory
				std::string targetPath = subDir + "/" + targetDirName;
				if (std::filesystem::exists(targetPath) && std::filesystem::is_directory(targetPath)) {
					std::string destDir = destBaseDir + baseDir + "/" + entry.path().filename().string();
					std::filesystem::create_directories(destDir);

					try {
						std::filesystem::copy(targetPath, destDir + "/" + targetDirName,
											  std::filesystem::copy_options::recursive |
												  std::filesystem::copy_options::overwrite_existing);
					} catch (const std::filesystem::filesystem_error &ex) {
						ERR("Failed to copy directory {}: {}\n", targetPath.c_str(), ex.what());
					}
				}
			}
		}
	} catch (const std::filesystem::filesystem_error &ex) {
		ERR("Error accessing base directory {}: {}\n", baseDir.c_str(), ex.what());
	}
}

/**
 * @brief Copies system files from /sys directories for debugging purposes
 *
 * This function copies various system files from /sys/class/drm and
 * /sys/kernel/debug/dri directories that are useful for GPU debugging.
 * It replaces the previous shell script approach with native C++ filesystem
 * operations for better performance and reliability.
 *
 * @param uuid The unique identifier used to create the destination directory path
 *
 * @note This function copies files from:
 *       - /sys/class/drm subdirectories
 *       - /sys/kernel/debug/dri subdirectories
 *       - Specific xe_params directories
 */
// Helper function to copy system files from /sys directories
static void copySysFiles(const std::string &uuid)
{
	// Copy system files using C++ filesystem operations instead of shell script
	std::string destDir = "/var/tmp/xpum-" + uuid;

	// Copy files from /sys/class/drm subdirectories
	copyFilesFromSubdirectories("/sys/class/drm", destDir);

	// Copy files from /sys/kernel/debug/dri subdirectories
	copyFilesFromSubdirectories("/sys/kernel/debug/dri", destDir);

	// Copy specific xe_params directories
	copySpecificDirectories("/sys/kernel/debug/dri", "xe_params", destDir);
}

/**
 * @brief Copies a file if it exists using the C++ filesystem API
 *
 * This function checks if a source file exists and copies it to the destination
 * if found. It uses the safeCopyFile function to handle special kernel debug
 * files that may not be readable through standard operations.
 *
 * @param source The source file path to copy from
 * @param destination The destination file path to copy to
 * @return true if the file existed and was successfully copied, false otherwise
 *
 * @note This function will not fail if the source file doesn't exist
 * @note Uses enhanced error handling for special system files
 */
// Helper function to copy a file using C++ filesystem API
static bool copyFileIfExists(const std::string &source, const std::string &destination)
{
	try {
		if (std::filesystem::exists(source)) {
			return safeCopyFile(source, destination);
		}
	} catch (const std::filesystem::filesystem_error &ex) {
		// Log error if needed, but continue with other files
		ERR("Failed to copy {}: {}\n", source.c_str(), ex.what());
	}
	return false;
}

/**
 * @brief Generates a UUID by reading from the kernel's random UUID generator
 *
 * This function reads a UUID from /proc/sys/kernel/random/uuid and stores
 * it in the provided string reference. The UUID is used to create unique
 * temporary directory names for log collection.
 *
 * @param uuid Reference to a string where the generated UUID will be stored
 * @return 0 on success, -1 on failure (file couldn't be opened or UUID is empty)
 *
 * @note The function removes any trailing newline characters from the UUID
 * @note Uses the kernel's built-in UUID generation mechanism
 */
static int getUUID(std::string &uuid)
{
	std::ifstream uuidFile("/proc/sys/kernel/random/uuid");
	if (!uuidFile.is_open()) {
		return -1; // Failed to open file
	}

	std::getline(uuidFile, uuid);
	uuidFile.close();

	// Remove trailing newline if present
	if (!uuid.empty() && uuid.back() == '\n') {
		uuid.pop_back();
	}

	return uuid.empty() ? -1 : 0; // Return 0 on success, -1 on failure
}

/**
 * @brief Copies various system files and logs for debugging purposes
 *
 * This function collects a comprehensive set of system files and logs that
 * are useful for debugging GPU and system issues. It copies files from /proc,
 * /etc, /var/log, and /sys directories to a temporary directory structure.
 *
 * The function copies:
 * - Process information files from /proc
 * - System configuration files from /etc
 * - Kernel log files from /var/log
 * - GPU-related system files from /sys directories
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return 0 on success, non-zero error code on failure
 *
 * @note Creates a "/proc" subdirectory within the temporary directory
 * @note Uses the safeCopyFile function to handle special kernel debug files
 * @note Continues operation even if some files cannot be accessed
 */
static int copyFiles(const std::string &uuid)
{
	std::string dirName = "/var/tmp/xpum-" + uuid + "/proc";

	// Create directory using std::filesystem instead of mkdir
	std::error_code ec;
	if (!std::filesystem::create_directories(dirName, ec)) {
		ERR("Failed to create directory {}: {}\n", dirName.c_str(), ec.message().c_str());
		return -1;
	}

	// Copy proc files using filesystem API instead of shell commands
	copyFileIfExists("/proc/cpuinfo", dirName + "/cpuinfo");
	copyFileIfExists("/proc/interrupts", dirName + "/interrupts");
	copyFileIfExists("/proc/meminfo", dirName + "/meminfo");
	copyFileIfExists("/proc/modules", dirName + "/modules");
	copyFileIfExists("/proc/version", dirName + "/version");
	copyFileIfExists("/proc/pci", dirName + "/pci");
	copyFileIfExists("/proc/iomem", dirName + "/iomem");
	copyFileIfExists("/proc/mtrr", dirName + "/mtrr");
	copyFileIfExists("/proc/cmdline", dirName + "/cmdline");

	dirName = "/var/tmp/xpum-" + uuid;
	copyFileIfExists("/etc/os-release", dirName + "/os-release");
	copyFileIfExists("/var/log/syslog", dirName + "/syslog");

	// Copy kernel log files using filesystem API instead of shell commands
	try {
		for (const auto &entry : std::filesystem::directory_iterator("/var/log")) {
			if (entry.is_regular_file()) {
				std::string filename = entry.path().filename().string();
				// Check if filename starts with "kern" and ends with ".log"
				if (filename.starts_with("kern") && filename.ends_with(".log")) {
					std::string source = entry.path().string();
					std::string destination = dirName + "/" + filename;
					copyFileIfExists(source, destination);
				}
			}
		}
	} catch (const std::filesystem::filesystem_error &ex) {
		// Continue if directory doesn't exist or can't be accessed
		ERR("Failed to scan /var/log for kern*.log files: {}\n", ex.what());
	}

	// Copy system files from /sys directories
	copySysFiles(uuid);

	return 0; // Return 0 on success, as individual file copy failures are not fatal
}

/**
 * @brief Generates driver information for debugging purposes
 *
 * This function collects GPU driver-related information including kernel version,
 * xe module information, and DRI device listings. The information is written
 * to a "driver-info" file in the temporary directory.
 *
 * Information collected includes:
 * - Kernel version extracted from /proc/version
 * - xe graphics driver module path and status
 * - List of DRI (Direct Rendering Infrastructure) devices
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return 0 on success, non-zero on failure
 *
 * @note Uses filesystem APIs instead of shell commands for better reliability
 * @note Handles cases where the xe module may not be loaded
 * @note Output file: "/var/tmp/xpum-<uuid>/driver-info"
 */
namespace {
// Extract kernel version parsing into separate function
std::string getKernelVersion()
{
	struct utsname info;
	if (uname(&info) == 0) {
		return std::string{info.release};
	}
	return "Unknown kernel version";
}

// Couple all parts of the kernel module we're interested in reporting
struct ModuleInfo
{
	bool isLoaded = false;
	std::string path;
	std::string status;
};

ModuleInfo checkXeModule(const std::string &kernelVersion)
{
	ModuleInfo info;

	// Check if module is loaded
	std::ifstream file("/proc/modules");
	if (file.is_open()) {
		std::string line;
		while (std::getline(file, line)) {
			if (line.find("xe ") == 0) { // starts_with equivalent
				info.isLoaded = true;
				info.status = "xe module is loaded\n";
				break;
			}
		}
	}

	// Try to find module file paths
	const std::vector<std::string> moduleExtensions = {".ko", ".ko.xz"};
	const std::string basePath = "/lib/modules/" + kernelVersion + "/kernel/drivers/gpu/drm/xe/xe";

	for (const auto &ext : moduleExtensions) {
		const std::string modulePath = basePath + ext;
		if (std::filesystem::exists(modulePath)) {
			info.path = "Module path: " + modulePath + "\n";
			break;
		}
	}

	if (info.status.empty() && info.path.empty()) {
		info.status = "xe module not found or not loaded";
	}

	return info;
}

std::string getDriListing()
{
	const std::string driPath = "/dev/dri";

	try {
		if (!std::filesystem::exists(driPath) || !std::filesystem::is_directory(driPath)) {
			return "/dev/dri directory not found\n";
		}

		std::string result;
		for (const auto &entry : std::filesystem::directory_iterator(driPath)) {
			result += entry.path().filename().string() + "\n";
		}
		return result;

	} catch (const std::filesystem::filesystem_error &ex) {
		return "Error accessing /dev/dri: " + std::string(ex.what()) + "\n";
	}
}
} // namespace

// Helper function to generate driver information
static int generateDriverInfo(const std::string &uuid)
{
	const auto outputFile = std::filesystem::path("/var/tmp") / ("xpum-" + uuid) / "driver-info";

	std::ofstream output(outputFile);
	if (!output) {
		return -1; // Failed to open output file
	}

	// Get kernel version
	const auto kernelVersion = getKernelVersion();
	output << "Kernel Version:\n" << kernelVersion << "\n";

	// Get module information
	const auto moduleInfo = checkXeModule(kernelVersion);
	output << "modinfo -n xe\n" << moduleInfo.status << moduleInfo.path;

	// Get DRI listing
	const auto driListing = getDriListing();
	output << "\nls /dev/dri\n" << driListing;

	return 0;
}

/**
 * @brief Generates kernel message output for debugging purposes
 *
 * This function collects kernel messages (dmesg output) by reading from
 * available log files rather than executing the dmesg command. It tries
 * multiple sources to ensure kernel messages are captured.
 *
 * Sources checked (in order):
 * - /var/log/dmesg (if available)
 * - /var/log/kern.log (fallback)
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return 0 on success, non-zero on failure
 *
 * @note Avoids shell command execution for better security and reliability
 * @note Provides fallback options if primary log sources are unavailable
 * @note Output file: "/var/tmp/xpum-<uuid>/dmesg-output"
 */
// Helper function to generate dmesg output
static int generateDmesgOutput(const std::string &uuid)
{
	std::string fileName = "/var/tmp/xpum-" + uuid + "/dmesg-output";
	std::ofstream os(fileName);

	// Get dmesg output without executing dmesg command
	std::string dmesgOutput;
	bool dmesgRead = false;

	const std::vector<std::string> logPaths = {"/var/log/dmesg", "/var/log/kern.log"};
	for (const auto &path : logPaths) {
		std::ifstream file(path);
		if (file.is_open()) {
			std::string line;
			while (std::getline(file, line)) {
				dmesgOutput += line + "\n";
			}
			dmesgRead = true;
			break;
		}
	}
	if (!dmesgRead) {
		dmesgOutput = "Unable to read kernel messages from log files";
	}

	os << "Kernel Messages:\n" + dmesgOutput;
	os.close();
	return 0;
}

/**
 * @brief Generates package information for debugging purposes
 *
 * This function collects information about installed Intel-related packages
 * by querying the system's package manager. It supports both Debian-based
 * (dpkg) and Red Hat-based (rpm) package management systems.
 *
 * Package managers supported:
 * - dpkg (Debian/Ubuntu systems) - searches for Intel packages
 * - rpm (Red Hat/SUSE systems) - searches for Intel packages
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return 0 on success, non-zero on failure
 *
 * @note Automatically detects the available package manager
 * @note Continues operation even if no Intel packages are found
 * @note Output file: "/var/tmp/xpum-<uuid>/package-info"
 */
// Helper function to generate package information
static int generatePackageInfo(const std::string &uuid)
{
	std::string fileName = "/var/tmp/xpum-" + uuid + "/package-info";
	std::ofstream os(fileName);

	std::string packageInfo;
	bool foundPackages = false;

	// Check for dpkg (Debian/Ubuntu)
	if (std::filesystem::exists("/usr/bin/dpkg")) {
		try {
			std::string cmd = "dpkg -l | grep -i intel";
			SystemCommandResult scr = execCommand(cmd.c_str());
			packageInfo += "=== Debian/Ubuntu packages (dpkg) ===\n";
			packageInfo += scr.output() + "\n";
			foundPackages = true;
		} catch (const std::exception &ex) {
			packageInfo += "Error querying dpkg: " + std::string(ex.what()) + "\n";
		}
	}

	// Check for rpm (RedHat/SUSE)
	if (std::filesystem::exists("/usr/bin/rpm")) {
		try {
			std::string cmd = "rpm -qa | grep -i intel";
			SystemCommandResult scr = execCommand(cmd.c_str());
			packageInfo += "=== RPM packages ===\n";
			packageInfo += scr.output() + "\n";
			foundPackages = true;
		} catch (const std::exception &ex) {
			packageInfo += "Error querying rpm: " + std::string(ex.what()) + "\n";
		}
	}

	if (!foundPackages) {
		packageInfo = "No supported package manager found or no Intel packages detected\n";
	}

	os << packageInfo;
	os.close();
	return 0;
}

/**
 * @brief Generates comprehensive system information for debugging purposes
 *
 * This function collects detailed system hardware and software information
 * that is useful for debugging GPU and system issues. It combines both
 * filesystem-based data collection and command execution for comprehensive
 * system profiling.
 *
 * Information collected includes:
 * - PCI device information (from /proc/pci or lspci command)
 * - DMI/SMBIOS system information (dmidecode)
 * - USB device information (from /proc or lsusb command)
 * - XPU discovery information (xpu-smi)
 * - OpenCL platform information (clinfo)
 * - Video acceleration information (vainfo)
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return 0 on success, non-zero on failure
 *
 * @note Uses filesystem APIs where possible, falls back to commands when needed
 * @note Continues operation even if some information sources are unavailable
 * @note Output file: "/var/tmp/xpum-<uuid>/system-info"
 */
// Helper function to generate system information
static int generateSystemInfo(const std::string &uuid)
{
	std::string fileName = "/var/tmp/xpum-" + uuid + "/system-info";
	std::ofstream os(fileName);

	// clang-format off
	constexpr std::array cmds{
		"lspci -v -xxx",
		"dmidecode 2>&1",
		"lsusb 2>&1",
		"xpu-smi discovery 2>&1",
		"clinfo 2>&1",
		"vainfo 2>&1",
	};
	// clang-format on

	for (const auto &cmd : cmds) {
		SystemCommandResult scr = execCommand(cmd);
		os << cmd << "\n" << scr.output();
		if (&cmd != &cmds.back()) {
			os << "\n";
		}
	}

	os.close();
	return 0;
}

/**
 * @brief Generates diagnostic command output files for debugging
 *
 * This function orchestrates the generation of four different types of
 * diagnostic information by calling specialized helper functions. Each
 * helper function generates a specific category of debugging information
 * and writes it to a separate file.
 *
 * Generated files:
 * - driver-info: GPU driver and kernel information
 * - dmesg-output: Kernel messages and logs
 * - package-info: Installed Intel package information
 * - system-info: Comprehensive hardware and software information
 *
 * @param uuid The UUID string used to identify the temporary directory
 * @return Sum of all helper function return codes (0 for complete success)
 *
 * @note All files are created in "/var/tmp/xpum-<uuid>/" directory
 * @note Uses modern C++ approaches instead of shell script execution
 * @note Designed for modular and maintainable diagnostic data collection
 */
static int genCmdOut(const std::string &uuid)
{
	/*
	 * This function writes information to 4 different log files at
	 * /var/tmp/<uuid>/driver-info,dmesg-output,package-info,system-info
	 */

	// Generate each type of diagnostic information using helper functions
	int result = 0;

	result += generateDriverInfo(uuid);
	result += generateDmesgOutput(uuid);
	result += generatePackageInfo(uuid);
	result += generateSystemInfo(uuid);

	return result;
}

/**
 * @brief Determines if a file is a special file that should not be read as a regular file.
 *
 * This function checks whether a given file path represents a special file (such as device files,
 * pseudo-files in sysfs/procfs, or other non-regular file types) that should be skipped during
 * normal file operations. Special files may report incorrect sizes, block on read operations,
 * or cause stream failures when accessed like regular files.
 *
 * @param[in] path The filesystem path to check
 *
 * @return true if the file is a special file and should be skipped
 * @return false if the file is a regular file and can be safely read
 *
 * @note This function treats files with indeterminate status (permission errors, etc.) as special
 *       files
 *
 * @warning Files in /sys/, /proc/, and /dev/ are always considered special, even if they appear
 *          to be regular files, as they may have unpredictable behavior.
 *
 * @see std::filesystem::status
 * @see std::filesystem::file_type
 *
 */
static bool isSpecialFile(const std::filesystem::path &path)
{
	std::error_code ec;
	// First, get the symlink status without following symlinks.
	auto s = std::filesystem::symlink_status(path, ec);
	if (ec) {
		// Treat as special if we can't determine status
		return true;
	}
	// If this is a symbolic link, attempt to resolve and check the target type.
	if (s.type() == std::filesystem::file_type::symlink) {
		auto targetStatus = std::filesystem::status(path, ec);
		if (ec) {
			// Conservatively treat unresolved/denied symlinks as special
			return true;
		}
		// Only process regular files
		return targetStatus.type() != std::filesystem::file_type::regular;
	}
	// For non-symlink entries, only regular files are considered safe to read.
	return s.type() != std::filesystem::file_type::regular;
}

/**
 * @brief Appends a single file's content to the output with section header
 *
 * Handles empty files by writing "(empty)" placeholder. Implements selective
 * error recovery: clears failbit if badbit is not set, preserving stream
 * usability for subsequent files. This function is resilient to certain error
 * conditions and attempts recovery when possible.
 *
 * @param [in,out] out      Output stream for writing
 * @param [in] filePath     Full path to the file being appended
 * @param [in] relPath      Relative path for the section header
 * @param [in] fileSize     File size in bytes
 *
 * @pre out.is_open() must be true
 * @pre filePath must be a valid, readable path
 * @pre relPath should be relative to collection root for display
 * @pre fileSize must be the actual file size from filesystem
 *
 * @retval true  File appended successfully or recoverable error occurred
 * @retval false Stream is corrupted (badbit set), operation aborted
 *
 * @post If returns true, file content (or "(empty)" marker) is written to stream
 * @post If returns false, stream may be in a bad state and unusable
 */
static bool appendFileToOutput(std::ofstream &out, const std::filesystem::path &filePath,
							   const std::filesystem::path &relPath, std::uintmax_t fileSize)
{
	// Write header
	out << "=== " << relPath.string() << " ===\n";
	if (!out) {
		ERR("Failed writing header for: {}\n", relPath.string());
		return false;
	}

	// Handle empty files
	if (fileSize == 0) {
		out << "(empty)\n";
		return true;
	}

	// Copy file content
	if (std::ifstream in{filePath, std::ios::binary}; in) {
		out << in.rdbuf();

		if (!out) {
			ERR("Stream failed while copying: {}\n", relPath.string());

			// Selective recovery: clear failbit if badbit is not set
			if (!out.bad()) {
				out.clear(out.goodbit);
			} else {
				return false; // Fatal error
			}
		}
	} else {
		ERR("Could not open input file: {}\n", filePath.string());
	}

	out << '\n';
	return true;
}

/**
 * @brief Writes all collected diagnostic files into a single plain-text output file
 *
 * Recursively iterates the temporary collection directory (/var/tmp/xpum-<uuid>)
 * and appends each regular file's content to the output file, preceded by a
 * section header showing the file's path relative to the collection root.
 * Special files (symlinks, device files, etc.) are automatically skipped.
 *
 * @param [in] uuid     The UUID string identifying the temporary directory.
 *                      Expected format: alphanumeric string
 * @param [in] fileName The output file path to write into. Directory must be writable.
 *
 * @pre Source directory /var/tmp/xpum-<uuid> must exist
 * @pre Output file directory must exist and be writable
 * @pre uuid must be a non-empty valid directory name component
 * @pre fileName must be a non-empty valid file path
 *
 * @retval 0  All files processed successfully; output file is valid
 * @retval -1 Output file could not be opened, or filesystem error occurred
 *
 * @post On success (retval 0): output file contains diagnostic data
 * @post On failure (retval -1): output file may be incomplete or corrupted
 *
 * @note Handles disk space checks and provides diagnostics via DBG macro
 * @note Skips inaccessible files and continues processing others
 * @note Uses ProcessingStats internally to track file count and total bytes
 *
 * @see isSpecialFile for file type filtering logic
 * @see appendFileToOutput for per-file processing semantics
 */
static int writeToFile(const std::string &uuid, const std::string &fileName)
{
	const std::filesystem::path srcDir{"/var/tmp/xpum-" + uuid};

	// Validate source directory
	if (!std::filesystem::exists(srcDir)) {
		ERR("Source directory does not exist: {}\n", srcDir.string());
		return -1;
	}

	// Check output directory and disk space
	const auto outDir = [&fileName]() -> std::filesystem::path {
		auto outPath = std::filesystem::path(fileName);
		auto dir = outPath.parent_path();
		if (dir.empty()) {
			std::error_code ec;
			auto cwd = std::filesystem::current_path(ec);
			return ec ? std::filesystem::path{} : cwd;
		}
		return dir;
	}();

	try {
		if (!outDir.empty()) {
			auto space = std::filesystem::space(outDir);
			DBG("Available disk space: {} MB\n", space.available / 1024 / 1024);
		}
	} catch (const std::exception &e) {
		ERR("Could not check disk space: {}\n", e.what());
	}

	// Open output file
	std::ofstream out{fileName};
	if (!out.is_open() || !out.good()) {
		ERR("Failed to open output file: {}\n", fileName);
		return -1;
	}

	struct ProcessingStats
	{
		size_t fileCount = 0;
		size_t totalBytes = 0;
	};
	ProcessingStats stats{};

	try {
		for (const auto &entry : std::filesystem::recursive_directory_iterator(
				 srcDir, std::filesystem::directory_options::skip_permission_denied)) {

			if (!entry.is_regular_file() || isSpecialFile(entry.path())) {
				continue;
			}

			const auto relPath = std::filesystem::relative(entry.path(), srcDir);
			auto fileSize = std::filesystem::file_size(entry.path());

			DBG("Processing: {} ({} bytes)\n", relPath.string(), fileSize);

			if (!appendFileToOutput(out, entry.path(), relPath, fileSize)) {
				return -1; // Stream failed, abort
			}

			stats.totalBytes += fileSize;
			stats.fileCount++;
		}
	} catch (const std::filesystem::filesystem_error &e) {
		ERR("Filesystem error: {}\n", e.what());
		return -1;
	} catch (const std::exception &e) {
		ERR("Exception: {}\n", e.what());
		return -1;
	}

	DBG("Processed {} files, {} KB total\n", stats.fileCount, stats.totalBytes / 1024);

	return out.good() ? 0 : -1;
}

/**
 * @brief Main function to collect Linux system logs and create a diagnostic archive
 *
 * This is the primary entry point for the Linux log collection functionality.
 * It orchestrates the entire process of collecting diagnostic information
 * and writing it to a single plain-text output file.
 *
 * The process follows these steps:
 * 1. Generate a unique UUID for the temporary directory
 * 2. Create a temporary directory for log collection
 * 3. Copy system files and logs to the temporary directory
 * 4. Generate diagnostic command outputs
 * 5. Write all collected files to the output file
 * 6. Clean up the temporary directory (via RAII)
 *
 * @param fileName The output path where the plain-text log file will be written
 * @return Error code indicating success (0) or the specific step that failed
 *
 * @retval 0 Success - all operations completed successfully
 * @retval ERR_UUID (-1) Failed to generate UUID
 * @retval ERR_TMP_DIR (-2) Failed to create temporary directory
 * @retval ERR_COPY_FILES (-3) Failed to copy system files
 * @retval ERR_GEN_OUT (-5) Failed to generate diagnostic outputs
 * @retval ERR_WRITE_FILE (-6) Failed to write output file
 *
 * @note All operations are designed to be safe and handle missing files gracefully
 * @note The resulting file contains all diagnostic information as plain text
 */
int getLinLogs(const std::string &fileName)
{
	std::string uuid;
	if (getUUID(uuid) != 0 || uuid.empty() == true) {
		return ERR_UUID;
	}
	TempDirectory tmpDir{uuid};
	if (!tmpDir.isValid()) {
		return ERR_TMP_DIR;
	}
	if (copyFiles(uuid) != 0) {
		return ERR_COPY_FILES;
	}
	if (genCmdOut(uuid) != 0) {
		return ERR_GEN_OUT;
	}
	if (writeToFile(uuid, fileName) != 0) {
		return ERR_WRITE_FILE;
	}
	return 0;
}
