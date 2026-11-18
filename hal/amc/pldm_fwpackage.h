/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef __PLDM_FIRMWAREPACKAGE_H
#define __PLDM_FIRMWAREPACKAGE_H

#include "pldm_types.h"
#include <cstddef>
#include <cstdio>
#include <string>

#define UUID_SIZE 16
#define RELEASE_DATE_TIME_SIZE 13
#define PLDM_FWU_MAX_RECORD_DESCRIPTORS 8
#define PLDM_FWU_MAX_RECORDS 4
#define PLDM_FWU_MAX_DOWNSTREAM_RECORDS 8
#define PLDM_FWU_MAX_IMAGES 32
// Bytes of descriptor data kept per descriptor; longer descriptors (vendor defined) are kept truncated
#define PLDM_DESCRIPTOR_SIZE_BYTES 64
// Largest ApplicableComponents bitmap kept, in bytes (ComponentBitmapBitLength / 8)
#define PLDM_FWU_MAX_BITMAP_BYTES 32
#define FILE_PATH_MAX (4096)
#define PLDM_FWU_COMP_VER_STR_SIZE_MAX 256
#define PLDM_UUID_LEN 16
#define PLDM_TIMESTAMP104_SIZE 13

// PackageHeaderFormatRevision values (DSP0267)
#define PLDM_FWU_PKG_FORMAT_REV_1_0 0x01 // DSP0267 v1.0.x
#define PLDM_FWU_PKG_FORMAT_REV_1_1 0x02 // DSP0267 v1.1.x: downstream device ID area
#define PLDM_FWU_PKG_FORMAT_REV_1_2 0x03 // DSP0267 v1.2.x: component opaque data
#define PLDM_FWU_PKG_FORMAT_REV_1_3 0x04 // DSP0267 v1.3.x: reference manifest data, package payload checksum

// The revision that adds each optional part of the package layout
#define PLDM_FWU_MIN_REV_DOWNSTREAM_DEVICES PLDM_FWU_PKG_FORMAT_REV_1_1
#define PLDM_FWU_MIN_REV_COMP_OPAQUE_DATA PLDM_FWU_PKG_FORMAT_REV_1_2
#define PLDM_FWU_MIN_REV_REFERENCE_MANIFEST PLDM_FWU_PKG_FORMAT_REV_1_3
#define PLDM_FWU_MIN_REV_PAYLOAD_CHECKSUM PLDM_FWU_PKG_FORMAT_REV_1_3

/** @brief Package Header Information */
typedef struct
{
	uint8_t uuid[UUID_SIZE]; /**< PackageHeaderIdentifier */
	uint8_t revision;		 /**< PackageHeaderFormatRevision */
	uint16_t size;			 /**< PackageHeaderSize, up to and including the trailing checksum(s) */
	uint8_t rlsDateTime[RELEASE_DATE_TIME_SIZE];
	uint16_t compBitmapLen; /**< ComponentBitmapBitLength, a multiple of 8 */
	uint8_t pkgVerStrType;
	uint8_t pkgVerStrLen;
	uint8_t pkgVersion[PLDM_FWU_COMP_VER_STR_SIZE_MAX];
} fwPkgHdr;

/** @brief One record descriptor; descLength is at most PLDM_DESCRIPTOR_SIZE_BYTES, longer ones are rejected */
typedef struct
{
	uint16_t descType;
	uint16_t descLength;
	uint8_t descData[PLDM_DESCRIPTOR_SIZE_BYTES];
} fwRecordDescriptor;

/** @brief One Firmware Device ID Record */
typedef struct
{
	uint16_t recordLen;
	uint8_t descCount;
	bitfield32_t devUpdateOptionFlags;
	uint8_t compImageSetVerStrType;
	uint8_t compImageSetVerStrLen;
	uint16_t fwDevPkgDataLen;
	uint32_t refManifestLen;						   /**< ReferenceManifestLength; 0 before format revision 0x04 */
	uint8_t applicableComp[PLDM_FWU_MAX_BITMAP_BYTES]; /**< ApplicableComponents, compBitmapLen / 8 bytes */
	uint8_t compImageSetVerStr[PLDM_FWU_COMP_VER_STR_SIZE_MAX];
	fwRecordDescriptor recordDesc[PLDM_FWU_MAX_RECORD_DESCRIPTORS];
	uint32_t fwDevPkgDataOffset; /**< file offset of FirmwareDevicePackageData */
	uint32_t refManifestOffset;	 /**< file offset of ReferenceManifestData */
} fwDevRecord;

typedef struct
{
	uint8_t recordCount;
	fwDevRecord records[PLDM_FWU_MAX_RECORDS];
} fwDevID;

/**
 * @brief The fixed part of one Downstream Device ID Record (format revision 0x02 and later)
 *
 * Downstream devices are not updated through the AMC, so only the fixed fields are kept. The variable
 * fields are walked and must add up to RecordLength.
 */
typedef struct
{
	uint16_t recordLen;
	uint8_t descCount;
	bitfield32_t updateOptionFlags;
	uint8_t minVerStrType; /**< SelfContainedActivationMinVersionStringType */
	uint8_t minVerStrLen;  /**< SelfContainedActivationMinVersionStringLength */
	uint16_t pkgDataLen;
	uint32_t refManifestLen; /**< ReferenceManifestLength; 0 before format revision 0x04 */
} fwDownstreamDevRecord;

typedef struct
{
	uint8_t recordCount;
	fwDownstreamDevRecord records[PLDM_FWU_MAX_DOWNSTREAM_RECORDS];
} fwDownstreamDevID;

/** @brief One entry of the Component Image Information Area */
typedef struct
{
	uint16_t compClassification;
	uint16_t id;
	uint32_t compComparisionStamp;
	bitfield16_t compOptions;
	bitfield16_t rqstdCompActivMethod;
	uint32_t compLocOffset;
	uint32_t compSize;
	uint8_t verStrType;
	uint8_t verStrLen;
	uint8_t verStr[PLDM_FWU_COMP_VER_STR_SIZE_MAX];
	uint32_t opaqueDataLen;	   /**< ComponentOpaqueDataLength; 0 before format revision 0x03 */
	uint32_t opaqueDataOffset; /**< file offset of ComponentOpaqueData */
} compImageInfo;

typedef struct
{
	uint16_t compImageCount;
	compImageInfo compImages[PLDM_FWU_MAX_IMAGES];
} componentImagesInfo;

struct fwPkg
{
	fwPkgHdr hdr;
	fwDevID deviceID;
	fwDownstreamDevID downstreamDeviceID;
	componentImagesInfo compImagesInfo;
	uint32_t pkgInfoSize;	  // Size of the firmware package information
	uint32_t checksum;		  // PackageHeaderChecksum
	bool hasPayloadChecksum;  // PackagePayloadChecksum is present (format revision 0x04 and later)
	uint32_t payloadChecksum; // PackagePayloadChecksum
	FILE *fp;
	char filePath[FILE_PATH_MAX]; // Path to the firmware package file
};

/**
 * @brief Parses a DSP0267 firmware update package held in memory
 *
 * Handles PackageHeaderFormatRevision 0x01 through 0x04 (DSP0267 v1.0 to v1.3), checks that the
 * layout ends exactly at PackageHeaderSize, verifies the checksums and that every component image
 * lies inside the buffer. fp and filePath are left for the caller.
 *
 * @param data Start of the package
 * @param len Length of the package in bytes
 * @param out Receives the parsed package
 * @param err Receives a description of the problem when parsing fails
 *
 * @return bool true when the package parsed and checked out
 */
bool parsePldmFwPackage(const uint8_t *data, size_t len, fwPkg &out, std::string &err);

#endif // __PLDM_FIRMWAREPACKAGE_H
