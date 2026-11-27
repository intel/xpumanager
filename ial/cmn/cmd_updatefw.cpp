/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "cmd_updatefw.h"
#include <fs_lock.h>
#include <debug.h>
#include <os.h>
#include <terminal.h>
#include "utility/logger/ostream_sink.h"
#include "utility/logger/sink_base.h"
#include <assert.h>
#include <CLI/CLI.hpp>
#include <thread>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <sys/stat.h>
#include "utility/watchdog/watchdog.h"

/**
 * @brief Sink that writes console records above the firmware update progress bars
 *
 * The bars redraw relative to the cursor, so a line printed below them would be overwritten by the
 * next bar update. Each record is handed to the wrapped console sink, which keeps its own stream,
 * through progressPrintAbove().
 */
class ProgressAwareSink final : public Sink
{
	std::shared_ptr<Sink> mBackend;

public:
	/**
	 * @brief Wrap a console sink
	 * @param backend Sink that writes the records, to its own stream
	 */
	explicit ProgressAwareSink(std::shared_ptr<Sink> backend) : mBackend(std::move(backend)) {}

	/**
	 * @brief Write one record above the progress bars
	 * @param level Level of the record
	 * @param loc Source location of the record
	 * @param prefix Level prefix, such as "[Error] "
	 * @param msg Formatted message
	 */
	void log(LogLevel level, std::source_location loc, std::string_view prefix, std::string_view msg) noexcept override
	{
		// OStreamSink ends a record with a line break unless it has one, or contains '\r' (an in-place update)
		const bool endsLine = msg.empty() || msg.back() == '\n' || msg.find('\r') == std::string_view::npos;
		try {
			progressPrintAbove([&] { mBackend->log(level, loc, prefix, msg); }, endsLine);
		} catch (...) {
		}
	}

	/**
	 * @brief Unused: log() is overridden and hands records to the backend directly
	 */
	void emit(const LogRecord &) override {}

	/**
	 * @brief Unused: the backend flushes its own stream
	 */
	void sync() override {}
};

/**
 * @brief Keeps console output from being drawn over by the progress bars while it is alive
 *
 * The diagnostic sink (stderr) and the PRINT sink (stdout) are wrapped and restored separately, so
 * each keeps writing to its own stream. Only takes effect when the bars are on a terminal, and only
 * for console sinks; a log file sink is left alone.
 */
class ProgressConsoleGuard
{
	std::shared_ptr<Sink> mPreviousLog;
	std::shared_ptr<Sink> mPreviousPrint;

public:
	/**
	 * @brief Wrap the console sinks, when stdout is a terminal
	 *
	 * The previous sinks are kept for the destructor to restore.
	 */
	ProgressConsoleGuard()
	{
		if (!stdoutIsTerminal()) {
			return;
		}
		Logger &logger = Logger::instance();
		std::shared_ptr<Sink> log = logger.getSink();
		if (std::dynamic_pointer_cast<OStreamSink>(log)) {
			mPreviousLog = log;
			logger.setLogSink(std::make_shared<ProgressAwareSink>(log));
		}
		std::shared_ptr<Sink> print = logger.getPrintSink();
		if (std::dynamic_pointer_cast<OStreamSink>(print)) {
			mPreviousPrint = print;
			logger.setPrintSink(std::make_shared<ProgressAwareSink>(print));
		}
	}
	/**
	 * @brief End the progress bar block and put the previous sinks back
	 */
	~ProgressConsoleGuard()
	{
		progressEnd();
		if (mPreviousLog) {
			Logger::instance().setLogSink(mPreviousLog);
		}
		if (mPreviousPrint) {
			Logger::instance().setPrintSink(mPreviousPrint);
		}
	}
	ProgressConsoleGuard(const ProgressConsoleGuard &) = delete;
	ProgressConsoleGuard &operator=(const ProgressConsoleGuard &) = delete;
	ProgressConsoleGuard(ProgressConsoleGuard &&) = delete;
	ProgressConsoleGuard &operator=(ProgressConsoleGuard &&) = delete;
};

// Outcome of one update pass on one device, listed in the summary printed at the end of run()
struct deviceUpdateResult
{
	uint32_t deviceIndex;
	std::string bdf;
	const char *what; // what the pass flashed, as shown in the summary
	bool success;
	std::vector<componentOutcome> components; // composite update only: how each component it took up ended
};

/**
 * @brief Names how a component of a composite package ended
 *
 * @param [in] status How it ended
 * @return const char* The text shown in the summary
 */
static const char *componentStatusText(componentStatus status)
{
	switch (status) {
	case componentStatus::Updated:
		return "Updated";
	case componentStatus::Skipped:
		return "Skipped (same or newer version installed)";
	case componentStatus::Failed:
		return "Failed";
	case componentStatus::NotAttempted:
		return "Not updated (an earlier component failed)";
	}
	return "Unknown";
}

/**
 * @brief Print how each component of a composite package ended on each device
 *
 * A device has a result from the GPU pass and, when it is the one that stands for its AMC card, one from
 * the AMC pass; they are listed together under the device. A pass that took up no component is left out
 * when it succeeded, and shown as failed otherwise, e.g. for a device that refused the update.
 *
 * @param [in] results The result of every update pass, in the order they ran
 */
static void printCompositeSummary(const std::vector<deviceUpdateResult> &results)
{
	size_t updated = 0;
	size_t skipped = 0;
	size_t failed = 0;
	std::vector<uint32_t> devices; // in the order they first appear
	for (const auto &r : results) {
		if (std::ranges::find(devices, r.deviceIndex) == devices.end()) {
			devices.push_back(r.deviceIndex);
		}
		for (const auto &c : r.components) {
			if (c.status == componentStatus::Updated) {
				updated++;
			} else if (c.status == componentStatus::Skipped) {
				skipped++;
			} else {
				failed++;
			}
		}
	}

	PRINT("Composite firmware update summary: {} updated, {} skipped, {} not updated\n", updated, skipped, failed);
	for (const uint32_t device : devices) {
		bool header = false;
		for (const auto &r : results) {
			if (r.deviceIndex != device || (r.success && r.components.empty())) {
				continue;
			}
			if (!header) {
				PRINT("  Device {} ({}):\n", r.deviceIndex, r.bdf);
				header = true;
			}
			if (r.components.empty()) {
				PRINT("    {}: Failed\n", r.what);
			}
			for (const auto &c : r.components) {
				PRINT("    {:<18} {}\n", c.name + ":", componentStatusText(c.status));
			}
		}
		if (!header) {
			for (const auto &r : results) {
				if (r.deviceIndex == device) {
					PRINT("  Device {} ({}): no component applies\n", r.deviceIndex, r.bdf);
					break;
				}
			}
		}
	}
}

/**
 * @brief Print which devices were updated and which were not
 *
 * Several devices are updated in parallel and their errors interleave on the console, so the
 * outcome is listed per device once every update has finished. Devices are named by ID and BDF,
 * which is also how the AMC error messages name them.
 *
 * @param results One entry per device and update pass
 */
static void printUpdateSummary(const std::vector<deviceUpdateResult> &results)
{
	size_t failed = 0;
	for (const auto &r : results) {
		if (!r.success) {
			failed++;
		}
	}

	PRINT("Firmware update summary: {} of {} succeeded\n", results.size() - failed, results.size());
	for (const auto &r : results) {
		PRINT("  Device {} ({}) {}: {}\n", r.deviceIndex, r.bdf, r.what, r.success ? "Success" : "Failed");
	}
}

/**
 * @brief Ask the user to confirm an operation that cannot be undone
 *
 * The hang watchdog is suspended while the user answers, as waiting for the user is not a hang. The
 * warning and the question go to stderr, so that what the command prints on stdout stays JSON with -j.
 * The answers are those amc --gpureset takes: yes, y, YES or Y; anything else declines.
 *
 * @param warning What the operation does, as whole lines each ending with a line break
 *
 * @return true when the user confirmed
 */
[[nodiscard]] static bool confirmIrreversible(std::string_view warning)
{
	const auto prompt = xpum::watchdog::suspend("confirmation prompt");
	std::fprintf(stderr, "%.*s", static_cast<int>(warning.size()), warning.data());
	std::fputs("Do you want to continue? (yes/no): ", stderr);
	std::fflush(stderr);
	std::string response;
	std::getline(std::cin, response);
	return response == "yes" || response == "y" || response == "YES" || response == "Y";
}

static const char *validFwTypes[] = {"GFX", "GFX_DATA", "FDO", "AMC", "OP_CODE", "OP_DATA", "COMPOSITE"};

/**
 * @brief Returns a comma-separated string of valid firmware type names
 *
 * @return std::string Formatted list of supported firmware types
 */
static std::string validFwTypesStr()
{
	std::string s;
	for (const auto &t : validFwTypes) {
		if (!s.empty())
			s += ", ";
		s += t;
	}
	return s;
}

static ze_result_t validateFirmwareImageFile(const std::string &filePath)
{
	struct stat fileStat;
	if (stat(filePath.c_str(), &fileStat) != 0) {
		ERR("Error: Invalid firmware file path '{}': {}.\n", filePath.c_str(), std::strerror(errno));
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (!(fileStat.st_mode & S_IFREG)) {
		ERR("Error: Firmware file '{}' is not a regular file.\n", filePath.c_str());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	if (fileStat.st_size <= 0) {
		ERR("Error: Firmware file '{}' is empty.\n", filePath.c_str());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	std::ifstream file(filePath, std::ios::binary);
	if (!file.good()) {
		ERR("Error: Firmware file '{}' is not readable.\n", filePath.c_str());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	return ZE_RESULT_SUCCESS;
}

/**
 * @brief Picks one device per AMC card from the selected devices
 *
 * One AMC can serve several GPUs, so an update driven once per attached GPU would flash the same
 * card repeatedly. The first selected GPU of each card stands for it; GPUs without an AMC are left out.
 *
 * @param deviceList The selected devices
 * @return std::vector<devInfo *> One device per AMC card, in selection order
 */
std::vector<devInfo *> cmdUpdateFW::oneDevicePerAmc(std::vector<devInfo> &deviceList)
{
	std::vector<devInfo *> amcDevices;

	for (auto &device : deviceList) {
		int amcIndex = device.dev->getAmcIndex();
		if (amcIndex == -1) {
			continue;
		}
		bool alreadyQueued = false;
		for (const auto *queued : amcDevices) {
			if (queued->dev->getAmcIndex() == amcIndex) {
				alreadyQueued = true;
				break;
			}
		}
		if (!alreadyQueued) {
			amcDevices.push_back(&device);
		}
	}

	return amcDevices;
}

/**
 * @brief Says why a device in survivability mode cannot take a firmware update of the given type
 *
 * Such a device is recovered through the firmware it still offers. Level Zero Sysman offers only what it can
 * reach on it, and in flash override (FDO) mode only the FDO image. Its option ROM is not needed to recover
 * it and is not supported there. A composite package needs no check, as its components that a device cannot
 * take are skipped, and an AMC is not reached through Sysman.
 *
 * @param device The device
 * @param type   Firmware type, as passed to -t
 * @return std::string Empty when the device can take the update, else why not, worded to follow
 *                     "it is in survivability mode"
 */
std::string cmdUpdateFW::survivabilityRefusal(const devInfo &device, const std::string &type)
{
	if (!device.dev->isInSurvMode() || !STRCASECMP(type.c_str(), "composite") || !STRCASECMP(type.c_str(), "amc")) {
		return {};
	}
	if (!STRCASECMP(type.c_str(), "op_code") || !STRCASECMP(type.c_str(), "op_data")) {
		return ", where " + type + " firmware cannot be updated";
	}
	if (!STRCASECMP(type.c_str(), "fdo") &&
		(device.dev->getDevState() & ZES_DEVICE_STATE_EXT_FLAG_FLASH_OVERRIDE) == 0) {
		return " but not in flash override mode, which an FDO image needs";
	}
	firmware *fw = device.dev->getFirmware();
	std::string exposed;
	if (fw != nullptr && !fw->offersFirmware(type, &exposed)) {
		return ", where Level Zero Sysman exposes no " + type + " firmware on it (" + exposed + ")";
	}
	return {};
}

/**
 * @brief Adds help commands to the provided help list.
 *
 * @param helpList A pointer to a list of help commands.
 */
void cmdUpdateFW::help(HELP helpType)
{
	TRACING();
	std::vector<helpCmd> helpList;

	helpList.push_back(helpCmd(TITLE, "Update GPU firmware"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Usage: %s updatefw [Options]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s updatefw -d [deviceId] -t GFX -f [imageFilePath]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s updatefw -d [pciBdfAddress] -t GFX -f [imageFilePath]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s updatefw -d [deviceId] -t FDO -f [imageFilePath]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s updatefw -t AMC -f [imageFilePath]", progName.c_str()));
	helpList.push_back(helpCmd(HEADING, "%s updatefw -d [deviceId] -t AMC --set-svn", progName.c_str()));
	helpList.push_back(
		helpCmd(HEADING, "%s updatefw -d [deviceId] -t COMPOSITE -f [packageFilePath]", progName.c_str()));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(TITLE, "Options:"));
	helpList.push_back(helpCmd(HEADING, "-h,--help                   Print this help message and exit"));
	helpList.push_back(helpCmd(HEADING, "-j,--json                   Print result in JSON format"));
	helpList.push_back(helpCmd(BLANK));
	helpList.push_back(helpCmd(HEADING, "--device,--id               The device ID or PCI BDF address. If it is not "
										"specified, all devices will be updated, including devices in "
										"survivability mode that offer the firmware"));
	std::string typeHelp = "-t,--type                   The firmware name. Valid options: " + validFwTypesStr() + ".";
	helpList.push_back(helpCmd(HEADING, "%s", typeHelp.c_str()));
	helpList.push_back(helpCmd(HEADING, "                            COMPOSITE takes a PLDM firmware update package "
										"and applies every component it carries that this device accepts"));
	helpList.push_back(helpCmd(HEADING, "                            COMPOSITE flashes a component only when it is "
										"newer than the device; one at the same or an older version is skipped and "
										"counts as passed. With --force, GFX, AMC and VR_CONFIG are flashed as given, "
										"while GFX_DATA is still skipped unless it is newer"));
	helpList.push_back(helpCmd(HEADING, "-f,--file                   The firmware image file path on this server"));
	helpList.push_back(helpCmd(
		HEADING, "-y,--assumeyes              Assume that the answer to any question which would be asked is yes"));
	helpList.push_back(helpCmd(
		HEADING, "--force                     Force firmware update. For GFX firmware, forces the update. For AMC "
				 "firmware, allows downgrade when the .img advertises the ForceUpdate capability"));
	helpList.push_back(helpCmd(HEADING, "--fdo                       Only with -t COMPOSITE. Flash the IFWI recovery "
										"component of the package to the flash override device, and nothing else"));
	helpList.push_back(helpCmd(HEADING, "--set-svn                   Only with -t AMC and without --file. Commit the "
										"security revision number (SVN) of the AMC firmware that runs now, after the "
										"system reset that activated it. Once committed, firmware with a lower SVN "
										"can no longer be installed. Not allowed with --force; -y skips the "
										"confirmation"));

	printHelp(helpList, helpType);
	helpList.clear();
}

/**
 * @brief Executes the updatefw run.
 *
 * @return int Returns 0 on success.
 */
int cmdUpdateFW::run(arg_struct *args)
{
	TRACING();
	firmwareInfo fwInfo = {};
	std::vector<devInfo> deviceList;
	ze_result_t result;
	uint32_t totalThreads = 0;
	std::atomic<uint32_t> curThread{0};
	std::atomic<ze_result_t> firstError{ZE_RESULT_SUCCESS};
	// Components of a composite package flashed across both update passes and all devices
	std::atomic<uint32_t> componentsApplied{0};
	// Components of a composite package skipped because the device already has them; they count as passed
	std::atomic<uint32_t> componentsUpToDate{0};
	std::vector<std::thread> workers;
	// Filled by the workers, one slot each, so they need no lock
	std::vector<deviceUpdateResult> results;

	CLI::App sub{"Update GPU firmware", "updatefw"};
	sub.set_help_flag("-h,--help", "Print this help message and exit");
	sub.add_flag("-j,--json", fwInfo.jsonOutput, "Print result in JSON format");
	sub.add_option("-d,--device,--id", fwInfo.deviceId,
				   "Device index or BDF address, comma-separated for multiple (e.g. 0,1). If not specified, all "
				   "devices are updated");
	std::string typeDesc = "Firmware name. Valid options: " + validFwTypesStr();
	sub.add_option("-t,--type", fwInfo.firmwareType, typeDesc);
	CLI::Option *fileOpt = sub.add_option("-f,--file", fwInfo.filePath, "Firmware image file path");
	sub.add_flag("-y,--assumeyes", fwInfo.assumeYes, "Assume yes to all questions");
	sub.add_flag("--force", fwInfo.forceUpdate,
				 "Force firmware update (GFX: force flash; AMC: allow downgrade when supported by the image)");
	sub.add_flag("--fdo", fwInfo.fdoOnly,
				 "COMPOSITE only: flash the IFWI recovery component to the flash override device and nothing else");
	sub.add_flag("--set-svn", fwInfo.setSvn,
				 "AMC only, without --file: commit the security revision number (SVN) of the running AMC firmware");

	try {
		sub.parse(args->argc - 1, args->argv + 1);
	} catch (const CLI::CallForHelp &) {
		help();
		return ZE_RESULT_SUCCESS;
	} catch (const CLI::ParseError &e) {
		ERR("{}", e.what());
		ERR("Run with --help for more information.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// Validate firmware type
	if (fwInfo.firmwareType.empty()) {
		ERR("Error: Missing required argument --type.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	bool validType = false;
	for (const auto &t : validFwTypes) {
		if (STRCASECMP(fwInfo.firmwareType.c_str(), t) == 0) {
			validType = true;
			break;
		}
	}
	if (!validType) {
		ERR("Error: Invalid firmware type '{}'. Valid options: {}.\n", fwInfo.firmwareType.c_str(),
			validFwTypesStr().c_str());
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	const bool isComposite = STRCASECMP(fwInfo.firmwareType.c_str(), "composite") == 0;

	if (fwInfo.fdoOnly && !isComposite) {
		ERR("Error: --fdo is only valid with --type COMPOSITE.\n");
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	// --set-svn flashes nothing: it commits the SVN of the firmware the AMC runs, which is the new firmware
	// only once the system reset that activates it has happened
	if (fwInfo.setSvn) {
		if (STRCASECMP(fwInfo.firmwareType.c_str(), "amc") != 0) {
			ERR("Error: --set-svn is only valid with --type AMC.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		// Checked by count, not by the path, so that -f "" (an unset variable in a script) is rejected too
		if (fileOpt->count() > 0) {
			ERR("Error: --set-svn cannot be combined with --file: it commits the security revision number (SVN) of "
				"the firmware the AMC runs. Update the firmware, reset the system to activate it, then run "
				"updatefw -t AMC --set-svn.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
		if (fwInfo.forceUpdate) {
			ERR("Error: --force is not allowed with --set-svn. --force only downgrades the firmware within the "
				"current security revision number (SVN) level.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}
	} else {
		// Validate file path
		if (fwInfo.filePath.empty()) {
			ERR("Error: Missing required argument --file.\n");
			return ZE_RESULT_ERROR_INVALID_ARGUMENT;
		}

		result = validateFirmwareImageFile(fwInfo.filePath);
		if (result != ZE_RESULT_SUCCESS) {
			return result;
		}
	}

	// Devices in survivability mode are selectable too, as a firmware update is how they are recovered.
	// Every listed device must exist, so a mistyped ID never leaves a partial update reported as a success.
	result =
		args->sm.findDevice(fwInfo.deviceId.c_str(), &deviceList, FIND_DEVICE_SURVIVABILITY | FIND_DEVICE_ALL_TOKENS);
	if (result != ZE_RESULT_SUCCESS) {
		ERR("Error: Device handle not found for device ID '{}'.\n", fwInfo.deviceId.c_str());
		return result;
	}
	if (deviceList.empty()) {
		ERR("Error: No devices found to update.\n");
		return ZE_RESULT_ERROR_DEVICE_LOST;
	}

	// Without --device, a device in survivability mode that cannot take this update is skipped, so that it does
	// not fail the update of the others; see survivabilityRefusal(). A device the user named is updated as
	// asked, and the update reports why it fails, except that OP_CODE and OP_DATA refuse it up front.
	const bool isOpRom =
		!STRCASECMP(fwInfo.firmwareType.c_str(), "op_code") || !STRCASECMP(fwInfo.firmwareType.c_str(), "op_data");
	if (fwInfo.deviceId.empty() || isOpRom) {
		std::vector<uint32_t> skipped;
		for (auto &device : deviceList) {
			const std::string refusal = survivabilityRefusal(device, fwInfo.firmwareType);
			if (refusal.empty()) {
				continue;
			}
			if (!fwInfo.deviceId.empty()) {
				ERR("Error: Device {} ({}) is in survivability mode{}.\n", device.index, device.dev->getBDFStr(),
					refusal);
				return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
			}
			ERR("Skipping device {} ({}): it is in survivability mode{}.\n", device.index, device.dev->getBDFStr(),
				refusal);
			skipped.push_back(device.index);
		}
		std::erase_if(deviceList, [&skipped](const devInfo &device) {
			return std::ranges::find(skipped, device.index) != skipped.end();
		});
		if (deviceList.empty()) {
			ERR("Error: No devices found to update.\n");
			return ZE_RESULT_ERROR_DEVICE_LOST;
		}
	}

	const bool isAmc = STRCASECMP(fwInfo.firmwareType.c_str(), "amc") == 0;

	// Devices flashed by the per-device pass. An AMC serves every GPU on its card, so an AMC update runs once
	// per card rather than once per attached GPU.
	std::vector<devInfo *> targets;
	if (isAmc) {
		targets = oneDevicePerAmc(deviceList);
		if (targets.empty()) {
			ERR("Error: None of the selected devices has an AMC card.\n");
			return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
		}
	} else {
		for (auto &device : deviceList) {
			targets.push_back(&device);
		}
	}

	// Committing the SVN cannot be undone, so it is confirmed unless -y was given. The AMC cards are named, as
	// without --device every one of them is committed.
	if (fwInfo.setSvn && !fwInfo.assumeYes) {
		std::string warning =
			"WARNING: --set-svn commits the security revision number (SVN) of the firmware the AMC runs now,\n"
			"         on the AMC of:\n";
		for (const devInfo *target : targets) {
			warning += "           Device " + std::to_string(target->index) + " (" +
					   target->dev->getPCI()->getBDFStr() + ")\n";
		}
		warning += "         This cannot be undone: firmware with a lower SVN can no longer be installed, even with\n"
				   "         --force.\n";
		if (!confirmIrreversible(warning)) {
			std::fputs("Aborted.\n", stderr);
			return ZE_RESULT_ERROR_UNKNOWN;
		}
	}

	// Acquire each device's firmware update lock (cross-process) only once the request
	// is known to be valid, so --help or bad input never touches the locks. They are
	// held until run() returns, i.e. across every flash below. Updates of other devices,
	// in this process or another, are not blocked.
	std::vector<PciAddress> addresses;
	addresses.reserve(deviceList.size());
	for (auto &device : deviceList) {
		const std::string bdf = device.dev->getPCI()->getBDFStr();
		const std::optional<PciAddress> address = PciAddress::parse(bdf);
		if (!address) {
			ERR("Unrecognized PCI address '{}' of a device to update.\n", bdf);
			return ZE_RESULT_ERROR_UNKNOWN;
		}
		addresses.push_back(*address);
	}
	const FSLockSet fsLocks{addresses};
	if (!fsLocks.locked()) {
		if (fsLocks.failedBecauseBusy()) {
			ERR("A firmware update of device {} is already in progress.\n", *fsLocks.failedDevice());
		} else {
			ERR("Could not acquire the firmware update lock of device {} (firmware update requires "
				"root/administrator privileges).\n",
				*fsLocks.failedDevice());
		}
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// The GSC firmware of each device is asked once, before anything is flashed, whether it takes an in-band
	// firmware update; see firmware::checkInbandUpdateEnabled(). A device that refuses one takes no update of
	// any type, so it is left out of both passes of a composite update, and the update of the other devices
	// goes on. A device in flash override mode has no GSC MEI node to ask, so an FDO update is not checked.
	const bool isFdo = !STRCASECMP(fwInfo.firmwareType.c_str(), "fdo") || (isComposite && fwInfo.fdoOnly);
	std::vector<devInfo *> blocked;
	if (!isFdo) {
		for (devInfo *target : targets) {
			if (firmware::checkInbandUpdateEnabled(target->index, target->dev->getPCI()) != ZE_RESULT_SUCCESS) {
				blocked.push_back(target);
			}
		}
	}
	if (!blocked.empty()) {
		firstError = ZE_RESULT_ERROR_NOT_AVAILABLE;
		std::erase_if(
			targets, [&blocked](const devInfo *target) { return std::ranges::find(blocked, target) != blocked.end(); });
		if (targets.empty()) {
			return ZE_RESULT_ERROR_NOT_AVAILABLE;
		}
	}

	// Count the total number of threads as this will come in handy later, and lay out the result of every
	// update before any worker starts, so the vector is never resized while the workers write to it.
	const std::string passName =
		isComposite ? "GPU components" : (fwInfo.setSvn ? "AMC SVN commit" : fwInfo.firmwareType);
	for (devInfo *target : targets) {
		totalThreads++;
		results.push_back({target->index, target->dev->getPCI()->getBDFStr(), passName.c_str(), false, {}});
	}

	// Killing a flash mid-write can leave the card unusable, and a flash can legitimately take
	// minutes, so the watchdog is suspended. Held to the end of run() so it also covers the AMC
	// pass below.
	const auto flashing = xpum::watchdog::suspend("firmware update");
	// Log output goes above the progress bars from here until run() returns
	ProgressConsoleGuard progressConsole;
	// An SVN commit is one short exchange with each AMC and reports no progress
	const uint32_t progressLines = fwInfo.setSvn ? 0 : totalThreads;
	progressBegin(static_cast<int>(progressLines));

	// Parallelize per-device firmware updates
	workers.reserve(totalThreads);

	// Whether the per-device pass flashed GPU firmware on each target, which then needs a reset to load if the
	// device is in survivability mode. Each worker writes only its own entry.
	std::vector<char> gpuFlashed(targets.size(), 0);

	for (size_t w = 0; w < targets.size(); w++) {
		deviceUpdateResult *outcome = &results[w];
		char *flashed = &gpuFlashed[w];
		workers.emplace_back([&, fwInfo, totalThreads, devPtr = targets[w], outcome, flashed]() {
			// Make a thread‑local copy of firmwareInfo to avoid data races
			firmwareInfo localInfo = fwInfo;
			localInfo.dev = devPtr->dev;
			localInfo.deviceIndex = devPtr->index;
			localInfo.amcIndex = devPtr->dev->getAmcIndex();
			localInfo.totalThreads = totalThreads;
			localInfo.curThread = curThread.fetch_add(1, std::memory_order_relaxed);
			// This pass only covers what is reachable per device; the AMC of a composite package
			// is shared between the GPUs of a card and is flashed by the pass below.
			localInfo.scope = isComposite ? COMPOSITE_SCOPE_GPU : COMPOSITE_SCOPE_NONE;

			firmware *fw = devPtr->dev->getFirmware();
			if (fw == nullptr) {
				ERR("Error: Firmware pointer not found (device {}).\n", devPtr->index);
				ze_result_t expected = ZE_RESULT_SUCCESS;
				firstError.compare_exchange_strong(expected, ZE_RESULT_ERROR_UNKNOWN);
				return;
			}
			if (fw->updateFW(&localInfo) != ZE_RESULT_SUCCESS) {
				ERR("Error: Failed to update firmware for device {}.\n", devPtr->index);
				outcome->components = localInfo.componentResults;
				// A composite update that failed part way may already have flashed GPU firmware on this device.
				*flashed = (isComposite && localInfo.componentsApplied > 0) ? 1 : 0;
				ze_result_t expected = ZE_RESULT_SUCCESS;
				firstError.compare_exchange_strong(expected, ZE_RESULT_ERROR_UNKNOWN);
				return;
			}
			outcome->success = true;
			outcome->components = localInfo.componentResults;
			// A composite pass that skipped every component of this device flashed nothing on it.
			*flashed = (!isComposite || localInfo.componentsApplied > 0) ? 1 : 0;
			componentsApplied.fetch_add(localInfo.componentsApplied, std::memory_order_relaxed);
			componentsUpToDate.fetch_add(localInfo.componentsUpToDate, std::memory_order_relaxed);
		});
	}

	for (auto &t : workers) {
		if (t.joinable()) {
			t.join();
		}
	}

	// A composite package also carries the images the AMC flashes over PLDM (AMC and VR_CONFIG). One
	// AMC can serve several GPUs, and it is reached over a shared bus, so the cards are updated one at
	// a time after the per-device pass instead of once per attached GPU. --fdo asks for the recovery
	// image alone, which is not flashed through the AMC, so that pass is skipped entirely.
	size_t amcLines = 0;
	if (isComposite && !fwInfo.fdoOnly) {
		std::vector<devInfo *> amcDevices = oneDevicePerAmc(deviceList);
		// An AMC belongs to one GPU, the one its I2C bus hangs off; it is not flashed when that GPU refuses an
		// in-band firmware update
		std::erase_if(amcDevices, [&blocked](const devInfo *device) {
			return std::ranges::find(blocked, device) != blocked.end();
		});

		amcLines = amcDevices.size();
		progressBegin(static_cast<int>(amcLines));

		for (size_t i = 0; i < amcDevices.size(); i++) {
			firmwareInfo localInfo = fwInfo;
			localInfo.dev = amcDevices[i]->dev;
			localInfo.deviceIndex = amcDevices[i]->index;
			localInfo.amcIndex = amcDevices[i]->dev->getAmcIndex();
			localInfo.totalThreads = (uint32_t)amcLines;
			localInfo.curThread = (uint32_t)i;
			localInfo.scope = COMPOSITE_SCOPE_AMC;

			firmware *fw = amcDevices[i]->dev->getFirmware();
			if (fw == nullptr) {
				results.push_back(
					{amcDevices[i]->index, amcDevices[i]->dev->getPCI()->getBDFStr(), "AMC components", false, {}});
				ERR("Error: Firmware pointer not found (device {}).\n", amcDevices[i]->index);
				ze_result_t expected = ZE_RESULT_SUCCESS;
				firstError.compare_exchange_strong(expected, ZE_RESULT_ERROR_UNKNOWN);
				continue;
			}
			const bool success = fw->updateFW(&localInfo) == ZE_RESULT_SUCCESS;
			results.push_back({amcDevices[i]->index, amcDevices[i]->dev->getPCI()->getBDFStr(), "AMC components",
							   success, localInfo.componentResults});
			if (!success) {
				ERR("Error: Failed to update AMC firmware for device {}.\n", amcDevices[i]->index);
				ze_result_t expected = ZE_RESULT_SUCCESS;
				firstError.compare_exchange_strong(expected, ZE_RESULT_ERROR_UNKNOWN);
				continue;
			}
			componentsApplied.fetch_add(localInfo.componentsApplied, std::memory_order_relaxed);
			componentsUpToDate.fetch_add(localInfo.componentsUpToDate, std::memory_order_relaxed);
		}
	}

	progressEnd();
	if (progressLines > 0 || amcLines > 0) {
		PRINT("\n"); // Move the cursor to the next line after the last progress bar
	}

	// Devices refused before the update started go after the ones the update ran on
	for (const devInfo *device : blocked) {
		results.push_back({device->index, device->dev->getPCI()->getBDFStr(), fwInfo.firmwareType.c_str(), false, {}});
	}

	// A composite update lists how each component ended. With more than one update of another type their
	// errors interleave, so say per device how each one ended.
	if (isComposite) {
		printCompositeSummary(results);
	} else if (results.size() > 1) {
		printUpdateSummary(results);
	}

	// A device in survivability mode only boots its new GPU firmware after a reset. Every device whose GPU
	// firmware this run flashed is told so, also when another update failed. An AMC update does not touch the
	// GPU firmware, so it does not bring a GPU out of survivability mode.
	auto printResetNotices = [&]() {
		if (isAmc) {
			return;
		}
		for (size_t w = 0; w < targets.size(); w++) {
			if (gpuFlashed[w] != 0 && targets[w]->dev->isInSurvMode()) {
				PRINT("Device {} ({}) is in survivability mode. Reset the GPU or reboot the system to load the new "
					  "firmware.\n",
					  targets[w]->index, targets[w]->dev->getBDFStr());
			}
		}
	};

	if (firstError != ZE_RESULT_SUCCESS) {
		printResetNotices();
		return firstError.load();
	}

	// Each pass skips the components it does not own, so a pass that flashed nothing is not an
	// error on its own; only a composite update in which no pass flashed or found up to date anything is.
	if (isComposite && componentsApplied.load() == 0 && componentsUpToDate.load() == 0) {
		ERR("Error: Package '{}' carries no component that applies to the selected device(s){}. Nothing was "
			"updated. Run with XPU_SMI_LOG_LEVEL=DBG to see why each component was skipped.\n",
			fwInfo.filePath.c_str(), fwInfo.fdoOnly ? " with --fdo" : "");
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	}

	PRINT("Firmware update operation completed successfully.\n");
	printResetNotices();

	return 0;
}
