/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "pldm_fwupdate.h"
#include "amc_update_interrupt.h"
#include "pldm.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>
#include <string>
#include <vector>

/**
 * @brief Execute pldm firmware update command
 *
 * Sends a pldm firmware update request to the device and waits for its response. Manages the pldm
 * instance ID and hands the response to fwUpdateResp(). The request and the response may each span
 * several MCTP packets.
 *
 * @param cmd Firmware update command code to execute
 *
 * @return uint8_t Status of the command execution
 * @retval PLDM_SUCCESS Command executed successfully
 * @retval PLDM_ERROR_* Various error conditions
 *
 * @note A request without a response within DSP0240 PT2 is retried PN1 times with the same
 *       Instance ID
 */
uint8_t pldm::fwUpdCmd(uint8_t cmd)
{
	TRACING();

	// Cleared until a response supplies a completion code, so a timeout is never mistaken for one
	mLastFwuCompletionCode = PLDM_ERROR;

	// Fill the payload based on command
	if (pldmFwUpdFillPayload(cmd) != PLDM_SUCCESS) {
		ERR("FWU : Failed to fill payload for command 0x{:02x}\n", cmd);
		return PLDM_ERROR;
	}

	// The retries below keep this Instance ID
	const uint8_t requestId = mPldmIds.next();

	struct pldmHdr hdr = {};
	pldmHdrConstruction(&hdr, requestId, PLDM_FIRMWARE_UPDATE, cmd, PLDM_ASYNC_REQUEST_NOTIFY, PLDM_REQUEST);
	const mctpMsgInfo reqInfo = mctpRequestInfo();
	const std::vector<uint8_t> request = pldmBuildMessage(hdr, mFwuTxPayload.data(), mFwuTxPayload.size());

	// For ActivateFirmware command don't do I2C read, post AMC fw update this cmd will
	// reboot the AMC, I2C channel will be lost and we won't get any response
	if (cmd == ACTIVATE_FIRMWARE) {
		if (mctpSendMessage(reqInfo, request) != MCTP_SUCCESS) {
			ERR("FWU : Failed to send command 0x{:02x}\n", cmd);
			return PLDM_ERROR;
		}
		return PLDM_SUCCESS;
	}

	// A request from the FD that arrives meanwhile: a retry of a stage result whose response it missed, such as
	// ApplyComplete while this is already the next component's UpdateComponent, is answered again (DSP0240),
	// and during a cancel any FD request gets its CANCEL_PENDING response (DSP0267).
	const auto onFdRequest = [&](const std::vector<uint8_t> &msg, const mctpMsgInfo &info) {
		if (msg[0] != PLDM_OVER_MCTP || fwUpdStoreRxMessage(msg, info) != PLDM_SUCCESS) {
			return false;
		}
		if (fwUpdReplayIfRetry()) {
			return true;
		}
		if (cmd == CANCEL_UPDATE || cmd == CANCEL_UPDATE_COMPONENT) {
			fwUpdAnswerRequestWhileCancelling();
			return true;
		}
		return false;
	};
	const auto isResponse = [&](const std::vector<uint8_t> &msg, const mctpMsgInfo &) {
		return pldmAnswers(msg, PLDM_FIRMWARE_UPDATE, cmd, requestId);
	};

	// DSP0240 PN1: a request that gets no response within PT2 is sent again, unchanged and with the
	// same Instance ID so the responder can tell it is a retry.
	std::vector<uint8_t> rsp;
	mctpMsgInfo rspInfo = {};
	if (mctpTransact(request, PLDM_TIMING, isResponse, rsp, rspInfo, onFdRequest) != MCTP_SUCCESS ||
		fwUpdStoreRxMessage(rsp, rspInfo) != PLDM_SUCCESS) {
		DBG("FWU : GPU {}: no response to cmd 0x{:02x} after {} tries\n", mGpuBdf, cmd, PLDM_TIMING.retries + 1);
		return PLDM_ERROR;
	}

	if (fwUpdateResp(cmd, requestId) != PLDM_SUCCESS) {
		return PLDM_ERROR;
	}

	return PLDM_SUCCESS;
}

/**
 * @brief Fill payload data for pldm firmware update commands
 *
 * Builds mFwuTxPayload, the request data that follows the PLDM header, for the specified
 * firmware update command.
 *
 * @param cmd Firmware update command code that determines payload structure
 *
 * @return uint8_t Status of payload construction
 * @retval PLDM_SUCCESS Payload filled successfully
 * @retval PLDM_ERROR Unsupported command or payload construction failure
 *
 * @note Some commands like QUERY_DEVICE_IDENTIFIERS require no payload data
 */
uint8_t pldm::pldmFwUpdFillPayload(uint8_t cmd)
{
	TRACING();
	uint8_t ret = PLDM_SUCCESS;

	switch (cmd) {
	case QUERY_DEVICE_IDENTIFIERS:
	case GET_FIRMWARE_PARAMETERS:
	case CANCEL_UPDATE_COMPONENT:
	case CANCEL_UPDATE:
	case GET_STATUS:
		// No request data
		mFwuTxPayload.clear();
		break;

	case ACTIVATE_FIRMWARE:
		mFwuTxPayload = {0x01}; // TRUE - this will activate AMC to update firmware
		break;

	case REQUEST_UPDATE:
		if (fwReqUpdate() != PLDM_SUCCESS) {
			ERR("FWU : Failed to fill payload for REQUEST_UPDATE\n");
			return PLDM_ERROR;
		}
		break;

	case PASS_COMPONENT_TABLE:
		if (fwupdPassCompTable() != PLDM_SUCCESS) {
			ERR("FWU : Failed to fill payload for PASS_COMPONENT_TABLE\n");
			return PLDM_ERROR;
		}
		break;

	case UPDATE_COMPONENT:
		if (fwUpdComp() != PLDM_SUCCESS) {
			ERR("FWU : Failed to fill payload for UPDATE_COMPONENT\n");
			return PLDM_ERROR;
		}
		break;

	case UPDATE_SECURITY_REVISION:
		fwUpdSecRevision();
		break;

	default:
		ERR("FWU : Invalid Firmware Update Command\n");
		ret = PLDM_ERROR;
		break;
	}

	return ret;
}

/**
 * @brief Take in a received firmware update message
 *
 * Keeps the PLDM payload in mFwuRxPayload and the MCTP header fields in mFwuRxInfo, and copies the
 * PLDM header plus the start of the payload into mI2cPldmRead, where the response handlers read
 * fixed fields from. Payloads longer than mI2cPldmRead->respPayload (GetFirmwareParameters) are
 * only complete in mFwuRxPayload.
 *
 * @param msg MCTP message body, starting with the message type byte
 * @param info MCTP transport header fields of the message
 *
 * @return uint8_t PLDM_SUCCESS, or PLDM_ERROR if msg is too short to hold a PLDM header
 */
uint8_t pldm::fwUpdStoreRxMessage(const std::vector<uint8_t> &msg, const mctpMsgInfo &info)
{
	TRACING();

	if (msg.size() < 1 + sizeof(struct pldmHdr)) {
		ERR("FWU : PLDM message too short ({} bytes)\n", msg.size());
		return PLDM_ERROR;
	}

	mFwuRxPayload.assign(msg.begin() + 1 + sizeof(struct pldmHdr), msg.end());
	mFwuRxInfo = info;
	pldmStoreRxMessage(msg, info);

	return PLDM_SUCCESS;
}

/**
 * @brief Answer a firmware device request received while a cancel is outstanding
 *
 * DSP0267 CANCEL_PENDING is "sent by the UA when it receives a RequestFirmwareData command after
 * sending a CancelUpdate or CancelUpdateComponent command". Any other command from the FD is no
 * longer part of the expected sequence at that point and gets COMMAND_NOT_EXPECTED.
 *
 * @note The request has been stored by fwUpdStoreRxMessage()
 */
void pldm::fwUpdAnswerRequestWhileCancelling()
{
	TRACING();

	if (mI2cPldmRead->pldmHdr.request != PLDM_REQUEST || mI2cPldmRead->pldmHdr.cmdType != PLDM_FIRMWARE_UPDATE) {
		DBG("FWU : Ignoring MCTP message that is not a firmware update request while cancelling\n");
		return;
	}

	const uint8_t cc = static_cast<uint8_t>(
		(mI2cPldmRead->pldmHdr.cmdCode == REQUEST_FIRMWARE_DATA) ? CANCEL_PENDING : COMMAND_NOT_EXPECTED);
	DBG("FWU : Answering FD command 0x{:02x} with 0x{:02x} while the cancel is outstanding\n",
		mI2cPldmRead->pldmHdr.cmdCode, cc);
	if (fwUpdSendResponse(cc, {}) != PLDM_SUCCESS) {
		ERR("FWU : Respond to AMC failed while cancelling\n");
	}
}

/**
 * @brief Send CancelUpdate or CancelUpdateComponent, retrying while the FD cannot act on it yet
 *
 * DSP0267 sections 12.13 and 12.14: on BUSY_IN_BACKGROUND the UA shall retry after UA_T1. A cancel
 * that gets no response has already been retried by fwUpdCmd() (DSP0240 PN1). Any other outcome is
 * final and left in mLastFwuCompletionCode for the caller to interpret.
 *
 * @param cmd CANCEL_UPDATE or CANCEL_UPDATE_COMPONENT
 *
 * @return uint8_t PLDM_SUCCESS when the FD accepted the cancel, PLDM_ERROR otherwise
 */
uint8_t pldm::fwUpdSendCancel(uint8_t cmd)
{
	TRACING();
	// Local bound on the retries; the specification does not limit them
	constexpr int kMaxCancelAttempts = 10;

	for (int attempt = 1; attempt <= kMaxCancelAttempts; attempt++) {
		DBG(">>> Send cancel command 0x{:02x} (attempt {}/{})\n", cmd, attempt, kMaxCancelAttempts);
		if (fwUpdCmd(cmd) == PLDM_SUCCESS) {
			DBG("<<< Cancel command 0x{:02x} Success\n", cmd);
			return PLDM_SUCCESS;
		}
		if (mLastFwuCompletionCode != BUSY_IN_BACKGROUND) {
			return PLDM_ERROR;
		}
		MSLEEP(FWU_UA_T1_MS);
	}

	return PLDM_ERROR;
}

/**
 * @brief Take the firmware device out of update mode with CancelUpdate (DSP0267 section 12.14)
 *
 * CancelUpdate is accepted in every update mode state and returns the FD to IDLE (DSP0267 Table 15).
 * A NOT_IN_UPDATE_MODE completion code means the FD has already left update mode.
 *
 * @return uint8_t PLDM_SUCCESS once the FD is out of update mode, PLDM_ERROR otherwise
 */
uint8_t pldm::fwUpdCancel()
{
	TRACING();

	if (fwUpdSendCancel(CANCEL_UPDATE) == PLDM_SUCCESS) {
		return PLDM_SUCCESS;
	}
	if (mLastFwuCompletionCode == NOT_IN_UPDATE_MODE) {
		DBG("<<< CANCEL UPDATE: firmware device is already out of update mode\n");
		return PLDM_SUCCESS;
	}

	ERR("FWU : CancelUpdate failed on GPU {}; the AMC may stay in update mode until it times out\n", mGpuBdf);
	return PLDM_ERROR;
}

/**
 * @brief Stop the current component transfer so the component can be sent again
 *
 * DSP0267 section 12.13: CancelUpdateComponent moves the FD from DOWNLOAD, VERIFY or APPLY back to
 * READY XFER, where it accepts another UpdateComponent. INVALID_STATE_FOR_COMMAND means the FD is in
 * update mode but no component update is in progress, which leaves it ready for UpdateComponent too.
 *
 * @return uint8_t PLDM_SUCCESS when the FD can take UpdateComponent, PLDM_ERROR otherwise
 *         (NOT_IN_UPDATE_MODE, for one, means it has left update mode altogether)
 */
uint8_t pldm::fwUpdCancelComponent()
{
	TRACING();

	if (fwUpdSendCancel(CANCEL_UPDATE_COMPONENT) == PLDM_SUCCESS ||
		mLastFwuCompletionCode == INVALID_STATE_FOR_COMMAND) {
		return PLDM_SUCCESS;
	}

	ERR("FWU : CancelUpdateComponent failed on GPU {} (completion code 0x{:02x})\n", mGpuBdf, mLastFwuCompletionCode);
	return PLDM_ERROR;
}

/**
 * @brief Whether a component of the parsed package should be left untouched
 *
 * A composite package can carry components meant for interfaces other than this one. When a
 * component filter is armed, every component whose ComponentIdentifier does not match it is
 * skipped instead of being pushed to the firmware device.
 *
 * @param comp Index into the parsed package's component image table
 * @return bool True when the component must not be transferred
 */
bool pldm::fwUpdSkipComp(uint8_t comp) const
{
	if (mCompIdFilter == 0) {
		return false;
	}

	return pkg->compImagesInfo.compImages[comp].id != mCompIdFilter;
}

/**
 * @brief Number of components this update will actually transfer
 *
 * Reported to the firmware device in RequestUpdate, so it has to account for the component filter
 * rather than the package's total component count.
 *
 * @return uint16_t Count of components that pass the filter
 */
uint16_t pldm::fwUpdCompCount() const
{
	if (mCompIdFilter == 0) {
		return pkg->compImagesInfo.compImageCount;
	}

	uint16_t count = 0;
	for (int i = 0; i < pkg->compImagesInfo.compImageCount; i++) {
		if (pkg->compImagesInfo.compImages[i].id == mCompIdFilter) {
			count++;
		}
	}

	return count;
}

/**
 * @brief Make sure the FD has the ApplyComplete response and is back in READY XFER
 *
 * The FD moves from APPLY to READY XFER only on receiving a successful response to ApplyComplete
 * (DSP0267 section 7.6 step 4). If that response is lost the FD retries ApplyComplete with the same
 * Instance ID within PT3 of the first try (DSP0240 Table 6), and until it has the response it rejects
 * UpdateComponent and ActivateFirmware.
 *
 * A requester may hold its retry back while it is receiving other traffic, so nothing is sent to the
 * FD until PT3 has passed since the response: a retry that arrives meanwhile is answered again
 * (fwUpdReplayIfRetry()). One GetStatus then confirms the state. GetStatus is optional for the UA
 * (DSP0267 section 7.6 step 3); it is sent only once the FD can no longer be waiting to retry.
 *
 * @return fwuTransferResult
 * @retval fwuTransferResult::Applied The FD reports READY XFER
 * @retval fwuTransferResult::ComponentFailed The FD is still in another update mode state; the caller
 *         shall send CancelUpdateComponent, which returns it to READY XFER (DSP0267 section 12.13)
 * @retval fwuTransferResult::Failed No response to GetStatus, the FD has left update mode, or the
 *         update was interrupted
 */
fwuTransferResult pldm::fwUpdWaitForReadyXfer()
{
	TRACING();
	// PT3 counts from the response to ApplyComplete, given by fwUpdHandleStageResult()
	const bool answered = mFwuLastAnswered.valid && mFwuLastAnswered.cmd == APPLY_COMPLETE;
	const auto listenUntil = (answered ? mFwuLastAnswered.time : std::chrono::steady_clock::now()) +
							 std::chrono::milliseconds(PLDM_PT3_MAX_MS);

	DBG("FWU : GPU {}: listening for an ApplyComplete retry for up to {} ms before GetStatus\n", mGpuBdf,
		PLDM_PT3_MAX_MS);
	while (true) {
		const auto left =
			std::chrono::duration_cast<std::chrono::milliseconds>(listenUntil - std::chrono::steady_clock::now());
		if (left.count() <= 0) {
			break;
		}
		std::vector<uint8_t> msg;
		mctpMsgInfo info = {};
		const uint8_t rxStatus = mctpReceiveMessage(msg, info, left, MCTP_RESPONSE_DELAY_MS,
													[] { return AmcUpdateInterruptGuard::cancelRequested(); });
		if (rxStatus == MCTP_CANCELLED) {
			return fwuTransferResult::Failed;
		}
		if (rxStatus == MCTP_TIMEOUT) {
			break;
		}
		// A message lost on the way is nothing received; a request the FD sent is retried by the FD (DSP0240 PN1)
		if (rxStatus == MCTP_DROPPED) {
			continue;
		}
		if (rxStatus != MCTP_SUCCESS) {
			ERR("FWU : GPU {}: failed to receive from the firmware device\n", mGpuBdf);
			return fwuTransferResult::Failed;
		}
		// Only a request of the FD's (TO set) can be waiting; a response here belongs to no request of ours
		if (!info.tagOwner || msg[0] != PLDM_OVER_MCTP || fwUpdStoreRxMessage(msg, info) != PLDM_SUCCESS ||
			mI2cPldmRead->pldmHdr.request != PLDM_REQUEST) {
			DBG("FWU : Ignoring MCTP message that is not a PLDM request from the firmware device\n");
			continue;
		}
		if (fwUpdReplayIfRetry()) {
			continue;
		}
		// DSP0267 COMMAND_NOT_EXPECTED: nothing else is part of the sequence after ApplyComplete
		DBG("FWU : Command 0x{:02x} after ApplyComplete, respond AMC with COMMAND_NOT_EXPECTED\n",
			mI2cPldmRead->pldmHdr.cmdCode);
		if (respondtoamc(COMMAND_NOT_EXPECTED) != PLDM_SUCCESS) {
			ERR("FWU : Respond to AMC failed...\n");
			return fwuTransferResult::Failed;
		}
	}

	DBG(">>> Send GetStatus\n");
	if (fwUpdCmd(GET_STATUS) != PLDM_SUCCESS) {
		ERR("FWU : GPU {}: GetStatus after ApplyComplete failed\n", mGpuBdf);
		return fwuTransferResult::Failed;
	}
	if (mFwuCurrentState == GETSTATUS_READY_XFER) {
		DBG("<<< GetStatus: READY XFER\n");
		return fwuTransferResult::Applied;
	}
	if (mFwuCurrentState == GETSTATUS_IDLE) {
		ERR("FWU : GPU {}: firmware device left update mode after ApplyComplete\n", mGpuBdf);
		return fwuTransferResult::Failed;
	}
	ERR("GPU {}: firmware device still in state {} {} ms after ApplyComplete, expected READY XFER\n", mGpuBdf,
		mFwuCurrentState, PLDM_PT3_MAX_MS);
	return fwuTransferResult::ComponentFailed;
}

/**
 * @brief Update one component of an update session (DSP0267 section 7.6)
 *
 * Sends UpdateComponent and serves the FD's requests until it has applied the component. When a
 * stage stalls past its Table 2 timer (UA_T2 for the transfer, UA_T3 or UA_T6 for verify and
 * apply), the FD reports a failed transfer, verification or apply, or it is not back in READY XFER
 * after a successful apply (fwUpdWaitForReadyXfer()), the UA sends
 * CancelUpdateComponent (DSP0267 sections 12.7 to 12.9 and 12.12, Table 2) and may resend the same
 * component image (section 12.13), up to FWU_COMPONENT_TRANSFER_ATTEMPTS times in all.
 *
 * @param comp Index of the component in the package
 *
 * @return uint8_t PLDM_SUCCESS once the component is applied and the FD is back in READY XFER,
 *         PLDM_ERROR otherwise
 */
uint8_t pldm::fwUpdComponent(uint8_t comp)
{
	TRACING();
	mCurComp = comp;

	for (int attempt = 1;; attempt++) {
		mProgPercent = 0;
		DBG(">>> Send UpdateComponent for component {}\n", comp + 1);
		if (fwUpdCmd(UPDATE_COMPONENT) != PLDM_SUCCESS) {
			if (!(mFwuCompUpToDate && mCompIdFilter != 0)) {
				ERR("FWU : UpdateComponent Failed!!! \n");
			}
			return PLDM_ERROR;
		}
		DBG("<<< UpdateComponent Success...\n");

		DBG("\n========= Firmware Update Read from FirmwareDevice(FD) for Component :: {} =========\n", comp + 1);
		fwuTransferResult xfer = readFromFD();
		if (xfer == fwuTransferResult::Applied) {
			xfer = fwUpdWaitForReadyXfer();
			if (xfer == fwuTransferResult::Applied) {
				return PLDM_SUCCESS;
			}
		}
		if (xfer == fwuTransferResult::RestartRequired) {
			ERR("AMC of GPU {} asks for the update to be cancelled and run again\n", mGpuBdf);
			return PLDM_ERROR;
		}
		if (xfer == fwuTransferResult::Failed || AmcUpdateInterruptGuard::cancelRequested()) {
			return PLDM_ERROR;
		}

		// StageTimeout or ComponentFailed: the UA shall send CancelUpdateComponent, which returns the FD to
		// READY XFER, ready for another UpdateComponent.
		if (fwUpdCancelComponent() != PLDM_SUCCESS) {
			return PLDM_ERROR;
		}
		if (attempt >= FWU_COMPONENT_TRANSFER_ATTEMPTS) {
			ERR("GPU {}: component {} failed {} times, giving up\n", mGpuBdf, comp + 1, attempt);
			return PLDM_ERROR;
		}
		ERR("GPU {}: resending component {} after CancelUpdateComponent (attempt {}/{})\n", mGpuBdf, comp + 1,
			attempt + 1, FWU_COMPONENT_TRANSFER_ATTEMPTS);
	}
}

/**
 * @brief Initialize pldm firmware update process
 *
 * Parses the firmware package file and runs one update session covering all of its components
 * (DSP0267 section 7.4): QueryDeviceIdentifiers and GetFirmwareParameters, one RequestUpdate, a
 * PassComponentTable per component, then UpdateComponent and the transfer, verify and apply of each
 * component in package order (fwUpdComponent()), and finally ActivateFirmware.
 *
 * Components filtered out by mCompIdFilter are left out of the session: they are not counted in
 * RequestUpdate, not passed in the component table and never transferred.
 *
 * @param pkgFilePath Path to the firmware package file to process
 *
 * @return uint8_t Status of the firmware update initialization
 * @retval PLDM_SUCCESS All firmware update operations completed successfully
 * @retval FWU_COMP_UP_TO_DATE The update is limited to one component (mCompIdFilter) and the FD already has
 *         it at the same or a newer version; CancelUpdate took the FD out of update mode and nothing was
 *         flashed. When CancelUpdate fails, PLDM_ERROR is returned instead
 * @retval PLDM_ERROR File access error, parsing failure, or command execution error
 *
 * @note This function performs the complete firmware update workflow
 * @note Automatically sends CANCEL_UPDATE commands on failure for cleanup
 * @note Manages file operations and closes file handle before returning
 */
uint8_t pldm::fwUpdInitialize(const char *pkgFilePath)
{
	TRACING();
	uint8_t ret = PLDM_ERROR;

	// Inventory, before the FD is asked to enter update mode
	fwupd_cmds_t inventoryCmds[] = {{"QueryDeviceIdentifiers", QUERY_DEVICE_IDENTIFIERS},
									{"GetFirmwareParameters", GET_FIRMWARE_PARAMETERS}};

	// Initializing pldm Firmware Update variables to Zero
	mReqUpdate = {};
	mPassCompTable = {};
	mUpdComp = {};
	mLastFwuCompletionCode = PLDM_SUCCESS;
	mFwuCompUpToDate = false;
	mFwuLastAnswered = {};
	mSvnDelayComps.clear();

	// Track whether an update session has been established on the device
	// (RequestUpdate succeeded). When true, we must send CancelUpdate on any
	// early return so the device does not stay stuck in update mode.
	bool updateStarted = false;
	uint8_t finalStatus = PLDM_ERROR;

	// Closes the package file, frees the parsed package, and sends CancelUpdate
	// if an update session was started but the flow did not complete successfully.
	auto cleanupAndReturn = [&](uint8_t status) -> uint8_t {
		finalStatus = status;
		if (status != PLDM_SUCCESS && AmcUpdateInterruptGuard::cancelRequested()) {
			ERR("Firmware update of GPU {} interrupted{}\n", mGpuBdf,
				updateStarted ? ", cancelling the update on the AMC" : "");
		}
		if (updateStarted && status != PLDM_SUCCESS && mLastFwuCompletionCode != NOT_IN_UPDATE_MODE) {
			(void)fwUpdCancel();
		}
		pkg.reset();
		if (mCompFp != NULL) {
			fclose(mCompFp);
			mCompFp = NULL;
		}
		return finalStatus;
	};

	DBG("\n=====================AMC Firmware File Parser===============================\n");
	if (FOPEN_S(&mCompFp, pkgFilePath, "rb") != 0 || mCompFp == NULL) {
		ERR("Failed to open package file: {}\n", pkgFilePath);
		return PLDM_ERROR;
	}

	uint8_t result = fwpkgParseInfo(pkgFilePath);
	if (result != PLDM_SUCCESS) {
		ERR("Failed to parse firmware package info from file: {}\n", pkgFilePath);
		return cleanupAndReturn(PLDM_ERROR);
	} else {
		DBG("Firmware package info parsed successfully from file: {}\n", pkgFilePath);
	}
	DBG("Firmware package info parsed successfully from AMC img file for GPU {}\n", mGpuBdf);

	// A filtered update has nothing to do when the package does not carry the requested component.
	// Report it rather than sending RequestUpdate with a component count of zero.
	if (mCompIdFilter != 0 && fwUpdCompCount() == 0) {
		ERR("Firmware package '{}' does not contain a component with identifier 0x{:04X}.\n", pkgFilePath,
			mCompIdFilter);
		return cleanupAndReturn(PLDM_ERROR);
	}

	// If the user requested --force, make sure every component image in the package
	// advertises the ForceUpdate capability (bit 0 of ComponentOptions per DSP0267).
	// Fail fast before any PLDM traffic is sent so the caller gets a clear reason.
	if (mForceUpdate) {
		for (int i = 0; i < pkg->compImagesInfo.compImageCount; i++) {
			if (fwUpdSkipComp((uint8_t)i)) {
				continue;
			}
			if (!pkg->compImagesInfo.compImages[i].compOptions.bits.bit0) {
				ERR("Force update requested for GPU {} but firmware image '{}' is not "
					"downgradable: ForceUpdate bit is not set in ComponentOptions for component {}.\n",
					mGpuBdf, pkgFilePath, i);
				return cleanupAndReturn(PLDM_ERROR);
			}
		}
		DBG("Force update requested and all {} component(s) advertise the ForceUpdate capability.\n", fwUpdCompCount());
	}

	for (int i = 0; i < pkg->compImagesInfo.compImageCount; i++) {
		if (fwUpdSkipComp((uint8_t)i)) {
			DBG("Component Number = {} skipped: identifier 0x{:04X} does not match the requested 0x{:04X}\n", i + 1,
				pkg->compImagesInfo.compImages[i].id, mCompIdFilter);
			continue;
		}
		DBG("Component Number = {}\n", i + 1);
		DBG("Offset = {} & Size = {}\n", pkg->compImagesInfo.compImages[i].compLocOffset,
			pkg->compImagesInfo.compImages[i].compSize);
	}

	// Components of the package this update covers, in package order
	std::vector<uint8_t> comps;
	for (uint8_t n = 0; n < pkg->compImagesInfo.compImageCount; n++) {
		if (!fwUpdSkipComp(n)) {
			comps.push_back(n);
		}
	}
	if (comps.empty()) {
		ERR("Firmware package '{}' contains no component to update.\n", pkgFilePath);
		return cleanupAndReturn(PLDM_ERROR);
	}

	// One update session covers every component (DSP0267 section 7.4): inventory, RequestUpdate once,
	// PassComponentTable for each component, then UpdateComponent and the transfer for each in turn.
	DBG("\n========= Firmware Update Inventory =========\n");
	for (const auto &inv : inventoryCmds) {
		if (AmcUpdateInterruptGuard::cancelRequested()) {
			return cleanupAndReturn(PLDM_ERROR);
		}
		DBG(">>> Send {}\n", inv.name.c_str());
		if (fwUpdCmd((uint8_t)inv.cmd) != PLDM_SUCCESS) {
			ERR("FWU : {} Failed!!! \n", inv.name.c_str());
			return cleanupAndReturn(PLDM_ERROR);
		}
		DBG("<<< {} Success...\n", inv.name.c_str());
	}

	// Decide, from the inventory, which components UpdateComponent asks to delay the SVN update for
	fwUpdPlanSvnDelay(comps);

	if (AmcUpdateInterruptGuard::cancelRequested()) {
		return cleanupAndReturn(PLDM_ERROR);
	}
	mCurComp = comps.front();
	DBG(">>> Send RequestUpdate\n");
	ret = fwUpdCmd(REQUEST_UPDATE);
	// If RequestUpdate fails because the device is already in update
	// mode (0x81), it is carrying a stale session from a previous
	// attempt. Cancel that session and retry RequestUpdate once - the
	// same recovery amctool performs.
	if (ret != PLDM_SUCCESS && mLastFwuCompletionCode == ALREADY_IN_UPDATE_MODE) {
		DBG("FWU : RequestUpdate reported ALREADY_IN_UPDATE_MODE; cancelling stale session and retrying\n");
		(void)fwUpdCancel();
		ret = fwUpdCmd(REQUEST_UPDATE);
	}
	if (ret != PLDM_SUCCESS) {
		ERR("FWU : RequestUpdate Failed!!! \n");
		return cleanupAndReturn(ret);
	}
	DBG("<<< RequestUpdate Success...\n");
	// The device is now in update mode and must receive CancelUpdate on any early return from here on.
	updateStarted = true;

	// DSP0267 section 12.4: one PassComponentTable per component in ascending order of index, the
	// TransferFlag marking the start, middle and end of the table.
	for (size_t k = 0; k < comps.size(); k++) {
		if (AmcUpdateInterruptGuard::cancelRequested()) {
			return cleanupAndReturn(PLDM_ERROR);
		}
		mCurComp = comps[k];
		if (comps.size() == 1) {
			mPassCompTransferFlag = TRANSFERFLAG_STARTANDEND;
		} else if (k == 0) {
			mPassCompTransferFlag = TRANSFERFLAG_START;
		} else if (k + 1 == comps.size()) {
			mPassCompTransferFlag = TRANSFERFLAG_END;
		} else {
			mPassCompTransferFlag = TRANSFERFLAG_MIDDLE;
		}
		DBG(">>> Send PassComponentTable for component {} (TransferFlag 0x{:02x})\n", mCurComp + 1,
			mPassCompTransferFlag);
		if (fwUpdCmd(PASS_COMPONENT_TABLE) != PLDM_SUCCESS) {
			ERR("FWU : PassComponentTable Failed!!! \n");
			return cleanupAndReturn(PLDM_ERROR);
		}
		DBG("<<< PassComponentTable Success...\n");
	}

	// DSP0267 section 7.6 step 5: each component image in the order it is listed in the package
	for (uint8_t n : comps) {
		if (AmcUpdateInterruptGuard::cancelRequested()) {
			return cleanupAndReturn(PLDM_ERROR);
		}
		if (fwUpdComponent(n) != PLDM_SUCCESS) {
			// The one component asked for is already installed: the session is cancelled, nothing is flashed
			if (mFwuCompUpToDate && mCompIdFilter != 0) {
				// The skip counts as passed only once the FD has left update mode; otherwise the AMC may stay
				// in update mode, which is a failure. cleanupAndReturn() must not cancel a second time.
				const uint8_t cancelResult = fwUpdCancel();
				updateStarted = false;
				return cleanupAndReturn(cancelResult == PLDM_SUCCESS ? FWU_COMP_UP_TO_DATE : PLDM_ERROR);
			}
			return cleanupAndReturn(PLDM_ERROR);
		}
	}

	// fwUpdComponent() has seen the FD back in READY XFER after every component, where ActivateFirmware is accepted
	DBG("\n========= Activate Firmware for all Components =========\n");
	// Last point at which the update can be cancelled: once ActivateFirmware is sent the FD
	// finishes activation even if CancelUpdate follows (DSP0267 section 7.6).
	if (AmcUpdateInterruptGuard::cancelRequested()) {
		return cleanupAndReturn(PLDM_ERROR);
	}
	DBG(">>> Send ActivateFirmware\n");
	if (fwUpdCmd(ACTIVATE_FIRMWARE) != PLDM_SUCCESS) {
		ERR("FWU : Failed!!! Activate Firmware\n");
		return cleanupAndReturn(PLDM_ERROR);
	}
	DBG("<<< ActivateFirmware Success...\n");
	DBG("Firmware Update and Activation completed successfully for GPU {}\n", mGpuBdf);

	// ActivateFirmware succeeded (or the device already self-activated) - the
	// update session is finished so no CancelUpdate is required.
	updateStarted = false;

	return cleanupAndReturn(PLDM_SUCCESS);
}

/**
 * @brief Read the capabilities and components of a GetFirmwareParameters response (DSP0267 11.2)
 *
 * Walks the response header (Table 18) and every ComponentParameterTable entry (Table 19), keeping each
 * entry's classification, identifier, classification index and CapabilitiesDuringUpdate. Version strings
 * are only skipped over, so an empty one, one of any string type, or a table without a firmware-class
 * component does not hide the SVN capabilities. parseFwParamResponse() reads the version separately.
 *
 * @param payload PLDM payload of the response, from the completion code on
 *
 * @return amcFwParamTable The table; complete is set only when all ComponentCount entries were read whole
 */
amcFwParamTable amcParseFwParamTable(std::span<const uint8_t> payload)
{
	amcFwParamTable table;
	// CompletionCode, CapabilitiesDuringUpdate (4), ComponentCount (2), image set version string type and
	// length, active (bytes 7-8) then pending (bytes 9-10)
	constexpr size_t kHeaderLen = 11;
	// Fixed part of a ComponentParameterTable entry, before its two version strings
	constexpr size_t kEntryFixedLen = 39;
	const auto u16 = [&](size_t at) { return static_cast<uint16_t>(payload[at] | (payload[at + 1] << 8)); };
	const auto u32 = [&](size_t at) {
		return static_cast<uint32_t>(payload[at]) | (static_cast<uint32_t>(payload[at + 1]) << 8) |
			   (static_cast<uint32_t>(payload[at + 2]) << 16) | (static_cast<uint32_t>(payload[at + 3]) << 24);
	};

	if (payload.size() < kHeaderLen || payload[0] != PLDM_SUCCESS) {
		return table;
	}
	table.headerValid = true;
	table.fdCapabilities = u32(1);
	table.componentCount = u16(5);

	size_t offset = kHeaderLen + payload[8] + payload[10];
	if (offset > payload.size()) {
		return table; // cut off in the image set version strings
	}
	for (uint16_t i = 0; i < table.componentCount; i++) {
		if (offset + kEntryFixedLen > payload.size()) {
			return table;
		}
		const size_t entrySize = kEntryFixedLen + payload[offset + 10] + payload[offset + 24];
		if (offset + entrySize > payload.size()) {
			return table;
		}
		// Bytes 19-22 PendingComponentComparisonStamp, byte 24 PendingComponentVersionStringLength
		const bool pendingImage = payload[offset + 24] != 0 || u32(offset + 19) != 0;
		table.comps.push_back({u16(offset), u16(offset + 2), payload[offset + 4], u32(offset + 35), pendingImage});
		offset += entrySize;
	}
	table.complete = true;
	return table;
}

/**
 * @brief Find a component of a GetFirmwareParameters table
 *
 * Prefers the entry whose ComponentClassification and ComponentIdentifier both match, and falls back
 * to the first entry with a matching ComponentIdentifier, since the identifier alone distinguishes the
 * component images of an FD (DSP0267 Table 19).
 *
 * @param table Table read by amcParseFwParamTable()
 * @param classification ComponentClassification to look for
 * @param identifier ComponentIdentifier to look for
 *
 * @return const amcFwParamComp* The entry, or nullptr when the FD did not report the component
 */
const amcFwParamComp *amcFindFwParamComp(const amcFwParamTable &table, uint16_t classification, uint16_t identifier)
{
	const amcFwParamComp *byId = nullptr;
	for (const auto &c : table.comps) {
		if (c.identifier != identifier) {
			continue;
		}
		if (c.classification == classification) {
			return &c;
		}
		if (byId == nullptr) {
			byId = &c;
		}
	}
	return byId;
}

/**
 * @brief Components of a GetFirmwareParameters table whose security revision is pending
 *
 * A component is pending when it supports SVN update requests (bit 3 of its CapabilitiesDuringUpdate,
 * DSP0267 Table 19) and reports its SVN as not at the latest level (bit 4, valid only with bit 3).
 *
 * @param table Table read by amcParseFwParamTable()
 *
 * @return std::vector<amcFwParamComp> Copies of the pending entries, in table order
 */
std::vector<amcFwParamComp> amcPendingSvnComps(const amcFwParamTable &table)
{
	std::vector<amcFwParamComp> pending;
	constexpr uint32_t kPending = FWU_COMP_CAP_SVN_UPDATE_REQUEST | FWU_COMP_CAP_SVN_NOT_LATEST;
	for (const auto &c : table.comps) {
		if ((c.capabilities & kPending) == kPending) {
			pending.push_back(c);
		}
	}
	return pending;
}

/**
 * @brief SVN state of an FD from its GetFirmwareParameters table
 *
 * Meaningful only for a complete table: a component missing from a partial one may be the pending one.
 *
 * @param table Table read by amcParseFwParamTable()
 *
 * @return amcSvnState Unsupported when the FD (bit 9 of its CapabilitiesDuringUpdate, Table 18) or every
 *         component (bit 3, Table 19) lacks SVN update request support, Pending when a component's SVN is
 *         not at the latest level, Latest otherwise
 */
amcSvnState amcSvnStateOf(const amcFwParamTable &table)
{
	if (!(table.fdCapabilities & FWU_FD_CAP_SVN_UPDATE_REQUEST)) {
		return amcSvnState::Unsupported;
	}
	const bool anySupported = std::ranges::any_of(
		table.comps, [](const amcFwParamComp &c) { return (c.capabilities & FWU_COMP_CAP_SVN_UPDATE_REQUEST) != 0; });
	if (!anySupported) {
		return amcSvnState::Unsupported;
	}
	return amcPendingSvnComps(table).empty() ? amcSvnState::Latest : amcSvnState::Pending;
}

/**
 * @brief Choose the components whose security revision number (SVN) update is delayed
 *
 * An update leaves the SVN alone, so older firmware can still be installed: UpdateComponent requests the
 * Security Revision Number Delayed Update (DSP0267 Table 31). The SVN is committed later, explicitly, with
 * UpdateSecurityRevision (section 12.19).
 *
 * The delay is requested for a component whose new image supports it (bit 3 of its ComponentOptions in the
 * package, Table 6) and that the FD running the update supports it for: bit 9 of the FD
 * CapabilitiesDuringUpdate (Table 18) and bit 3 of the component's own CapabilitiesDuringUpdate (Table 19).
 * An FD that reports bit 9 clear is updated exactly as before.
 *
 * Raising an SVN cannot be undone, so an unknown answer is taken as yes: when the FD's response cannot be
 * read, or its component table is incomplete, the delay is requested for every component whose image
 * supports it. An FD that cannot honour it leaves it out of UpdateOptionFlagsEnabled, which
 * fwUpdUpdateComponentResp() reports. A complete table is the FD's answer, not an unknown one: a component
 * it does not list gets no delay, like one it lists without bit 3, as the FD reports no SVN update request
 * support for it.
 *
 * @param table  The FD's GetFirmwareParameters table from the inventory of this update
 * @param images The package components this update covers
 *
 * @return amcSvnDelayPlan The components to delay, and whether the table was unreadable
 */
amcSvnDelayPlan amcPlanSvnDelay(const amcFwParamTable &table, const std::vector<amcSvnImage> &images)
{
	amcSvnDelayPlan plan;
	if (table.headerValid && !(table.fdCapabilities & FWU_FD_CAP_SVN_UPDATE_REQUEST)) {
		return plan;
	}
	plan.tableUnreadable = !table.complete;
	for (const amcSvnImage &img : images) {
		if (!img.supportsSvnUpdate) {
			continue;
		}
		if (table.complete) {
			// Not listed, or listed without bit 3: the FD reports no SVN update request support for it
			const amcFwParamComp *fd = amcFindFwParamComp(table, img.classification, img.identifier);
			if (fd == nullptr || !(fd->capabilities & FWU_COMP_CAP_SVN_UPDATE_REQUEST)) {
				continue;
			}
		}
		plan.delayed.push_back(img.identifier);
	}
	return plan;
}

/**
 * @brief UpdateOptionFlags of an UpdateComponent request (DSP0267 Table 31)
 *
 * @param forceUpdate Bit 0, Force Update of the component
 * @param delaySvn    Bit 2, Security Revision Number Delayed Update
 *
 * @return uint32_t The flags
 */
uint32_t amcUpdateOptionFlags(bool forceUpdate, bool delaySvn)
{
	return (forceUpdate ? FWU_FORCEUPDATE : 0u) | (delaySvn ? FWU_SVN_DELAYED_UPDATE : 0u);
}

/**
 * @brief Choose the components of this update whose SVN update is delayed (amcPlanSvnDelay())
 *
 * Uses the GetFirmwareParameters response of the inventory, from the firmware running during the update.
 * An update from firmware without SVN control therefore cannot delay the SVN of the new firmware, even
 * when the new firmware supports it.
 *
 * @param comps Package indexes of the components this update covers
 */
void pldm::fwUpdPlanSvnDelay(const std::vector<uint8_t> &comps)
{
	TRACING();
	std::vector<amcSvnImage> images;
	for (uint8_t n : comps) {
		const auto &img = pkg->compImagesInfo.compImages[n];
		images.push_back({img.compClassification, img.id, img.compOptions.bits.bit3 != 0});
		DBG("FWU: component 0x{:04x}: package ComponentOptions 0x{:04x}\n", img.id, img.compOptions.value);
	}
	const amcFwParamTable table = amcParseFwParamTable(mFwParamRawData);
	DBG("FWU: FD CapabilitiesDuringUpdate 0x{:08x}, {} of {} component(s) read{}\n", table.fdCapabilities,
		table.comps.size(), table.componentCount, table.complete ? "" : " (table incomplete)");
	for (const amcFwParamComp &c : table.comps) {
		DBG("FWU: AMC component 0x{:04x}: CapabilitiesDuringUpdate 0x{:08x}\n", c.identifier, c.capabilities);
	}

	const amcSvnDelayPlan plan = amcPlanSvnDelay(table, images);
	mSvnDelayComps = plan.delayed;
	if (plan.tableUnreadable && !plan.delayed.empty()) {
		INFO("The firmware parameters of the AMC of GPU {} could not be read in full; the SVN update is delayed "
			 "for every component whose image supports it\n",
			 mGpuBdf);
	}
	for (const uint16_t id : plan.delayed) {
		DBG("FWU: component 0x{:04x}: SVN update delayed\n", id);
	}
}

/**
 * @brief Send GetFirmwareParameters and read its component table for an SVN decision
 *
 * Unlike getFirmwareParameters(), the version strings are not decoded, so a version the version
 * display refuses does not stop an SVN decision.
 *
 * @return uint8_t PLDM_SUCCESS when the whole table was read, PLDM_ERROR otherwise
 */
uint8_t pldm::readFwParamTable()
{
	TRACING();
	mFwParamRawData.clear();
	mFwParamTable = {};
	// fwUpdCmd() hands the response to fwUpdateResp(), which fills mFwParamTable from it
	if (fwUpdCmd(GET_FIRMWARE_PARAMETERS) != PLDM_SUCCESS) {
		ERR("FWU: GET_FIRMWARE_PARAMETERS command failed on GPU {}\n", mGpuBdf);
		return PLDM_ERROR;
	}
	if (!mFwParamTable.complete) {
		ERR("The AMC of GPU {} returned an incomplete component table ({} of {} component(s), {} bytes)\n", mGpuBdf,
			mFwParamTable.comps.size(), mFwParamTable.componentCount, mFwParamRawData.size());
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Read the security revision number (SVN) state of the AMC
 *
 * Uses the GetFirmwareParameters response the AMC firmware version was read from, which discovery reads just
 * before, and sends GetFirmwareParameters only when there is none, as for --dump 54 alone. The AMC is not
 * changed.
 *
 * @param[out] state The SVN state, see amcSvnStateOf()
 *
 * @return uint8_t PLDM_SUCCESS, or PLDM_ERROR when the component table cannot be read in full
 */
uint8_t pldm::getSvnState(amcSvnState &state)
{
	TRACING();
	// The response the version was read from carries the component table too, so it is not requested again
	if (!mFwParamTable.headerValid) {
		if (readFwParamTable() != PLDM_SUCCESS) {
			return PLDM_ERROR;
		}
	} else if (!mFwParamTable.complete) {
		ERR("The AMC of GPU {} returned an incomplete component table ({} of {} component(s), {} bytes)\n", mGpuBdf,
			mFwParamTable.comps.size(), mFwParamTable.componentCount, mFwParamRawData.size());
		return PLDM_ERROR;
	} else {
		DBG("FWU: SVN state of GPU {} from the GetFirmwareParameters response read for the version\n", mGpuBdf);
	}
	state = amcSvnStateOf(mFwParamTable);
	DBG("FWU: SVN state of the AMC of GPU {}: {}\n", mGpuBdf,
		state == amcSvnState::Pending ? "pending" : (state == amcSvnState::Latest ? "latest" : "unsupported"));
	return PLDM_SUCCESS;
}

/**
 * @brief Commit the pending security revision numbers (SVN) of the running firmware
 *
 * After an update that delayed the SVN update, the AMC keeps accepting the older firmware until the SVN
 * is committed. This sends UpdateSecurityRevision (DSP0267 section 12.19) for every component whose SVN is
 * pending, with the ComponentClassification, ComponentIdentifier and ComponentClassificationIndex the AMC
 * itself reports, then reads the firmware parameters again to confirm that none is pending any more.
 * The command is accepted only in IDLE, so an AMC in the middle of a firmware update is left alone,
 * nothing is decided on an incomplete component table, and nothing is sent while new firmware waits for
 * the system reset that activates it.
 *
 * @param[out] committed ComponentIdentifiers the AMC accepted UpdateSecurityRevision for, and the one it did
 *                       not answer for, as it may have committed it; confirmed as committed only when the
 *                       result is Committed
 *
 * @return amcSvnCommit Committed, AlreadyLatest when nothing was pending, Unsupported when the AMC has no
 *         SVN control, Busy when the AMC is not in IDLE, PendingActivation when new firmware is not active
 *         yet, Failed otherwise (the reason is logged)
 */
amcSvnCommit pldm::commitSvn(std::vector<uint16_t> &committed)
{
	TRACING();
	committed.clear();
	if (!isI2cOpen()) {
		ERR("Failed to initialize I2C interface\n");
		return amcSvnCommit::Failed;
	}

	if (fwUpdCmd(GET_STATUS) != PLDM_SUCCESS) {
		ERR("No GetStatus response from the AMC of GPU {}\n", mGpuBdf);
		return amcSvnCommit::Failed;
	}
	if (mFwuCurrentState != GETSTATUS_IDLE) {
		ERR("AMC of GPU {} is not idle (GetStatus CurrentState {}); a firmware update may be in progress\n", mGpuBdf,
			mFwuCurrentState);
		return amcSvnCommit::Busy;
	}

	if (readFwParamTable() != PLDM_SUCCESS) {
		ERR("Failed to read the firmware parameters of the AMC of GPU {}\n", mGpuBdf);
		return amcSvnCommit::Failed;
	}
	const amcSvnState state = amcSvnStateOf(mFwParamTable);
	if (state == amcSvnState::Unsupported) {
		DBG("FWU: AMC of GPU {} does not support SVN update requests (FD CapabilitiesDuringUpdate 0x{:08x})\n", mGpuBdf,
			mFwParamTable.fdCapabilities);
		return amcSvnCommit::Unsupported;
	}
	// UpdateSecurityRevision acts on the running image only (section 12.19). Right after an update the new
	// image waits for the system reset that activates it, and committing now would commit the old one.
	const bool newImagePending =
		std::ranges::any_of(mFwParamTable.comps, [](const amcFwParamComp &c) { return c.pendingImage; });
	if (newImagePending) {
		return amcSvnCommit::PendingActivation;
	}
	if (state == amcSvnState::Latest) {
		return amcSvnCommit::AlreadyLatest;
	}

	std::vector<amcFwParamComp> accepted;
	for (const amcFwParamComp &comp : amcPendingSvnComps(mFwParamTable)) {
		mSvnTarget = comp;
		DBG(">>> Send UpdateSecurityRevision: class=0x{:04x} id=0x{:04x} idx=0x{:02x}\n", comp.classification,
			comp.identifier, comp.classificationIndex);
		if (fwUpdCmd(UPDATE_SECURITY_REVISION) != PLDM_SUCCESS) {
			if (mLastFwuCompletionCode == PLDM_ERROR) {
				// The AMC may have committed before its response was lost, so report the component with the
				// accepted ones: the caller warns that their SVN may already be committed
				ERR("No UpdateSecurityRevision response from the AMC of GPU {} for component 0x{:04x}\n", mGpuBdf,
					comp.identifier);
				committed.push_back(comp.identifier);
			}
			return amcSvnCommit::Failed;
		}
		DBG("<<< UpdateSecurityRevision Success...\n");
		accepted.push_back(comp);
		committed.push_back(comp.identifier);
	}

	// The AMC accepted every request. Each of those components must now be reported again, still with SVN
	// update request support, and with its SVN at the latest level; anything else is not a confirmed commit.
	if (readFwParamTable() != PLDM_SUCCESS) {
		ERR("Failed to read the firmware parameters of the AMC of GPU {} to confirm the SVN commit\n", mGpuBdf);
		return amcSvnCommit::Failed;
	}
	for (const amcFwParamComp &comp : accepted) {
		// Exact match: the lookup by identifier alone that the update planner allows would let another
		// classification or index with the same identifier confirm this commit
		const auto it = std::ranges::find_if(mFwParamTable.comps, [&comp](const amcFwParamComp &c) {
			return c.classification == comp.classification && c.identifier == comp.identifier &&
				   c.classificationIndex == comp.classificationIndex;
		});
		const amcFwParamComp *now = it == mFwParamTable.comps.end() ? nullptr : &*it;
		const char *problem = nullptr;
		if (now == nullptr) {
			problem = "no longer reports the component";
		} else if (!(now->capabilities & FWU_COMP_CAP_SVN_UPDATE_REQUEST)) {
			problem = "now reports no SVN update request support for it";
		} else if (now->capabilities & FWU_COMP_CAP_SVN_NOT_LATEST) {
			problem = "still reports its security revision as pending";
		}
		if (problem != nullptr) {
			ERR("AMC of GPU {} accepted UpdateSecurityRevision for component 0x{:04x}, but {}\n", mGpuBdf,
				comp.identifier, problem);
			return amcSvnCommit::Failed;
		}
	}
	return amcSvnCommit::Committed;
}

/**
 * @brief Send GET_FIRMWARE_PARAMETERS command and cache the parsed response.
 *
 * Sends PLDM firmware update command GET_FIRMWARE_PARAMETERS (0x02) to the AMC
 * and stores the raw response payload in mFwParamRawData. On success the
 * parsed ActiveComponentImageSetVersionString is stored in mFwParamActiveVersion.
 *
 * The response usually spans several MCTP packets; mctpReceiveMessage() reassembles
 * it and fwUpdateResp() copies the PLDM payload into mFwParamRawData. After
 * fwUpdCmd() returns, this function calls parseFwParamResponse() to decode it.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure.
 *
 * @note Follows DSP0267 section 11.2.
 * @note On success mFwParamsInitialized is set to true and mFwParamActiveVersion
 *       holds the active component image set version string.
 */
uint8_t pldm::getFirmwareParameters()
{
	TRACING();

	mFwParamRawData.clear();
	mFwParamTable = {};
	mFwParamsInitialized = false;
	mFwParamActiveVersion.clear();

	DBG("\n========= GetFirmwareParameters GPU {} =========\n", mGpuBdf);
	DBG(">>> Send GetFirmwareParameters\n");

	if (fwUpdCmd(GET_FIRMWARE_PARAMETERS) != PLDM_SUCCESS) {
		ERR("FWU: GET_FIRMWARE_PARAMETERS command failed on GPU {}\n", mGpuBdf);
		return PLDM_ERROR;
	}

	DBG("<<< GetFirmwareParameters received {} bytes of payload\n", mFwParamRawData.size());

	return parseFwParamResponse();
}

/**
 * @brief Parse the GET_FIRMWARE_PARAMETERS response buffer per DSP0267 section 11.2.
 *
 * Decodes the PLDM payload accumulated in mFwParamRawData. Walks the
 * ComponentParameterTable (DSP0267 Table 19) and extracts the
 * ActiveComponentVersionString from the first entry whose ComponentClassification
 * is COMP_CLASS_FIRMWARE (0x000A).
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure.
 *
 * @note On success mFwParamsInitialized is set to true and mFwParamActiveVersion
 *       contains the ActiveComponentVersionString of the matched component.
 */
uint8_t pldm::parseFwParamResponse()
{
	TRACING();

	const uint8_t *payload = mFwParamRawData.data();
	const size_t len = mFwParamRawData.size();

	// DSP0267 section 11.2 Table 18 - GET_FIRMWARE_PARAMETERS response layout:
	constexpr size_t kResponseHeaderLen = 11;

	if (len < kResponseHeaderLen) {
		ERR("FWU: GET_FIRMWARE_PARAMETERS response too short ({} bytes, need at least {})\n", len, kResponseHeaderLen);
		return PLDM_ERROR;
	}

	// Byte 0: CompletionCode
	if (payload[0] != PLDM_SUCCESS) {
		ERR("FWU: GET_FIRMWARE_PARAMETERS completion code 0x{:02x}\n", payload[0]);
		return PLDM_ERROR;
	}

	// Bytes 5-6: ComponentCount (little-endian uint16)
	const uint16_t compCount = static_cast<uint16_t>(payload[5]) | (static_cast<uint16_t>(payload[6]) << 8);
	DBG("FWU: ComponentCount = {}\n", compCount);

	if (compCount == 0) {
		ERR("FWU: GET_FIRMWARE_PARAMETERS: no components reported\n");
		return PLDM_ERROR;
	}

	// Bytes 8 and 10: image-set version string lengths — used only to skip to
	// the start of the ComponentParameterTable.
	const uint8_t imgSetActiveLen = payload[8];
	const uint8_t imgSetPendingLen = payload[10];

	// Offset to the first ComponentParameterTable entry
	size_t tableOffset = kResponseHeaderLen + imgSetActiveLen + imgSetPendingLen;

	// DSP0267 Table 19 - ComponentParameterTable entry fixed header size
	constexpr size_t kCompParamEntryFixedLen = 39;

	// Walk each ComponentParameterTable entry (DSP0267 Table 19)
	for (uint16_t i = 0; i < compCount; ++i) {
		if (tableOffset + kCompParamEntryFixedLen > len) {
			ERR("FWU: component parameter table entry {} truncated\n", i);
			return PLDM_ERROR;
		}

		const uint8_t *entry = payload + tableOffset;

		const uint16_t classification = static_cast<uint16_t>(entry[0]) | (static_cast<uint16_t>(entry[1]) << 8);
		const uint16_t identifier = static_cast<uint16_t>(entry[2]) | (static_cast<uint16_t>(entry[3]) << 8);
		const uint8_t activeCompVerStrLen = entry[10];
		const uint8_t pendingCompVerStrLen = entry[24];
		const size_t entrySize = kCompParamEntryFixedLen + activeCompVerStrLen + pendingCompVerStrLen;

		DBG("FWU: component[{}]: classification=0x{:04x} identifier=0x{:04x} "
			"activeCompVerStrLen={}\n",
			i, classification, identifier, activeCompVerStrLen);

		if (tableOffset + entrySize > len) {
			ERR("FWU: component parameter table entry {} version string truncated\n", i);
			return PLDM_ERROR;
		}

		// Match AMC firmware component by classification
		if (classification == COMP_CLASS_FIRMWARE) {
			if (activeCompVerStrLen > 0) {
				const std::span<const uint8_t> version{entry + kCompParamEntryFixedLen, activeCompVerStrLen};
				// DSP0267 Table 19 ActiveComponentVersionString: the AMC reports it as an ASCII string, so
				// anything that is not printable ASCII is a damaged reply, which must not reach the output
				// (a JSON writer rejects bytes that are not UTF-8).
				if (!std::ranges::all_of(version, [](uint8_t c) { return c >= 0x20 && c <= 0x7E; })) {
					ERR("FWU: AMC version string on GPU {} is not printable ASCII\n", mGpuBdf);
					hexdump(version.data(), static_cast<unsigned int>(version.size()));
					return PLDM_ERROR;
				}
				mFwParamActiveVersion = std::string(version.begin(), version.end());
				mFwParamsInitialized = true;
				mFwParamsReadAt = std::chrono::steady_clock::now();
				DBG("FWU: AMC ActiveComponentVersionString (class=0x{:04x}) = \"{}\"\n", classification,
					mFwParamActiveVersion.c_str());
				return PLDM_SUCCESS;
			}
		}

		tableOffset += entrySize;
	}

	ERR("FWU: no firmware component (0x{:04x}) found in "
		"ComponentParameterTable\n",
		COMP_CLASS_FIRMWARE);
	return PLDM_ERROR;
}
