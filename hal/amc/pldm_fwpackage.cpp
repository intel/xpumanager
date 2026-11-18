/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "pldm_fwpackage.h"
#include "pldm.h"
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace {

/** @brief A PackageHeaderIdentifier and the PackageHeaderFormatRevision it goes with */
struct PkgFormat
{
	uint8_t revision;
	const char *name;
	uint8_t uuid[UUID_SIZE];
};

// Same table as hal/fwupd/pldmextraction.cpp
const PkgFormat knownFormats[] = {
	{PLDM_FWU_PKG_FORMAT_REV_1_0,
	 "DSP0267 v1.0",
	 {0xf0, 0x18, 0x87, 0x8c, 0xcb, 0x7d, 0x49, 0x43, 0x98, 0x00, 0xa0, 0x2f, 0x05, 0x9a, 0xca, 0x02}},
	{PLDM_FWU_PKG_FORMAT_REV_1_1,
	 "DSP0267 v1.1",
	 {0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18, 0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d, 0x5a}},
	{PLDM_FWU_PKG_FORMAT_REV_1_2,
	 "DSP0267 v1.2",
	 {0x31, 0x19, 0xce, 0x2f, 0xe8, 0x0a, 0x4a, 0x99, 0xaf, 0x6d, 0x46, 0xf8, 0xb1, 0x21, 0xf6, 0xbf}},
	{PLDM_FWU_PKG_FORMAT_REV_1_3,
	 "DSP0267 v1.3",
	 {0x7b, 0x29, 0x1c, 0x99, 0x6d, 0xb6, 0x42, 0x08, 0x80, 0x1b, 0x02, 0x02, 0x6e, 0x46, 0x3c, 0x78}},
};

/**
 * @brief Looks up the known package format for a PackageHeaderFormatRevision
 *
 * @param revision PackageHeaderFormatRevision read from the package header
 *
 * @return const PkgFormat* Matching entry in knownFormats, or nullptr if the revision is not supported
 */
const PkgFormat *formatForRevision(uint8_t revision)
{
	for (const auto &f : knownFormats) {
		if (f.revision == revision) {
			return &f;
		}
	}
	return nullptr;
}

/**
 * @brief Forward cursor over the package buffer; every read is bounds checked
 *
 * A read past the end throws std::runtime_error naming the field, which parsePldmFwPackage() turns
 * into its error message.
 */
class PkgCursor
{
public:
	/**
	 * @brief Creates a cursor positioned at the start of the buffer
	 *
	 * @param data Start of the package buffer
	 * @param len Length of the package buffer in bytes
	 */
	PkgCursor(const uint8_t *data, size_t len) : mData(data), mLen(len) {}

	/**
	 * @brief Returns the current offset into the buffer
	 *
	 * @return size_t Offset of the next byte to be read
	 */
	size_t pos() const { return mPos; }

	/**
	 * @brief Reads one byte and advances past it
	 *
	 * @param what Field name used in the error message if the read runs past the end
	 *
	 * @return uint8_t The byte read
	 */
	uint8_t u8(const char *what)
	{
		need(1, what);
		return mData[mPos++];
	}

	/**
	 * @brief Reads a little-endian 16-bit value and advances past it
	 *
	 * @param what Field name used in the error message if the read runs past the end
	 *
	 * @return uint16_t The value read
	 */
	uint16_t u16(const char *what)
	{
		need(2, what);
		uint16_t v = static_cast<uint16_t>(mData[mPos] | (mData[mPos + 1] << 8));
		mPos += 2;
		return v;
	}

	/**
	 * @brief Reads a little-endian 32-bit value and advances past it
	 *
	 * @param what Field name used in the error message if the read runs past the end
	 *
	 * @return uint32_t The value read
	 */
	uint32_t u32(const char *what)
	{
		need(4, what);
		uint32_t v = static_cast<uint32_t>(mData[mPos]) | (static_cast<uint32_t>(mData[mPos + 1]) << 8) |
					 (static_cast<uint32_t>(mData[mPos + 2]) << 16) | (static_cast<uint32_t>(mData[mPos + 3]) << 24);
		mPos += 4;
		return v;
	}

	/**
	 * @brief Copies n bytes into dst and advances past them
	 *
	 * @param dst Destination buffer, at least n bytes long
	 * @param n Number of bytes to copy
	 * @param what Field name used in the error message if the read runs past the end
	 */
	void bytes(void *dst, size_t n, const char *what)
	{
		need(n, what);
		if (n > 0) {
			memcpy(dst, mData + mPos, n);
		}
		mPos += n;
	}

	/**
	 * @brief Advances past n bytes without reading them
	 *
	 * @param n Number of bytes to skip
	 * @param what Field name used in the error message if the skip runs past the end
	 */
	void skip(size_t n, const char *what)
	{
		need(n, what);
		mPos += n;
	}

	/**
	 * @brief Moves the cursor to an absolute offset
	 *
	 * @param p Offset to move to; may equal the buffer length but not exceed it
	 * @param what Field name used in the error message if p is past the end
	 */
	void seek(size_t p, const char *what)
	{
		if (p > mLen) {
			fail(what);
		}
		mPos = p;
	}

private:
	/**
	 * @brief Checks that n more bytes are left in the buffer
	 *
	 * @param n Number of bytes the next read needs
	 * @param what Field name used in the error message if they are not there
	 */
	void need(size_t n, const char *what) const
	{
		if (n > mLen - mPos) {
			fail(what);
		}
	}

	/**
	 * @brief Throws std::runtime_error saying the field runs past the end of the file
	 *
	 * @param what Field name to put in the message
	 */
	[[noreturn]] static void fail(const char *what)
	{
		throw std::runtime_error(std::string(what) + " runs past end of file");
	}

	const uint8_t *mData;
	size_t mLen;
	size_t mPos = 0;
};

/**
 * @brief Throws std::runtime_error with msg, which parsePldmFwPackage() reports as its error
 *
 * @param msg Description of why the package is rejected
 */
[[noreturn]] void reject(const std::string &msg) { throw std::runtime_error(msg); }

/**
 * @brief Reads the RecordDescriptors of a Firmware Device ID Record
 *
 * A descriptor whose DescriptorLength exceeds fwRecordDescriptor::descData is rejected, so descLength
 * always gives the number of valid bytes in descData.
 *
 * @param c Cursor positioned at the first descriptor
 * @param record Record whose descCount gives the number of descriptors and that receives them
 */
void readDescriptors(PkgCursor &c, fwDevRecord &record)
{
	for (int j = 0; j < record.descCount; j++) {
		fwRecordDescriptor &desc = record.recordDesc[j];
		desc.descType = c.u16("Descriptor type");
		desc.descLength = c.u16("Descriptor length");
		if (desc.descLength > sizeof(desc.descData)) {
			reject("Descriptor length exceeds maximum limit");
		}
		c.bytes(desc.descData, desc.descLength, "Descriptor data");
	}
}

/**
 * @brief Reads one Firmware Device ID Record and checks it against its RecordLength
 *
 * Firmware device package data and the reference manifest are skipped; only their offsets are kept.
 *
 * @param c Cursor positioned at the start of the record
 * @param revision PackageHeaderFormatRevision, which decides whether ReferenceManifestLength is present
 * @param bitmapBytes Size of ApplicableComponents in bytes (ComponentBitmapBitLength / 8)
 * @param index Index of the record, used in error messages
 * @param record Receives the parsed record
 */
void readDeviceRecord(PkgCursor &c, uint8_t revision, size_t bitmapBytes, int index, fwDevRecord &record)
{
	const size_t start = c.pos();
	record.recordLen = c.u16("Device record");
	record.descCount = c.u8("Device record");
	record.devUpdateOptionFlags.value = c.u32("Device record");
	record.compImageSetVerStrType = c.u8("Device record");
	record.compImageSetVerStrLen = c.u8("Device record");
	record.fwDevPkgDataLen = c.u16("Device record");
	// ReferenceManifestLength sits between FirmwareDevicePackageDataLength and ApplicableComponents
	record.refManifestLen = revision >= PLDM_FWU_MIN_REV_REFERENCE_MANIFEST ? c.u32("Device record") : 0;
	c.bytes(record.applicableComp, bitmapBytes, "Applicable components bitmap");
	c.bytes(record.compImageSetVerStr, record.compImageSetVerStrLen, "Component image set version string");

	if (record.descCount == 0) {
		reject("Device record " + std::to_string(index) + " has no descriptors");
	}
	if (record.descCount > PLDM_FWU_MAX_RECORD_DESCRIPTORS) {
		reject("Record descriptor count exceeds maximum limit");
	}
	readDescriptors(c, record);

	record.fwDevPkgDataOffset = static_cast<uint32_t>(c.pos());
	c.skip(record.fwDevPkgDataLen, "Firmware device package data");
	record.refManifestOffset = static_cast<uint32_t>(c.pos());
	c.skip(record.refManifestLen, "Reference manifest data");

	const size_t consumed = c.pos() - start;
	if (consumed != record.recordLen) {
		reject("Device record " + std::to_string(index) + " has RecordLength " + std::to_string(record.recordLen) +
			   " but its fields take " + std::to_string(consumed) + " bytes");
	}
}

/**
 * @brief Reads the fixed fields of one Downstream Device ID Record and walks its variable fields
 *
 * The variable fields are stepped over, not stored, and must add up to RecordLength exactly, as for a
 * Firmware Device ID Record.
 *
 * @param c Cursor positioned at the start of the record
 * @param revision PackageHeaderFormatRevision, which decides whether ReferenceManifestLength is present
 * @param bitmapBytes Size of ApplicableComponents in bytes (ComponentBitmapBitLength / 8)
 * @param index Index of the record, used in error messages
 * @param record Receives the fixed fields of the record
 */
void readDownstreamRecord(PkgCursor &c, uint8_t revision, size_t bitmapBytes, int index, fwDownstreamDevRecord &record)
{
	const size_t start = c.pos();
	record.recordLen = c.u16("Downstream device record");
	record.descCount = c.u8("Downstream device record");
	record.updateOptionFlags.value = c.u32("Downstream device record");
	record.minVerStrType = c.u8("Downstream device record");
	record.minVerStrLen = c.u8("Downstream device record");
	record.pkgDataLen = c.u16("Downstream device record");
	record.refManifestLen = revision >= PLDM_FWU_MIN_REV_REFERENCE_MANIFEST ? c.u32("Downstream device record") : 0;

	if (record.descCount == 0) {
		reject("Downstream device record " + std::to_string(index) + " has no descriptors");
	}
	// Each variable field is checked against RecordLength before it is read, so a bad length is reported
	// against this record rather than running into the next one or past the end of the file
	auto checkFits = [&](size_t n, const char *what) {
		if (c.pos() - start + n > record.recordLen) {
			reject("Downstream device record " + std::to_string(index) + ": " + what + " runs past RecordLength " +
				   std::to_string(record.recordLen));
		}
	};
	auto skipField = [&](size_t n, const char *what) {
		checkFits(n, what);
		c.skip(n, what);
	};
	skipField(bitmapBytes, "Applicable components bitmap");
	skipField(record.minVerStrLen, "Self-contained activation min version string");
	// SelfContainedActivationMinVersionComparisonStamp follows the version string only when bit 0 of the
	// update option flags is set
	if (record.updateOptionFlags.value & 0x1u) {
		skipField(4, "Self-contained activation min version comparison stamp");
	}
	for (int j = 0; j < record.descCount; j++) {
		skipField(2, "Descriptor type");
		checkFits(2, "Descriptor length");
		const uint16_t descLength = c.u16("Descriptor length");
		skipField(descLength, "Descriptor data");
	}
	skipField(record.pkgDataLen, "Package data");
	skipField(record.refManifestLen, "Reference manifest data");

	const size_t consumed = c.pos() - start;
	if (consumed != record.recordLen) {
		reject("Downstream device record " + std::to_string(index) + " has RecordLength " +
			   std::to_string(record.recordLen) + " but its fields take " + std::to_string(consumed) + " bytes");
	}
}

/**
 * @brief Reads one Component Image Information entry
 *
 * Component opaque data is skipped; only its length and offset are kept.
 *
 * @param c Cursor positioned at the start of the entry
 * @param revision PackageHeaderFormatRevision, which decides whether ComponentOpaqueData is present
 * @param comp Receives the parsed entry
 */
void readComponentImage(PkgCursor &c, uint8_t revision, compImageInfo &comp)
{
	comp.compClassification = c.u16("Component image");
	comp.id = c.u16("Component image");
	comp.compComparisionStamp = c.u32("Component image");
	comp.compOptions.value = c.u16("Component image");
	comp.rqstdCompActivMethod.value = c.u16("Component image");
	comp.compLocOffset = c.u32("Component image");
	comp.compSize = c.u32("Component image");
	comp.verStrType = c.u8("Component image");
	comp.verStrLen = c.u8("Component image");
	c.bytes(comp.verStr, comp.verStrLen, "Component image version string");
	if (revision >= PLDM_FWU_MIN_REV_COMP_OPAQUE_DATA) {
		comp.opaqueDataLen = c.u32("Component opaque data length");
		comp.opaqueDataOffset = static_cast<uint32_t>(c.pos());
		c.skip(comp.opaqueDataLen, "Component opaque data");
	}
}

} // namespace

bool parsePldmFwPackage(const uint8_t *data, size_t len, fwPkg &out, std::string &err)
{
	// Zero in place: out = fwPkg{} builds a ~17 KB temporary on the stack (MSVC C6262)
	static_assert(std::is_trivially_copyable<fwPkg>::value, "fwPkg must stay plain data to be cleared with memset");
	memset(&out, 0, sizeof(out));
	try {
		PkgCursor c(data, len);

		// --- Package Header Information ---
		fwPkgHdr &hdr = out.hdr;
		c.bytes(hdr.uuid, UUID_SIZE, "Package header");
		hdr.revision = c.u8("Package header");
		hdr.size = c.u16("Package header");
		c.bytes(hdr.rlsDateTime, RELEASE_DATE_TIME_SIZE, "Package header");
		hdr.compBitmapLen = c.u16("Package header");
		hdr.pkgVerStrType = c.u8("Package header");
		hdr.pkgVerStrLen = c.u8("Package header");
		c.bytes(hdr.pkgVersion, hdr.pkgVerStrLen, "Package version string");

		const uint8_t revision = hdr.revision;
		const PkgFormat *format = formatForRevision(revision);
		if (format == nullptr) {
			reject("Unsupported PackageHeaderFormatRevision " + std::to_string(revision));
		}
		if (memcmp(hdr.uuid, format->uuid, UUID_SIZE) != 0) {
			reject(std::string("PackageHeaderIdentifier does not match PackageHeaderFormatRevision ") +
				   std::to_string(revision) + " (" + format->name + ")");
		}
		if (hdr.compBitmapLen % 8 != 0) {
			reject("ComponentBitmapBitLength " + std::to_string(hdr.compBitmapLen) + " is not a multiple of 8");
		}
		const size_t bitmapBytes = hdr.compBitmapLen / 8;
		if (bitmapBytes > PLDM_FWU_MAX_BITMAP_BYTES) {
			reject("ComponentBitmapBitLength exceeds maximum limit");
		}
		if (hdr.size > len) {
			reject("PackageHeaderSize runs past end of file");
		}

		// --- Firmware Device Identification Area ---
		out.deviceID.recordCount = c.u8("Device record count");
		if (out.deviceID.recordCount > PLDM_FWU_MAX_RECORDS) {
			reject("Device record count exceeds maximum limit");
		}
		for (int i = 0; i < out.deviceID.recordCount; i++) {
			readDeviceRecord(c, revision, bitmapBytes, i, out.deviceID.records[i]);
		}

		// --- Downstream Device Identification Area ---
		if (revision >= PLDM_FWU_MIN_REV_DOWNSTREAM_DEVICES) {
			out.downstreamDeviceID.recordCount = c.u8("Downstream device record count");
			if (out.downstreamDeviceID.recordCount > PLDM_FWU_MAX_DOWNSTREAM_RECORDS) {
				reject("Downstream device record count exceeds maximum limit");
			}
			for (int i = 0; i < out.downstreamDeviceID.recordCount; i++) {
				readDownstreamRecord(c, revision, bitmapBytes, i, out.downstreamDeviceID.records[i]);
			}
		}

		// --- Component Image Information Area ---
		componentImagesInfo &images = out.compImagesInfo;
		images.compImageCount = c.u16("Component image count");
		if (images.compImageCount > PLDM_FWU_MAX_IMAGES) {
			reject("Component image count exceeds maximum limit");
		}
		for (int i = 0; i < images.compImageCount; i++) {
			readComponentImage(c, revision, images.compImages[i]);
		}

		// --- Checksums ---
		const size_t headerCrcLen = c.pos();
		out.checksum = c.u32("Package header checksum");
		if (revision >= PLDM_FWU_MIN_REV_PAYLOAD_CHECKSUM) {
			out.payloadChecksum = c.u32("Package payload checksum");
			out.hasPayloadChecksum = true;
		}
		out.pkgInfoSize = static_cast<uint32_t>(c.pos());

		// PackageHeaderSize covers everything up to and including the checksums, so a parse that ends
		// anywhere else read the layout wrong
		if (out.pkgInfoSize != hdr.size) {
			reject("Package header parse ended at " + std::to_string(out.pkgInfoSize) + " but PackageHeaderSize is " +
				   std::to_string(hdr.size) + " (" + format->name + ")");
		}

		const uint32_t headerCrc = pldmPkgCrc32(data, headerCrcLen);
		if (headerCrc != out.checksum) {
			reject("Package header checksum mismatch");
		}
		if (out.hasPayloadChecksum && pldmPkgCrc32(data + hdr.size, len - hdr.size) != out.payloadChecksum) {
			reject("Package payload checksum mismatch");
		}

		// Every component image's payload must lie inside the file, after the header
		for (int i = 0; i < images.compImageCount; i++) {
			const compImageInfo &comp = images.compImages[i];
			if (comp.compSize == 0 || comp.compLocOffset < out.pkgInfoSize ||
				static_cast<uint64_t>(comp.compLocOffset) + comp.compSize > static_cast<uint64_t>(len)) {
				reject("Component " + std::to_string(i) +
					   " payload out of range: offset=" + std::to_string(comp.compLocOffset) +
					   " size=" + std::to_string(comp.compSize) + " file=" + std::to_string(len));
			}
		}
	} catch (const std::exception &e) {
		err = e.what();
		return false;
	}
	return true;
}

/**
 * @brief Parse firmware package file and extract package information
 *
 * Reads the pldm firmware package already opened in mCompFp and parses it with parsePldmFwPackage(),
 * which follows DSP0267 v1.0 through v1.3 (PackageHeaderFormatRevision 0x01 to 0x04).
 *
 * @param pkgFilePath Path to the firmware package file to parse
 *
 * @return uint8_t Status of package parsing
 * @retval PLDM_SUCCESS Package parsed successfully
 * @retval PLDM_ERROR Invalid file path, file access error, or parsing failure
 *
 * @note Allocates and populates pkg structure with parsed data
 * @note Must be called before firmware update operations
 */
uint8_t pldm::fwpkgParseInfo(const char *pkgFilePath)
{
	TRACING();
	if (pkgFilePath == NULL) {
		ERR("Invalid arguments\n");
		return PLDM_ERROR;
	}

	// Log msg, reset pkg, release the file handle, and return an error.
	auto failParse = [&](const std::string &msg) -> uint8_t {
		ERR("{}\n", msg);
		pkg.reset();
		fclose(mCompFp);
		mCompFp = NULL;
		return PLDM_ERROR;
	};

	fseek(mCompFp, 0, SEEK_END);
	long fileLen = ftell(mCompFp);
	fseek(mCompFp, 0, SEEK_SET);
	if (fileLen <= 0) {
		return failParse("Failed to determine package file size");
	}
	size_t fileSize = static_cast<size_t>(fileLen);

	std::vector<uint8_t> pkgbuf(fileSize);
	size_t readSize = fread(pkgbuf.data(), 1, fileSize, mCompFp);
	if (readSize != fileSize) {
		return failParse("Failed to read package file");
	}

	pkg.emplace();
	std::string err;
	if (!parsePldmFwPackage(pkgbuf.data(), fileSize, *pkg, err)) {
		return failParse("Invalid firmware package: " + err);
	}

	STRNCPY_S(pkg->filePath, pkgFilePath, FILE_PATH_MAX - 1);
	pkg->filePath[FILE_PATH_MAX - 1] = '\0';

	pkg->fp = mCompFp;

	uint8_t result = dumpPldmFwpkgInfo();
	if (result != PLDM_SUCCESS) {
		ERR("Failed to dump firmware package info\n");
		return PLDM_ERROR;
	}
	return PLDM_SUCCESS;
}

/**
 * @brief Display parsed firmware package information
 *
 * Outputs detailed information about the parsed firmware package including
 * package UUID, version strings, component details, and device identifiers.
 * Used for debugging and verification of package parsing results.
 *
 * @return uint8_t Status of information display
 * @retval PLDM_SUCCESS Information displayed successfully
 * @retval PLDM_ERROR Invalid package data or display error
 *
 * @note Requires pkg structure to be previously populated by fwpkgParseInfo()
 * @note Used for debugging and verification purposes
 */
uint8_t pldm::dumpPldmFwpkgInfo()
{
	TRACING();
	if (!pkg) {
		ERR("Invalid package info\n");
		return PLDM_ERROR;
	}
	DBG("Firmware Package UUID: ");
	for (int i = 0; i < PLDM_UUID_LEN; i++) {
		DBG("{:02x}", pkg->hdr.uuid[i]);
	}
	const PkgFormat *format = formatForRevision(pkg->hdr.revision);
	DBG("\nPackage Header Format Revision: {} ({})\n", pkg->hdr.revision, format ? format->name : "unknown");
	DBG("Package Header Size: {}\n", pkg->hdr.size);
	DBG("Release Date Time: ");
	for (int i = 0; i < PLDM_TIMESTAMP104_SIZE; i++) {
		DBG("{:02x}", pkg->hdr.rlsDateTime[i]);
	}
	DBG("\nComponent Bitmap Length: {}\n", pkg->hdr.compBitmapLen);
	DBG("Package Version String Type: {}\n", pkg->hdr.pkgVerStrType);
	DBG("Package Version String Length: {}\n", pkg->hdr.pkgVerStrLen);
	DBG("Package Version: ");
	for (int i = 0; i < pkg->hdr.pkgVerStrLen; i++) {
		DBG("{:02x}", pkg->hdr.pkgVersion[i]);
	}
	DBG("\n\n");

	const size_t bitmapBytes = pkg->hdr.compBitmapLen / 8;
	fwDevID *deviceID = &pkg->deviceID;

	DBG("Device Record Count: {}\n", deviceID->recordCount);
	for (int i = 0; i < deviceID->recordCount; i++) {
		fwDevRecord *record = &deviceID->records[i];
		DBG("Record {}:\n", i);
		DBG("  Record Length: {}\n", record->recordLen);
		DBG("  Descriptor Count: {}\n", record->descCount);
		DBG("  Device Update Option Flags: {:08x}\n", record->devUpdateOptionFlags.value);
		DBG("  Component Image Set Version String Type: {}\n", record->compImageSetVerStrType);
		DBG("  Component Image Set Version String Length: {}\n", record->compImageSetVerStrLen);
		DBG("  Firmware Device Package Data Length: {}\n", record->fwDevPkgDataLen);
		DBG("  Reference Manifest Length: {}\n", record->refManifestLen);
		DBG("  Applicable Components: ");
		for (size_t j = 0; j < bitmapBytes; j++) {
			DBG("{:02x}", record->applicableComp[j]);
		}
		DBG("\n  Component Image Set Version String: ");
		for (int j = 0; j < record->compImageSetVerStrLen; j++) {
			DBG("{:02x}", record->compImageSetVerStr[j]);
		}
		for (int j = 0; j < record->descCount; j++) {
			const fwRecordDescriptor &desc = record->recordDesc[j];
			DBG("\n    Descriptor {}:\n", j);
			DBG("      Descriptor Type: {}\n", desc.descType);
			DBG("      Descriptor Length: {}\n", desc.descLength);
			DBG("      Descriptor Data: ");
			for (int k = 0; k < desc.descLength; k++) {
				DBG("{:02x} ", desc.descData[k]);
			}
		}
		if (record->fwDevPkgDataLen > 0) {
			DBG("\n  Firmware Device Package Data: offset {}, {} bytes", record->fwDevPkgDataOffset,
				record->fwDevPkgDataLen);
		}
		if (record->refManifestLen > 0) {
			DBG("\n  Reference Manifest Data: offset {}, {} bytes", record->refManifestOffset, record->refManifestLen);
		}
		DBG("\n");
	}

	if (pkg->hdr.revision >= PLDM_FWU_MIN_REV_DOWNSTREAM_DEVICES) {
		DBG("Downstream Device Record Count: {}\n", pkg->downstreamDeviceID.recordCount);
		for (int i = 0; i < pkg->downstreamDeviceID.recordCount; i++) {
			const fwDownstreamDevRecord &record = pkg->downstreamDeviceID.records[i];
			DBG("Downstream Record {}: length {}, descriptors {}, update option flags {:08x}, package data {} "
				"bytes, reference manifest {} bytes\n",
				i, record.recordLen, record.descCount, record.updateOptionFlags.value, record.pkgDataLen,
				record.refManifestLen);
		}
	}

	DBG("Component Image Count: {}\n", pkg->compImagesInfo.compImageCount);
	for (int i = 0; i < pkg->compImagesInfo.compImageCount; i++) {
		compImageInfo *compImage = &pkg->compImagesInfo.compImages[i];
		DBG("Component Image {}:\n", i);
		DBG("  Component Classification: {}\n", compImage->compClassification);
		DBG("  Component Identifier: {}\n", compImage->id);
		DBG("  Component Comparison Stamp: {}\n", compImage->compComparisionStamp);
		DBG("  Component Options: {:04x}\n", compImage->compOptions.value);
		DBG("  Requested Component Activation Method: {}\n", compImage->rqstdCompActivMethod.value);
		DBG("  Location Offset: {}\n", compImage->compLocOffset);
		DBG("  Component Size: {}\n", compImage->compSize);
		DBG("  Component Version String Type: {}\n", compImage->verStrType);
		DBG("  Component Version String Length: {}\n", compImage->verStrLen);
		DBG("  Component Version String: ");
		for (int j = 0; j < compImage->verStrLen; j++) {
			DBG("{:02x}", compImage->verStr[j]);
		}
		if (compImage->opaqueDataLen > 0) {
			DBG("\n  Component Opaque Data: offset {}, {} bytes", compImage->opaqueDataOffset,
				compImage->opaqueDataLen);
		}
		DBG("\n");
	}

	DBG("Package Header Checksum: {:08x}\n", pkg->checksum);
	if (pkg->hasPayloadChecksum) {
		DBG("Package Payload Checksum: {:08x}\n", pkg->payloadChecksum);
	}

	DBG("Firmware Package Size: {} bytes\n", pkg->pkgInfoSize);
	DBG("Firmware Package File Path: {}\n", pkg->filePath);
	DBG("Firmware Package Info Dump Complete\n");

	DBG("\n");
	return PLDM_SUCCESS;
}
