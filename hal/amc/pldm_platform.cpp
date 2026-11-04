/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "pldm_platform.h"
#include "pldm.h"
#include "pldm_constants.h"
#include <sstream>
#include <cstddef>
#include <cstring>

/**
 * @brief Fills the payload for PLDM platform commands
 *
 * Constructs the payload for various PLDM platform commands based on the command code.
 * The PDR header is based on DSP0248 specification.
 *
 * @param[in] cmd The PLDM command code
 * @param[in] size The size of the payload
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfFillPayload(uint8_t cmd, uint8_t size)
{
	TRACING();
	uint8_t offset = 0;
	uint8_t *payloadPtr = mI2cPldmWrite->respPayload;
	memset(mI2cPldmWrite->respPayload, 0, size);
	switch (cmd) {
	case PLDM_GET_PDR_REPOSITORY_INFO:
		DBG("PLDM Platform: Get PDR Repository Info payload filled\n");
		payloadPtr[0] = crc8Smbus(payloadPtr, size - 1);
		break;
	case PLDM_GET_PDR:
		offset = 0;
		memcpy(payloadPtr + offset, &pfPdrReq.recordHandle, sizeof(pfPdrReq.recordHandle));
		offset += sizeof(pfPdrReq.recordHandle);
		memcpy(payloadPtr + offset, &pfPdrReq.dataTransferHandle, sizeof(pfPdrReq.dataTransferHandle));
		offset += sizeof(pfPdrReq.dataTransferHandle);
		payloadPtr[offset] = pfPdrReq.transferOpFlag;
		offset += sizeof(pfPdrReq.transferOpFlag);
		memcpy(payloadPtr + offset, &pfPdrReq.requestCount, sizeof(pfPdrReq.requestCount));
		offset += sizeof(pfPdrReq.requestCount);
		memcpy(payloadPtr + offset, &pfPdrReq.recordChangeNumber, sizeof(pfPdrReq.recordChangeNumber));
		DBG("PLDM Platform: Get PDR payload filled\n");
		offset += sizeof(pfPdrReq.recordChangeNumber);
		payloadPtr[offset] = crc8Smbus(payloadPtr, offset - 1);
		break;
	case PLDM_GET_SENSOR_READING:
		offset = 0;
		memcpy(payloadPtr + offset, &pfSensorReadingReq.sensorId, sizeof(pfSensorReadingReq.sensorId));
		offset += sizeof(pfSensorReadingReq.sensorId);
		payloadPtr[offset] = pfSensorReadingReq.rearmEventState;
		offset += sizeof(pfSensorReadingReq.rearmEventState);
		DBG("PLDM Platform: Get Sensor Reading payload filled\n");
		payloadPtr[offset] = crc8Smbus(payloadPtr, offset - 1);
		break;
	case PLDM_GET_STATE_EFFECTER_STATES:
		offset = 0;
		memcpy(payloadPtr + offset, &mStateEffecterReq.effecterId, sizeof(mStateEffecterReq.effecterId));
		offset += sizeof(mStateEffecterReq.effecterId);
		payloadPtr[offset] = crc8Smbus(payloadPtr, offset - 1);
		break;
	default:
		ERR("PLDM Platform: Unknown command payload fill\n");
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Sends a PLDM Platform Monitoring and Control command
 *
 * Sends a PLDM command related to platform monitoring and control,
 * such as GetPDRRepositoryInfo, GetPDR, GetSensorReading. Handles multi-part responses
 * for commands like GetPDR.
 *
 * @param[in] cmd The PLDM command code
 * @param[in] size The size of the command payload
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfMonCtrlCmd(uint8_t cmd, uint8_t size)
{
	TRACING();

	uint8_t ret = PLDM_SUCCESS;
	if (size < PLDM_REQUEST_FRAME_HDR_SIZE) {
		ERR("PFMonCtrl : Invalid request size {} for command 0x{:02x}\n", size, cmd);
		return PLDM_ERROR;
	}

	bool infLoop = (cmd == PLDM_GET_PDR) ? true : false;
	do {
		ret = pfFillPayload(cmd, size);
		if (ret != PLDM_SUCCESS) {
			ERR("PFMonCtrl : Payload fill failed\n");
			return PLDM_ERROR;
		}
		uint8_t id = 0;
		if (pldmRequest(PLDM_PLATFORM_MONITORING, cmd, size - PLDM_REQUEST_FRAME_HDR_SIZE, id) != PLDM_SUCCESS) {
			ERR("PFMonCtrl : No response to command 0x{:02x}\n", cmd);
			return PLDM_ERROR;
		}
		if (processPlatformResponse(cmd, id) != PLDM_SUCCESS) {
			return PLDM_ERROR;
		}
		if (cmd == PLDM_GET_PDR) {
			pfPdrReq.recordHandle = pfPdrResp.nextRecordHandle;
			pfPdrReq.dataTransferHandle = pfPdrResp.nextDataTransferHandle;

			if (pfPdrResp.transferFlag == PLDM_END || pfPdrResp.transferFlag == PLDM_START_AND_END) {
				infLoop = false;
				mPdrManager.finishPdrRecord();
				// Reset for next PDR
				pfPdrReq.transferOpFlag = PLDM_GET_FIRSTPART;
				pfPdrReq.dataTransferHandle = 0;
			} else {
				pfPdrReq.transferOpFlag = PLDM_GET_NEXTPART;
			}
		}
	} while (infLoop);
	return PLDM_SUCCESS;
}

/**
 * @brief Handles the response payload for Get PDR Repository Info command
 *
 * Parses the response payload for the Get PDR Repository Info command
 * and updates the internal state with repository information.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfPdrRepoRespPayload()
{
	DBG("Handling PDR Repository Info response\n");
	if (mI2cPldmRead->respPayload[0] != PLDM_SUCCESS) {
		ERR("PLDM Platform: Get PDR Repository Info command failed with code 0x{:02x}\n", mI2cPldmRead->respPayload[0]);
		return PLDM_ERROR;
	}
	memcpy(&pfPdrRepoInfo, &mI2cPldmRead->respPayload, sizeof(pdrRepositoryInfoResp));
	DBG("PDR Repository Info - Repository Size: {}, Record Count: {}, Largest Record Size: {}\n",
		pfPdrRepoInfo.repositorySize, pfPdrRepoInfo.recordCount, pfPdrRepoInfo.largestRecordSize);
	if (pfPdrRepoInfo.repositorySize == 0 || pfPdrRepoInfo.recordCount == 0) {
		ERR("PLDM Platform: Invalid PDR Repository Info received\n");
		return PLDM_ERROR;
	}
	if (pfPdrRepoInfo.repositoryState != PLDM_PDR_REPO_AVAILABLE) {
		DBG("PLDM Platform: PDR Repository not available, state: 0x{:02x}\n", pfPdrRepoInfo.repositoryState);
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Handles the response payload for Get PDR command
 *
 * Parses the response payload for the Get PDR command
 * and appends the received PDR data to the PDR manager.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfPdrRespPayload()
{
	DBG("Handling PDR response\n");
	const uint8_t *payload = mRxAssembledPayload.empty() ? mI2cPldmRead->respPayload : mRxAssembledPayload.data();
	const size_t payloadLen =
		mRxAssembledPayload.empty() ? sizeof(mI2cPldmRead->respPayload) : mRxAssembledPayload.size();
	if (payloadLen < offsetof(pdrRespPayload, recordData)) {
		ERR("PLDM Platform: Get PDR response too short: {} bytes\n", payloadLen);
		return PLDM_ERROR;
	}
	if (payload[0] != PLDM_SUCCESS) {
		ERR("PLDM Platform: Get PDR command failed with code 0x{:02x}\n", payload[0]);
		return PLDM_ERROR;
	}

	const pdrRespPayload *resp = reinterpret_cast<const pdrRespPayload *>(payload);

	pfPdrResp.completionCode = resp->completionCode;
	pfPdrResp.nextRecordHandle = resp->nextRecordHandle;
	pfPdrResp.nextDataTransferHandle = resp->nextDataTransferHandle;
	pfPdrResp.transferFlag = resp->transferFlag;
	pfPdrResp.responseCount = resp->responseCount;

	uint16_t respCount = resp->responseCount;

	// responseCount is AMC-controlled; bound it to the assembled payload.
	const size_t maxRecordData = payloadLen - offsetof(pdrRespPayload, recordData);
	if (respCount > maxRecordData) {
		ERR("PLDM Platform: PDR responseCount {} exceeds payload capacity {}\n", respCount, maxRecordData);
		return PLDM_ERROR;
	}

	mPdrManager.appendPdrData(resp->recordData, respCount);

	return PLDM_SUCCESS;
}

/**
 * @brief Handles the response payload for Get Sensor Reading command
 *
 * Parses the response payload for the Get Sensor Reading command
 * and updates the internal state with the sensor reading.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfSensorReadingRespPayload()
{
	DBG("Handling Sensor Reading response\n");
	if (mI2cPldmRead->respPayload[0] != PLDM_SUCCESS) {
		ERR("PLDM Platform: Get Sensor Reading command failed with code 0x{:02x}\n", mI2cPldmRead->respPayload[0]);
		return PLDM_ERROR;
	}

	pldmGetSensorReadingResp *resp = (pldmGetSensorReadingResp *)mI2cPldmRead->respPayload;

	pfSensorReadingResp.completionCode = resp->completionCode;
	pfSensorReadingResp.sensorDataSize = resp->sensorDataSize;
	pfSensorReadingResp.sensorOperationalState = resp->sensorOperationalState;
	pfSensorReadingResp.sensorEventMessageEnable = resp->sensorEventMessageEnable;
	pfSensorReadingResp.presentState = resp->presentState;
	pfSensorReadingResp.previousState = resp->previousState;
	pfSensorReadingResp.eventState = resp->eventState;

	// Extract raw value based on sensorDataSize
	uint8_t *valPtr = resp->presentReading;
	mSensorReading.sensorDataSize = resp->sensorDataSize;

	switch (mSensorReading.sensorDataSize) {
	case PLDM_SENSOR_DATA_SIZE_UINT8:
		mSensorReading.data.value_u8 = *valPtr;
		break;
	case PLDM_SENSOR_DATA_SIZE_SINT8:
		mSensorReading.data.value_s8 = (int8_t)*valPtr;
		break;
	case PLDM_SENSOR_DATA_SIZE_UINT16:
		mSensorReading.data.value_u16 = *(uint16_t *)valPtr;
		break;
	case PLDM_SENSOR_DATA_SIZE_SINT16:
		mSensorReading.data.value_s16 = *(int16_t *)valPtr;
		break;
	case PLDM_SENSOR_DATA_SIZE_UINT32:
		mSensorReading.data.value_u32 = *(uint32_t *)valPtr;
		break;
	case PLDM_SENSOR_DATA_SIZE_SINT32:
		mSensorReading.data.value_s32 = *(int32_t *)valPtr;
		break;
	default:
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Processes the response for PLDM Platform commands
 *
 * Routes the response processing to the appropriate handler based on the command code.
 *
 * @param[in] cmd The PLDM command code
 * @param[in] id The instance ID of the command
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::processPlatformResponse(uint8_t cmd, uint8_t id)
{
	TRACING();
	if (!isResponseTo(PLDM_PLATFORM_MONITORING, cmd, id)) {
		return PLDM_ERROR;
	}
	switch (cmd) {
	case PLDM_GET_PDR_REPOSITORY_INFO:
		return pfPdrRepoRespPayload();
	case PLDM_GET_PDR:
		return pfPdrRespPayload();
	case PLDM_GET_SENSOR_READING:
		return pfSensorReadingRespPayload();
	case PLDM_GET_STATE_EFFECTER_STATES:
		return pfStateEffecterRespPayload();
	default:
		ERR("PLDM Platform: Unknown command response\n");
		return PLDM_ERROR;
	}
}

/**
 * @brief Sends the Get PDR Repository Info command
 *
 * Initiates the Get PDR Repository Info command to retrieve information
 * about the PDR repository.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetPdrRepositoryInfo()
{
	TRACING();
	uint8_t cmd = PLDM_GET_PDR_REPOSITORY_INFO;
	uint8_t size = sizeof(mctpSmbusI2cHdr) + sizeof(pldmHdr);

	if (pfMonCtrlCmd(cmd, size) != 0) {
		ERR("Failed to send PFMonCtrl command\n");
		return PLDM_ERROR;
	}

	return PLDM_SUCCESS;
}

/**
 * @brief Retrieves all PDRs from the PDR repository
 *
 * Sends repeated Get PDR commands to retrieve all PDRs from the repository
 * and stores them in the PDR manager. If stopAtSensorId is set, enumeration
 * stops as soon as the numeric sensor PDR with that ID has been retrieved.
 *
 * @param[in] stopAtSensorId Optional sensor ID to stop enumeration at
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetTotalPdrs(std::optional<uint16_t> stopAtSensorId)
{
	TRACING();
	mPdrManager.clear();
	uint8_t cmd = PLDM_GET_PDR;
	// Total bytes to write for GetPDR command
	uint8_t size = sizeof(mctpSmbusI2cHdr) + sizeof(pldmHdr) + sizeof(pdrReqPayload);
	pfPdrReq.recordHandle = 0;
	pfPdrReq.dataTransferHandle = 0;
	pfPdrReq.transferOpFlag = PLDM_GET_FIRSTPART;
	pfPdrReq.requestCount = static_cast<uint16_t>(pfPdrRepoInfo.largestRecordSize);
	pfPdrReq.recordChangeNumber = 0;
	for (uint32_t i = 0; i < pfPdrRepoInfo.recordCount; i++) {
		if (pfMonCtrlCmd(cmd, size) != PLDM_SUCCESS) {
			ERR("Failed to retrieve PDR record {}\n", i);
			return PLDM_ERROR;
		}
		if (stopAtSensorId.has_value() && !mPdrManager.getPdrRecords().empty()) {
			const PdrRecord &last = mPdrManager.getPdrRecords().back();
			if (last.header.type == PLDM_NUMERIC_SENSOR_PDR && last.data.size() >= sizeof(pldmNumericSensorValuePdr) &&
				reinterpret_cast<const pldmNumericSensorValuePdr *>(last.data.data())->sensorId ==
					stopAtSensorId.value()) {
				DBG("Found PDR for sensor {} after {} records\n", stopAtSensorId.value(), i + 1);
				break;
			}
		}
		// nextRecordHandle == 0 marks the last record in the repository (DSP0248)
		if (pfPdrReq.recordHandle == 0) {
			break;
		}
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Retrieves and processes the sensor value for a given sensor PDR
 *
 * Sends the Get Sensor Reading command for the specified sensor PDR
 * and processes the returned sensor value.
 *
 * @param[in] sensor Pointer to the numeric sensor PDR
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetSensorValue(const pldmNumericSensorValuePdr *sensor)
{
	TRACING();
	uint8_t cmd = PLDM_GET_SENSOR_READING;
	uint8_t size = sizeof(mctpSmbusI2cHdr) + sizeof(pldmHdr) + sizeof(pldmGetSensorReadingReq);

	pfSensorReadingReq.sensorId = sensor->sensorId;
	pfSensorReadingReq.rearmEventState = 0;

	if (pfMonCtrlCmd(cmd, size) != 0) {
		ERR("Failed to send PFMonCtrl command\n");
		return PLDM_ERROR;
	}

	auto optValue = mPdrManager.convertReading(sensor, mSensorReading);
	if (!optValue.has_value()) {
		ERR("Failed to convert sensor reading for Sensor ID: {}\n", sensor->sensorId);
		return PLDM_ERROR;
	}
	double value = optValue.value();
	mSensorInfoList.push_back({sensor->sensorId, sensor->entityType, sensor->entityInstanceNum, sensor->containerId,
							   value, static_cast<sensorUnits>(sensor->baseUnit)});
	return PLDM_SUCCESS;
}

/**
 * @brief Retrieves sensor values by sensor ID
 *
 * Searches for the sensor PDR with the specified sensor ID
 * and retrieves its value.
 *
 * @param[in] sensorId The ID of the sensor to retrieve
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetSensorValuesById(uint16_t sensorId)
{
	TRACING();

	for (const auto &record : mPdrManager.getPdrRecords()) {
		if (record.header.type != PLDM_NUMERIC_SENSOR_PDR) {
			continue;
		}
		if (record.data.size() < sizeof(pldmNumericSensorValuePdr)) {
			continue;
		}
		const pldmNumericSensorValuePdr *sensorPdr =
			reinterpret_cast<const pldmNumericSensorValuePdr *>(record.data.data());
		if (sensorPdr->sensorId != sensorId) {
			continue;
		}
		return pfGetSensorValue(sensorPdr);
	}

	return PLDM_ERROR;
}

/**
 * @brief Retrieves sensor values by sensor unit type
 *
 * Searches for all sensor PDRs with the specified unit type
 * and retrieves their values.
 *
 * @param[in] unit The sensor unit type to filter by
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetSensorValuesByUnit(sensorUnits unit)
{
	TRACING();
	const auto &sensorRecords = mPdrManager.getSensorRecords(unit);
	if (sensorRecords.empty()) {
		ERR("No sensors found in PDRs for the specified unit\n");
		return PLDM_ERROR;
	}
	for (const auto *record : sensorRecords) {
		DBG("Found Sensor Handle: {}\n", record->header.recordHandle);
		const pldmNumericSensorValuePdr *sensor =
			reinterpret_cast<const pldmNumericSensorValuePdr *>(record->data.data());

		if (pfGetSensorValue(sensor) != PLDM_SUCCESS) {
			ERR("Failed to get sensor value for handle: {}\n", record->header.recordHandle);
			continue;
		}
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Initializes the PLDM Platform Monitoring and Control
 *
 * Retrieves PDR repository information and total PDRs
 * to prepare for sensor monitoring and control operations.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfMonCtrlInitialize(std::optional<uint16_t> stopAtSensorId)
{
	TRACING();
	if (pfGetPdrRepositoryInfo() != PLDM_SUCCESS) {
		ERR("Failed to get PDR Repository Info\n");
		return PLDM_ERROR;
	}

	if (pfGetTotalPdrs(stopAtSensorId) != PLDM_SUCCESS) {
		ERR("Failed to get total PDRs\n");
		return PLDM_ERROR;
	}

	return PLDM_SUCCESS;
}

/**
 * @brief Retrieves sensor information by sensor ID
 *
 * Initializes the platform monitoring and control,
 * then retrieves the sensor value for the specified sensor ID.
 *
 * @param[in] sensorId The ID of the sensor to retrieve
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::getSensorInfoById(uint16_t sensorId)
{
	TRACING();

	uint8_t ret = pfMonCtrlInitialize(sensorId);
	if (ret != PLDM_SUCCESS) {
		ERR("Failed to initialize PFMonCtrl\n");
		return PLDM_ERROR;
	}
	ret = pfGetSensorValuesById(sensorId);
	if (ret != PLDM_SUCCESS) {
		ERR("Failed to get sensor values\n");
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Retrieves sensor information by sensor unit type
 *
 * Initializes the platform monitoring and control,
 * then retrieves sensor values for all sensors with the specified unit type.
 *
 * @param[in] unit The sensor unit type to filter by
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::getSensorInfoByUnit(sensorUnits unit)
{
	TRACING();

	uint8_t ret = pfMonCtrlInitialize();
	if (ret != PLDM_SUCCESS) {
		ERR("Failed to initialize PFMonCtrl\n");
		return PLDM_ERROR;
	}
	pfBuildPdrSensorCache();
	ret = pfGetSensorValuesByUnit(unit);
	if (ret != PLDM_SUCCESS) {
		ERR("Failed to get sensor values\n");
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Parses the response payload for the GetStateEffecterStates command
 *
 * Extracts the completion code, composite effecter count, and first state entry
 * from the response payload.
 *
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfStateEffecterRespPayload()
{
	mStateEffecterResp.completionCode = mI2cPldmRead->respPayload[0];
	if (mStateEffecterResp.completionCode != PLDM_SUCCESS) {
		DBG("PLDM Platform: GetStateEffecterStates CC=0x{:02x}\n", mStateEffecterResp.completionCode);
		return PLDM_ERROR;
	}
	mStateEffecterResp.compositeEffecterCount = mI2cPldmRead->respPayload[1];
	if (mStateEffecterResp.compositeEffecterCount == 0) {
		ERR("PLDM Platform: GetStateEffecterStates: compositeEffecterCount=0\n");
		return PLDM_ERROR;
	}
	// Each state entry is 3 bytes: effecterOpState, pendingValue, presentValue
	mStateEffecterResp.effecterOpState = mI2cPldmRead->respPayload[2];
	mStateEffecterResp.pendingValue = mI2cPldmRead->respPayload[3];
	mStateEffecterResp.presentValue = mI2cPldmRead->respPayload[4];
	return PLDM_SUCCESS;
}

/**
 * @brief Sends the GetStateEffecterStates command for the specified effecter ID
 *
 * Initializes the request structure and sends the command to retrieve the state
 * effecter states for the given effecter ID.
 *
 * @param[in] effecterId The ID of the effecter to query
 * @return uint8_t PLDM_SUCCESS on success, PLDM_ERROR on failure
 */
uint8_t pldm::pfGetStateEffecterStates(uint16_t effecterId)
{
	mStateEffecterReq.effecterId = effecterId;
	mStateEffecterResp.completionCode = 0xFF; // sentinel: no response received yet
	uint8_t size = sizeof(mctpSmbusI2cHdr) + sizeof(pldmHdr) + sizeof(pldmGetStateEffecterStatesReq);
	return pfMonCtrlCmd(PLDM_GET_STATE_EFFECTER_STATES, size);
}

/**
 * @brief Checks if firmware update is enabled for the FD's effector ID 403
 *
 * Returns true if the effector reports firmware update is enabled,
 * or if the effector is absent (device predates this capability).
 *
 * @return bool True if firmware update is enabled or effector is absent, false otherwise
 */
bool pldm::isFirmwareUpdateEnabled()
{
	constexpr uint16_t kFwuEffecterId = 403;

	if (pfGetStateEffecterStates(kFwuEffecterId) != PLDM_SUCCESS) {
		if (mStateEffecterResp.completionCode == PLDM_PLATFORM_INVALID_EFFECTER_ID) {
			DBG("FWU: Effector ID {} not present on GPU {}; skipping enable check\n", kFwuEffecterId, mGpuBdf);
			return true;
		}
		ERR("FWU: GetStateEffecterStates effector ID {} failed on GPU {}\n", kFwuEffecterId, mGpuBdf);
		return false;
	}

	DBG("FWU: Firmware update enable effector ID {} presentValue={} effectorOpState={} on GPU {}\n", kFwuEffecterId,
		mStateEffecterResp.presentValue, mStateEffecterResp.effecterOpState, mGpuBdf);

	if (mStateEffecterResp.effecterOpState == PLDM_EFFECTER_ENABLED_UPDATEPENDING ||
		mStateEffecterResp.effecterOpState == PLDM_EFFECTER_ENABLED_NOUPDATEPENDING) {
		const uint8_t fwDisable = mStateEffecterResp.presentValue;
		if (fwDisable == PLDM_EFFECTER_OPERATIONAL_VALUE_ENABLED) {
			ERR("FWU: Firmware update is disabled (effector ID {} presentValue={}) on GPU {}; aborting\n",
				kFwuEffecterId, fwDisable, mGpuBdf);
			return false;
		}
	} else {
		DBG("FWU: Effector state  is not valid. Ignoring effector present value for effector ID {} effecterOpState={} "
			"on GPU {}\n",
			kFwuEffecterId, mStateEffecterResp.effecterOpState, mGpuBdf);
	}
	return true;
}