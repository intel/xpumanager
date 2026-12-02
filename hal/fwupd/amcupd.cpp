/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "amcupd.h"
#include <debug.h>
#include <os.h>
#include <thread>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <memory>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Static member definitions for singleton pattern using smart pointer
std::unique_ptr<amclib> amcupd::amcobj = nullptr;
int amcupd::globalNumOfCards = 0;
std::once_flag amcupd::enumFlag;
std::once_flag amcupd::initFlag;
std::mutex amcupd::amcobjMutex;

/**
 * @brief Static method to get the singleton amclib instance
 *
 * This method implements the singleton pattern for the amclib instance,
 * ensuring that only one instance exists throughout the program's lifetime
 * and that it's initialized exactly once in a thread-safe manner.
 * Uses smart pointer for automatic memory management.
 *
 * @return amclib* Pointer to the singleton amclib instance
 */
amclib *amcupd::getAmcObj()
{
	std::call_once(enumFlag, []() {
		amcobj = std::make_unique<amclib>();
		globalNumOfCards = amcobj->amcEnumFirmwares();
		if (globalNumOfCards <= 0) {
			ERR("Failed to enumerate AMC cards\n");
		}
	});
	return amcobj.get();
}

/**
 * @brief Static method to get the global number of AMC cards
 *
 * This method provides thread-safe access to the global number of AMC cards
 * that were enumerated during singleton initialization.
 *
 * @return int The number of AMC cards found during enumeration
 */
int amcupd::getNumOfCards()
{
	// Ensure the singleton is initialized before returning the count
	getAmcObj();
	return globalNumOfCards;
}

/**
 * @brief Static cleanup method for explicit resource cleanup
 *
 * This method can be called during program shutdown to explicitly clean up
 * the singleton resources. While the smart pointer will automatically handle
 * cleanup, this provides an option for explicit cleanup if needed.
 */
void amcupd::cleanup()
{
	std::lock_guard<std::mutex> lock(amcobjMutex);
	amcobj.reset();
	globalNumOfCards = 0;
}

/**
 * @brief Constructor for the amcupd class
 *
 * Initializes the AMC update handler. The actual AMC enumeration and
 * initialization is handled by the singleton pattern to ensure consistent
 * state across all instances.
 */
amcupd::amcupd()
{
	TRACING();
	// Initialize the singleton - this ensures amcobj and globalNumOfCards are set
	getAmcObj();
}

/**
 * @brief Destructor for the amcupd class
 *
 * Since we're using a singleton pattern with smart pointer, we don't clean up
 * the shared amclib instance here as it should persist for the program's lifetime.
 * Individual instances can be destroyed without affecting other instances.
 * The smart pointer will automatically handle memory cleanup.
 */
amcupd::~amcupd()
{
	// No cleanup needed for singleton resources - smart pointer handles it
}

/*
 * @brief Initialize AMC devices
 *
 * This function prepares per-card AMC state by calling the amcInitialize()
 * method of the amclib instance. It ensures that this is performed only once
 * across all threads using std::call_once. Each card's I2C device is opened
 * lazily by amclib the first time that card is used.
 *
 * @return ze_result_t ZE_RESULT_SUCCESS on successful initialization,
 *                     ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS if the caller cannot access the AMC device,
 *                     ZE_RESULT_ERROR_UNKNOWN if initialization fails
 */
ze_result_t amcupd::init()
{
	TRACING();

	amclib *amc = getAmcObj();
	if (!amc) {
		ERR("Failed to get AMC library instance\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// Result of the one-time initialization, returned to every caller
	static std::atomic<ze_result_t> initResult{ZE_RESULT_SUCCESS};

	std::call_once(initFlag, [amc]() {
		const int ret = amc->amcInitialize();
		if (ret == AMC_ERROR_PERMISSION) {
			DBG("AMC access requires root privileges\n");
			initResult.store(ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS);
		} else if (ret != AMC_SUCCESS) {
			ERR("Failed to initialize AMC devices\n");
			initResult.store(ZE_RESULT_ERROR_UNKNOWN);
		}
	});

	return initResult.load();
}

/*
 * @brief Find the index of an AMC card associated with the specified GPU BDF
 *
 * Searches the discovered AMC device list to find the index of the card
 * associated with the given GPU Bus-Device-Function (BDF) identifier.
 *
 * @param gpuBDF The BDF string of the GPU to check (e.g., "0000:00:02.0")
 * @return Index of the AMC card in the device list if found, -1 if not found
 */
int amcupd::amcGetIndex(const std::string &gpuBDF)
{
	int ret = -1;
	amclib *amc = getAmcObj();
	ret = amc->amcGetIndex(gpuBDF);
	return ret;
}

/*
 * @brief Retrieve AMC card information (serial number and version) by GPU BDF
 *
 * This function retrieves the serial number and version of the AMC card
 * associated with the specified GPU Bus-Device-Function (BDF) identifier.
 * It ensures that the AMC devices are initialized before querying for information.
 *
 * @param gpuBDF The BDF string of the GPU to check (e.g., "0000:00:02.0")
 * @param serialNum Reference to string to receive the serial number
 * @param version Reference to string to receive the version
 * @return int 0 on success, -1 on failure
 */
int amcupd::amcGetCardInfo(std::string gpuBDF, std::string &serialNum, std::string &version)
{
	int ret = -1;

	// Call init here and make sure that it returns success. The reason is that we will need to send some i2c commands
	// to collect FRU data like version and name of the AMC
	ze_result_t initResult = init();
	if (initResult != ZE_RESULT_SUCCESS) {
		if (initResult != ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			ERR("Failed to initialize AMC devices before finding BDF\n");
		}
		return -1;
	}

	amclib *amc = getAmcObj();
	ret = amc->amcGetCardInfo(gpuBDF, serialNum, version);
	return ret;
}

/**
 * @brief Retrieves the FRU part number for the AMC card associated with a GPU BDF.
 *
 * Initializes the AMC subsystem if not already done, locates the card by BDF,
 * then fetches its part number via amclib.
 *
 * @param[in]  gpuBDF   PCI BDF string identifying the GPU (e.g. "0000:03:00.0").
 * @param[out] partNum  Receives the part number string on success.
 *
 * @return Card index (>=0) on success, or -1 if the BDF is not found or retrieval fails.
 */
int amcupd::amcGetPartNumberByBdf(std::string gpuBDF, std::string &partNum)
{
	ze_result_t initResult = init();
	if (initResult != ZE_RESULT_SUCCESS) {
		if (initResult != ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			ERR("Failed to initialize AMC devices before querying part number\n");
		}
		return -1;
	}

	amclib *amc = getAmcObj();
	int idx = amc->amcGetIndex(gpuBDF);
	if (idx < 0) {
		return -1;
	}

	char buf[MAX_PATH] = {};
	size_t bufSize = sizeof(buf);
	if (amc->amcGetPartNumber(static_cast<uint8_t>(idx), buf, &bufSize) != AMC_SUCCESS) {
		return -1;
	}

	partNum = std::string(buf);
	return idx;
}

/**
 * @brief Retrieves the FRU serial number for the AMC card associated with a GPU BDF.
 *
 * Reads only the serial number, so a failure to read other AMC data (such as the firmware
 * version) cannot lose it.
 *
 * @param[in] gpuBDF PCI BDF string identifying the GPU (e.g. "0000:03:00.0").
 *
 * @retval serial  The FRU serial number.
 * @retval nullopt The AMC subsystem failed to initialize, no AMC belongs to @p gpuBDF, or the
 *                 serial number could not be read.
 */
std::optional<std::string> amcupd::amcGetSerialNumberByBdf(const std::string &gpuBDF)
{
	const ze_result_t initResult = init();
	if (initResult != ZE_RESULT_SUCCESS) {
		if (initResult != ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			ERR("Failed to initialize AMC devices before querying serial number\n");
		}
		return std::nullopt;
	}

	amclib *amc = getAmcObj();
	const int idx = amc->amcGetIndex(gpuBDF);
	if (idx < 0) {
		return std::nullopt;
	}

	std::array<char, MAX_PATH> buf{};
	size_t bufSize = buf.size();
	if (amc->amcGetSerialNumber(static_cast<uint8_t>(idx), buf.data(), &bufSize) != AMC_SUCCESS) {
		return std::nullopt;
	}
	return std::string(buf.data(), strnlen(buf.data(), buf.size()));
}

/**
 * @brief Retrieves the firmware version of the AMC card associated with a GPU BDF
 *
 * Reads only the version, so it does not depend on the FRU data (serial number, part number)
 * being readable.
 *
 * @param[in] gpuBDF PCI BDF string identifying the GPU (e.g. "0000:03:00.0").
 *
 * @retval version The AMC firmware version.
 * @retval nullopt The AMC subsystem failed to initialize, no AMC belongs to @p gpuBDF, or the
 *                 version could not be read.
 */
std::optional<std::string> amcupd::amcGetVersionByBdf(const std::string &gpuBDF)
{
	if (init() != ZE_RESULT_SUCCESS) {
		ERR("Failed to initialize AMC devices before querying the AMC firmware version\n");
		return std::nullopt;
	}

	amclib *amc = getAmcObj();
	const int idx = amc->amcGetIndex(gpuBDF);
	if (idx < 0) {
		return std::nullopt;
	}

	std::array<char, MAX_PATH> buf{};
	size_t bufSize = buf.size();
	if (amc->amcGetVersion(static_cast<uint8_t>(idx), buf.data(), &bufSize) != AMC_SUCCESS) {
		return std::nullopt;
	}
	return std::string(buf.data(), strnlen(buf.data(), buf.size()));
}

/**
 * @brief Reads the AMC data of several GPUs ahead of use, in parallel
 *
 * @param[in] requests The GPUs and what to read from the AMC of each; see amclib::amcPrefetch()
 */
void amcupd::amcPrefetch(std::span<const AmcPrefetchRequest> requests)
{
	if (init() != ZE_RESULT_SUCCESS) {
		return;
	}
	getAmcObj()->amcPrefetch(requests);
}

/**
 * @brief Retrieve Thermal Design Power (TDP) for the AMC card associated with a GPU BDF
 *
 * @param [in]  gpuBDF The BDF string of the GPU
 * @param [out] tdp Pointer to char buffer to receive TDP string, or nullptr to query length
 * @param [in,out] bufferSize Pointer to size_t: INPUT = buffer size, OUTPUT = required length
 * @return int AMC_SUCCESS on success, AMC_ERROR on failure
 */
int amcupd::amcGetTdp(const std::string &gpuBDF, char *tdp, size_t *bufferSize)
{
	ze_result_t initResult = init();
	if (initResult != ZE_RESULT_SUCCESS) {
		if (initResult != ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			ERR("Failed to initialize AMC devices before querying TDP\n");
		}
		return AMC_ERROR;
	}

	amclib *amc = getAmcObj();
	int cardIndex = amc->amcGetIndex(gpuBDF);
	if (cardIndex < 0) {
		DBG("No AMC card found for BDF {}\n", gpuBDF.c_str());
		return AMC_ERROR;
	}

	return amc->amcGetTdp(static_cast<uint8_t>(cardIndex), tdp, bufferSize);
}

/**
 * @brief Get the security revision number (SVN) state of the AMC card associated with a GPU BDF
 *
 * @param [in]  gpuBDF The BDF string of the GPU
 * @param [out] state  Unsupported, Latest or Pending
 * @return int AMC_SUCCESS on success, AMC_ERROR on failure
 */
int amcupd::amcGetSvnState(const std::string &gpuBDF, amcSvnState &state)
{
	ze_result_t initResult = init();
	if (initResult != ZE_RESULT_SUCCESS) {
		if (initResult != ZE_RESULT_ERROR_INSUFFICIENT_PERMISSIONS) {
			ERR("Failed to initialize AMC devices before querying the SVN state\n");
		}
		return AMC_ERROR;
	}

	amclib *amc = getAmcObj();
	int cardIndex = amc->amcGetIndex(gpuBDF);
	if (cardIndex < 0) {
		DBG("No AMC card found for BDF {}\n", gpuBDF.c_str());
		return AMC_ERROR;
	}

	return amc->amcGetSvnState(static_cast<uint8_t>(cardIndex), state);
}

/**
 * @brief Prepares the AMC (Add-in Management Controller) for firmware update
 *
 * This function performs pre-update operations including opening the I2C
 * device connection required for AMC firmware communication. It establishes
 * the necessary hardware interface before the actual firmware update process.
 *
 * @param fwInfo Pointer to firmware information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful preparation,
 *                     ZE_RESULT_ERROR_UNKNOWN if I2C device open fails
 */
ze_result_t amcupd::preUpdateAMC(UNUSED firmwareInfo *fwInfo)
{
	TRACING();
	return init();
}

/**
 * @brief Commit the pending security revision numbers (SVN) of an AMC card and report the outcome
 *
 * @param amc         AMC library instance
 * @param amcIndex    Zero-based index of the AMC card
 * @param deviceIndex Index of the GPU the card was selected through, used to name it in messages
 *
 * A failure can follow components the AMC accepted the commit of, or did not answer for; those are named,
 * as their SVN may be committed, which cannot be undone.
 *
 * @return ze_result_t ZE_RESULT_SUCCESS when the SVN was committed or nothing was pending,
 *         ZE_RESULT_ERROR_UNSUPPORTED_FEATURE when the AMC has no SVN control, ZE_RESULT_ERROR_UNKNOWN otherwise
 */
ze_result_t amcupd::commitSvn(amclib *amc, uint32_t amcIndex, uint32_t deviceIndex)
{
	TRACING();
	const std::string bdf = amc->amcGetGpuBdf(amcIndex);
	std::vector<uint16_t> committed;
	const amcSvnCommit outcome = amc->amcCommitSvn(amcIndex, committed);
	std::string ids;
	for (const uint16_t id : committed) {
		char hex[8] = {};
		std::snprintf(hex, sizeof(hex), "0x%04X", static_cast<unsigned>(id));
		ids += (ids.empty() ? "" : ", ") + std::string(hex);
	}
	switch (outcome) {
	case amcSvnCommit::Committed:
		PRINT("Device {} ({}): security revision number committed for AMC component(s) {}\n", deviceIndex, bdf, ids);
		return ZE_RESULT_SUCCESS;
	case amcSvnCommit::AlreadyLatest:
		PRINT("Device {} ({}): the AMC security revision number is already at the latest level; nothing to "
			  "commit\n",
			  deviceIndex, bdf);
		return ZE_RESULT_SUCCESS;
	case amcSvnCommit::Unsupported:
		ERR("The AMC of device {} ({}) does not support security revision number updates\n", deviceIndex, bdf);
		return ZE_RESULT_ERROR_UNSUPPORTED_FEATURE;
	case amcSvnCommit::PendingActivation:
		ERR("Device {} ({}): new AMC firmware is pending activation. Reset the system to activate it, then run "
			"--set-svn again; nothing was committed\n",
			deviceIndex, bdf);
		return ZE_RESULT_ERROR_NOT_AVAILABLE;
	case amcSvnCommit::Busy:
	case amcSvnCommit::Failed:
		break;
	}
	ERR("Failed to commit the AMC security revision number of device {} ({})\n", deviceIndex, bdf);
	// The AMC may have accepted UpdateSecurityRevision for some components before the failure, or committed
	// one whose response was lost. Whether it committed them was not confirmed, and a commit cannot be
	// undone, so the user is told how to check.
	if (!committed.empty()) {
		ERR("Device {} ({}): the AMC accepted, or did not answer, the commit of component(s) {} before the failure, "
			"so their SVN may already be committed and firmware with a lower SVN may no longer install. Check with "
			"xpu-smi discovery -d {}\n",
			deviceIndex, bdf, ids, deviceIndex);
	}
	return ZE_RESULT_ERROR_UNKNOWN;
}

/**
 * @brief Performs multi-threaded AMC firmware update with real-time progress monitoring
 *
 * This function executes a comprehensive firmware update process for the Add-in Management
 * Controller (AMC) using a multi-threaded approach. It creates separate threads for the
 * actual firmware flashing operation and progress monitoring to ensure non-blocking
 * operation and real-time status updates.
 *
 * The function performs the following operations:
 * 1. Validates the device index against available AMC cards
 * 2. Creates a dedicated thread to handle the firmware flashing process
 * 3. Creates a separate thread to continuously monitor and report update progress
 * 4. Waits for both operations to complete before returning
 * 5. Provides thread-safe progress updates through the device interface
 *
 * Progress monitoring includes:
 * - Continuous polling of firmware update status at 100ms intervals
 * - Real-time progress percentage updates via fwInfo->dev->setProgress()
 * - Automatic progress capping at 100% to handle potential overflow
 * - Debug logging for operation completion tracking
 *
 * @param fwInfo Pointer to firmware information structure containing:
 *               - filePath: Absolute path to the firmware binary file
 *               - deviceIndex: Zero-based index of the target AMC device
 *               - dev: Device interface for progress reporting
 *
 * @return ze_result_t ZE_RESULT_SUCCESS on successful firmware update completion
 *                     ZE_RESULT_ERROR_INVALID_ARGUMENT if deviceIndex exceeds available cards
 *
 * @note This function blocks until both firmware flashing and progress monitoring complete
 * @note Thread-safe implementation ensures no race conditions during progress updates
 * @note Requires valid AMC library initialization via constructor
 *
 * @see preUpdateAMC() for pre-update preparation
 * @see postUpdateAMC() for post-update cleanup
 */
ze_result_t amcupd::updateAMC(firmwareInfo *fwInfo)
{
	TRACING();
	DBG("Updating AMC firmware...\n");

	std::string filePath = fwInfo->filePath;
	uint32_t amcIndex = fwInfo->amcIndex;
	// A composite package also carries images for other interfaces, so the AMC is told to take only
	// the one component being flashed (AMC or VR_CONFIG) out of it. Zero means the whole package,
	// which is what -t AMC passes.
	uint16_t compIdFilter = fwInfo->pldmComponentId;

	if (amcIndex >= (uint32_t)getNumOfCards()) {
		ERR("Invalid AMC device index: {}\n", amcIndex);
		return ZE_RESULT_ERROR_INVALID_ARGUMENT;
	}

	amclib *amc = getAmcObj();
	if (!amc) {
		ERR("Failed to get AMC library instance\n");
		return ZE_RESULT_ERROR_UNKNOWN;
	}

	// updatefw -t AMC --set-svn: nothing is flashed, the pending SVN of the running firmware is committed. It is
	// one short exchange, so there is no progress to report.
	if (fwInfo->setSvn) {
		return commitSvn(amc, amcIndex, fwInfo->deviceIndex);
	}

	// Names the component on the progress line, e.g. "VR_CONFIG 2/2", so that the AMC components of a composite
	// package can be told apart; -t AMC has no label and draws the plain bar.
	const char *progressLabel = fwInfo->imageLabel.empty() ? nullptr : fwInfo->imageLabel.c_str();

	// Shared state for thread coordination
	std::atomic<bool> flashCompleted{false};
	std::atomic<bool> flashSuccess{false};
	std::atomic<bool> flashUpToDate{false};
	std::atomic<bool> stopProgress{false};

	// Create a thread to flash firmware
	const bool forceUpdate = fwInfo->forceUpdate;
	std::thread flashThread(
		[amc, amcIndex, filePath, compIdFilter, forceUpdate, &flashCompleted, &flashSuccess, &flashUpToDate]() {
			int result = amc->amcFirmwareFlash(amcIndex, filePath.c_str(), compIdFilter, forceUpdate);
			flashSuccess.store(result == AMC_SUCCESS);
			flashUpToDate.store(result == AMC_UP_TO_DATE);
			flashCompleted.store(true);

			if (result == AMC_UP_TO_DATE) {
				DBG("AMC of GPU {} already has component 0x{:04X}\n", amc->amcGetGpuBdf(amcIndex), compIdFilter);
			} else if (result != AMC_SUCCESS) {
				ERR("Failed to flash AMC firmware of GPU {}\n", amc->amcGetGpuBdf(amcIndex));
			} else {
				DBG("AMC firmware flash of GPU {} completed successfully\n", amc->amcGetGpuBdf(amcIndex));
			}
		});
	// Create a thread to monitor firmware flash progress
	std::thread progressThread([amc, amcIndex, fwInfo, progressLabel, &flashCompleted, &stopProgress]() {
		// The transfer reaching 100% is not the end of the update: verify, apply and activation follow and
		// can still fail. So the bar stops at 99% while the flash runs; its final state is drawn once both
		// threads have finished.
		while (!stopProgress.load() && !flashCompleted.load()) {
			int progress = amc->amcFirmwareProgress(amcIndex);

			if (progress < 0) {
				ERR("Failed to get AMC firmware update progress of GPU {}\n", amc->amcGetGpuBdf(amcIndex));
				break;
			}

			SETPROGRESSLABEL(fwInfo->deviceIndex, fwInfo->curThread, fwInfo->totalThreads, std::min(progress, 99),
							 progressLabel);

			// Add small delay to prevent excessive polling
			MSLEEP(100);
		}
		DBG("Firmware progress monitoring completed for device {}\n", amcIndex);
	});

	// Wait for flash thread to complete
	if (flashThread.joinable()) {
		flashThread.join();
	}

	// Signal progress thread to stop and wait for it
	stopProgress.store(true);
	if (progressThread.joinable()) {
		progressThread.join();
	}

	// Drawn here rather than by the progress thread, which may stop before seeing the flash end. A failed
	// flash keeps the progress it had reached.
	if (flashSuccess.load()) {
		SETPROGRESSLABEL(fwInfo->deviceIndex, fwInfo->curThread, fwInfo->totalThreads, 100, progressLabel);
	}

	// A component of a composite package that the AMC already has, at the same or a newer version, is skipped
	// and counts as passed. Without --force the AMC refuses such an image; with it, it flashes it anyway.
	if (flashUpToDate.load()) {
		const std::string label = fwInfo->imageLabel.empty() ? "the component" : fwInfo->imageLabel;
		DBG("Skipping {} from '{}' on the AMC of device {}: the AMC already has the same or a newer version.\n",
			label.c_str(), filePath.c_str(), fwInfo->deviceIndex);
		fwInfo->upToDate = true;
		SETPROGRESSLABEL(fwInfo->deviceIndex, fwInfo->curThread, fwInfo->totalThreads, 100, progressLabel);
		return ZE_RESULT_SUCCESS;
	}

	// Return appropriate result based on flash operation success
	if (flashSuccess.load()) {
		return ZE_RESULT_SUCCESS;
	} else {
		return ZE_RESULT_ERROR_UNKNOWN;
	}
}

/**
 * @brief Performs cleanup operations after AMC firmware update
 *
 * This function handles post-update cleanup including closing the I2C
 * device connection that was opened during the pre-update phase. It ensures
 * proper resource cleanup regardless of update success or failure.
 *
 * @param fwInfo Pointer to firmware information structure (currently unused)
 * @return ze_result_t ZE_RESULT_SUCCESS on successful cleanup
 */
ze_result_t amcupd::postUpdateAMC(UNUSED firmwareInfo *fwInfo)
{
	TRACING();

	return ZE_RESULT_SUCCESS;
}
