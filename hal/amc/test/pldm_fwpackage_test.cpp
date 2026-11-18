/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "pldm_fwpackage.h"
#include <cstring>
#include <string>
#include <vector>

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

namespace {

// PackageHeaderIdentifier values as printed in the PackageHeaderIdentifier row of DSP0267 1.3.0, written out here
// from the spec, not copied from the parser's table, so a wrong table entry fails the tests
const uint8_t UUID_V1_0[16] = {0xf0, 0x18, 0x87, 0x8c, 0xcb, 0x7d, 0x49, 0x43,
							   0x98, 0x00, 0xa0, 0x2f, 0x05, 0x9a, 0xca, 0x02};
const uint8_t UUID_V1_1[16] = {0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
							   0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d, 0x5a};
const uint8_t UUID_V1_2[16] = {0x31, 0x19, 0xce, 0x2f, 0xe8, 0x0a, 0x4a, 0x99,
							   0xaf, 0x6d, 0x46, 0xf8, 0xb1, 0x21, 0xf6, 0xbf};
const uint8_t UUID_V1_3[16] = {0x7b, 0x29, 0x1c, 0x99, 0x6d, 0xb6, 0x42, 0x08,
							   0x80, 0x1b, 0x02, 0x02, 0x6e, 0x46, 0x3c, 0x78};

uint32_t crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < len; ++i) {
		crc ^= data[i];
		for (int k = 0; k < 8; ++k) {
			crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
		}
	}
	return ~crc;
}

struct Buf
{
	std::vector<uint8_t> b;
	void u8(uint8_t v) { b.push_back(v); }
	void u16(uint16_t v)
	{
		u8(static_cast<uint8_t>(v & 0xFF));
		u8(static_cast<uint8_t>(v >> 8));
	}
	void u32(uint32_t v)
	{
		u16(static_cast<uint16_t>(v & 0xFFFF));
		u16(static_cast<uint16_t>(v >> 16));
	}
	void raw(const void *p, size_t n)
	{
		auto *c = static_cast<const uint8_t *>(p);
		b.insert(b.end(), c, c + n);
	}
	void str(const std::string &s) { raw(s.data(), s.size()); }
	void fill(size_t n, uint8_t v) { b.insert(b.end(), n, v); }
	void put16(size_t at, uint16_t v)
	{
		b[at] = static_cast<uint8_t>(v & 0xFF);
		b[at + 1] = static_cast<uint8_t>(v >> 8);
	}
	void put32(size_t at, uint32_t v)
	{
		put16(at, static_cast<uint16_t>(v & 0xFFFF));
		put16(at + 2, static_cast<uint16_t>(v >> 16));
	}
};

/** @brief What goes into a synthetic package */
struct PkgSpec
{
	uint8_t revision = 0x04;
	const uint8_t *uuid = UUID_V1_3;
	uint16_t bitmapBits = 16;
	uint16_t fwDevPkgDataLen = 3;
	uint32_t refManifestLen = 5;
	uint32_t opaqueLen = 7;
	uint8_t downstreamCount = 1;
	bool downstreamSelfContained = false; // sets update option flags bit 0, which adds the comparison stamp
	bool omitDownstreamStamp = false;	  // leaves the stamp out even though bit 0 is set
	uint16_t downstreamDescLen = 2;		  // DescriptorLength written for the downstream descriptor; its data is 2 bytes
	int recordLenAdjust = 0;			  // added to the FD RecordLength
	uint16_t uuidDescLen = 16;			  // DescriptorLength of the FD record's second descriptor
	bool corruptHeaderCrc = false;
	bool corruptPayloadCrc = false;
	std::vector<uint8_t> payload = std::vector<uint8_t>(64, 0xA5);
};

/** @brief Builds a one-record, one-component package laid out for spec.revision */
std::vector<uint8_t> makePackage(const PkgSpec &s)
{
	const bool hasDownstream = s.revision >= 0x02;
	const bool hasOpaque = s.revision >= 0x03;
	const bool hasManifest = s.revision >= 0x04;
	const bool hasPayloadCrc = s.revision >= 0x04;
	const size_t bitmapBytes = s.bitmapBits / 8;

	Buf p;
	p.raw(s.uuid, 16);
	p.u8(s.revision);
	const size_t hdrSizeAt = p.b.size();
	p.u16(0);
	p.fill(13, 0x11); // release date time
	p.u16(s.bitmapBits);
	p.u8(1); // ASCII
	p.u8(4);
	p.str("v1.0");

	// One Firmware Device ID Record
	p.u8(1);
	const size_t recStart = p.b.size();
	p.u16(0); // RecordLength, patched below
	p.u8(2);  // two descriptors
	p.u32(0x1);
	p.u8(1);
	p.u8(3);
	p.u16(s.fwDevPkgDataLen);
	if (hasManifest) {
		p.u32(s.refManifestLen);
	}
	p.u8(0x01); // ApplicableComponents: component 0
	p.fill(bitmapBytes - 1, 0);
	p.str("set");
	p.u16(0x0000); // PCI vendor ID
	p.u16(2);
	p.u16(0x8086);
	p.u16(0x0002); // UUID descriptor, 16 bytes, longer than the old 6-byte limit
	p.u16(s.uuidDescLen);
	p.fill(s.uuidDescLen, 0x22);
	p.fill(s.fwDevPkgDataLen, 0x33);
	if (hasManifest) {
		p.fill(s.refManifestLen, 0x44);
	}
	p.put16(recStart, static_cast<uint16_t>(static_cast<int>(p.b.size() - recStart) + s.recordLenAdjust));

	if (hasDownstream) {
		p.u8(s.downstreamCount);
		for (int i = 0; i < s.downstreamCount; i++) {
			const size_t dStart = p.b.size();
			p.u16(0);
			p.u8(1);
			p.u32(s.downstreamSelfContained ? 1 : 0);
			p.u8(1);
			p.u8(2);
			p.u16(1); // PackageDataLength
			if (hasManifest) {
				p.u32(2);
			}
			p.fill(bitmapBytes, 0);
			p.str("mv");
			if (s.downstreamSelfContained && !s.omitDownstreamStamp) {
				p.u32(0xFFFFFFFF); // SelfContainedActivationMinVersionComparisonStamp follows the version string
			}
			p.u16(0x0000);
			p.u16(s.downstreamDescLen);
			p.u16(0x8086);
			p.fill(1, 0x55);
			if (hasManifest) {
				p.fill(2, 0x66);
			}
			p.put16(dStart, static_cast<uint16_t>(p.b.size() - dStart));
		}
	}

	// One component image
	p.u16(1);
	p.u16(0x000A);
	p.u16(0x1234);
	p.u32(0xFFFFFFFF);
	p.u16(0x0001);
	p.u16(0x0000);
	const size_t locAt = p.b.size();
	p.u32(0);
	p.u32(static_cast<uint32_t>(s.payload.size()));
	p.u8(1);
	p.u8(5);
	p.str("1.2.3");
	if (hasOpaque) {
		p.u32(s.opaqueLen);
		p.fill(s.opaqueLen, 0x77);
	}

	const size_t crcAt = p.b.size();
	const size_t hdrSize = crcAt + (hasPayloadCrc ? 8 : 4);
	p.put16(hdrSizeAt, static_cast<uint16_t>(hdrSize));
	p.put32(locAt, static_cast<uint32_t>(hdrSize));
	p.u32(0);
	if (hasPayloadCrc) {
		p.u32(0);
	}
	p.raw(s.payload.data(), s.payload.size());

	uint32_t hdrCrc = crc32(p.b.data(), crcAt);
	p.put32(crcAt, s.corruptHeaderCrc ? ~hdrCrc : hdrCrc);
	if (hasPayloadCrc) {
		uint32_t payCrc = crc32(p.b.data() + hdrSize, p.b.size() - hdrSize);
		p.put32(crcAt + 4, s.corruptPayloadCrc ? ~payCrc : payCrc);
	}
	return p.b;
}

bool parse(const std::vector<uint8_t> &bytes, fwPkg &out, std::string &err)
{
	return parsePldmFwPackage(bytes.data(), bytes.size(), out, err);
}

} // namespace

TEST_CASE("A DSP0267 v1.3 package with reference manifest, opaque data and payload checksum parses")
{
	PkgSpec spec;
	auto bytes = makePackage(spec);
	fwPkg pkg;
	std::string err;
	REQUIRE_MESSAGE(parse(bytes, pkg, err), err);

	CHECK(pkg.hdr.revision == 0x04);
	CHECK(pkg.pkgInfoSize == pkg.hdr.size);
	REQUIRE(pkg.deviceID.recordCount == 1);
	const fwDevRecord &r = pkg.deviceID.records[0];
	CHECK(r.fwDevPkgDataLen == 3);
	CHECK(r.refManifestLen == 5);
	CHECK(r.applicableComp[0] == 0x01);
	CHECK(std::string(reinterpret_cast<const char *>(r.compImageSetVerStr), r.compImageSetVerStrLen) == "set");
	REQUIRE(r.descCount == 2);
	CHECK(r.recordDesc[1].descType == 0x0002);
	CHECK(r.recordDesc[1].descLength == 16);
	CHECK(bytes[r.fwDevPkgDataOffset] == 0x33);
	CHECK(bytes[r.refManifestOffset] == 0x44);

	REQUIRE(pkg.downstreamDeviceID.recordCount == 1);
	CHECK(pkg.downstreamDeviceID.records[0].refManifestLen == 2);

	REQUIRE(pkg.compImagesInfo.compImageCount == 1);
	const compImageInfo &c = pkg.compImagesInfo.compImages[0];
	CHECK(c.id == 0x1234);
	CHECK(c.opaqueDataLen == 7);
	CHECK(bytes[c.opaqueDataOffset] == 0x77);
	CHECK(c.compLocOffset == pkg.hdr.size);
	CHECK(c.compSize == 64);
	CHECK(pkg.hasPayloadChecksum);
}

TEST_CASE("A descriptor of exactly the descriptor buffer size parses")
{
	PkgSpec spec;
	spec.uuidDescLen = PLDM_DESCRIPTOR_SIZE_BYTES;
	fwPkg pkg;
	std::string err;
	REQUIRE_MESSAGE(parse(makePackage(spec), pkg, err), err);
	CHECK(pkg.deviceID.records[0].recordDesc[1].descLength == PLDM_DESCRIPTOR_SIZE_BYTES);
}

TEST_CASE("A DSP0267 v1.0 package parses without the fields later revisions added")
{
	PkgSpec spec;
	spec.revision = 0x01;
	spec.uuid = UUID_V1_0;
	spec.bitmapBits = 8;
	auto bytes = makePackage(spec);
	fwPkg pkg;
	std::string err;
	REQUIRE_MESSAGE(parse(bytes, pkg, err), err);
	CHECK(pkg.deviceID.records[0].refManifestLen == 0);
	CHECK(pkg.downstreamDeviceID.recordCount == 0);
	CHECK(pkg.compImagesInfo.compImages[0].opaqueDataLen == 0);
	CHECK_FALSE(pkg.hasPayloadChecksum);
}

TEST_CASE("A DSP0267 v1.1 package has downstream records and no component opaque data")
{
	PkgSpec spec;
	spec.revision = 0x02;
	spec.uuid = UUID_V1_1;
	spec.downstreamCount = 2;
	auto bytes = makePackage(spec);
	fwPkg pkg;
	std::string err;
	REQUIRE_MESSAGE(parse(bytes, pkg, err), err);
	CHECK(pkg.downstreamDeviceID.recordCount == 2);
	CHECK(pkg.compImagesInfo.compImages[0].opaqueDataLen == 0);
}

TEST_CASE("A DSP0267 v1.2 package has component opaque data and no reference manifest or payload checksum")
{
	PkgSpec spec;
	spec.revision = 0x03;
	spec.uuid = UUID_V1_2;
	auto bytes = makePackage(spec);
	fwPkg pkg;
	std::string err;
	REQUIRE_MESSAGE(parse(bytes, pkg, err), err);
	CHECK(pkg.hdr.revision == 0x03);
	CHECK(pkg.compImagesInfo.compImages[0].opaqueDataLen == 7);
	CHECK(pkg.deviceID.records[0].refManifestLen == 0);
	CHECK_FALSE(pkg.hasPayloadChecksum);
}

TEST_CASE("A downstream record with self-contained activation carries a comparison stamp after its version string")
{
	for (uint8_t rev : {uint8_t{0x02}, uint8_t{0x04}}) {
		CAPTURE(rev);
		PkgSpec spec;
		spec.revision = rev;
		spec.uuid = rev == 0x02 ? UUID_V1_1 : UUID_V1_3;
		spec.downstreamSelfContained = true;
		fwPkg pkg;
		std::string err;
		REQUIRE_MESSAGE(parse(makePackage(spec), pkg, err), err);
		REQUIRE(pkg.downstreamDeviceID.recordCount == 1);
		const fwDownstreamDevRecord &d = pkg.downstreamDeviceID.records[0];
		CHECK(d.updateOptionFlags.value == 1);
		CHECK(d.minVerStrLen == 2);
		CHECK(d.pkgDataLen == 1);
		CHECK(d.refManifestLen == (rev == 0x04 ? 2u : 0u));
	}
}

TEST_CASE("A v1.3 package labelled as v1.0 is rejected instead of misparsed")
{
	PkgSpec spec;
	auto bytes = makePackage(spec);
	bytes[16] = 0x01; // PackageHeaderFormatRevision
	fwPkg pkg;
	std::string err;
	CHECK_FALSE(parse(bytes, pkg, err));
}

TEST_CASE("Unknown revisions, wrong UUIDs, bad record lengths and bad checksums are rejected")
{
	fwPkg pkg;
	std::string err;

	SUBCASE("unknown revision")
	{
		PkgSpec spec;
		auto bytes = makePackage(spec);
		bytes[16] = 0x05;
		CHECK_FALSE(parse(bytes, pkg, err));
		CHECK(err.find("Unsupported PackageHeaderFormatRevision") != std::string::npos);
	}
	SUBCASE("UUID of another revision")
	{
		PkgSpec spec;
		spec.uuid = UUID_V1_0;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("PackageHeaderIdentifier") != std::string::npos);
	}
	SUBCASE("RecordLength that disagrees with the fields")
	{
		PkgSpec spec;
		spec.recordLenAdjust = -5; // as if ReferenceManifestLength and its data were not counted
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("RecordLength") != std::string::npos);
	}
	SUBCASE("descriptor longer than the descriptor buffer")
	{
		PkgSpec spec;
		spec.uuidDescLen = PLDM_DESCRIPTOR_SIZE_BYTES + 1;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("Descriptor length exceeds maximum limit") != std::string::npos);
	}
	SUBCASE("downstream record with self-contained activation but no comparison stamp")
	{
		PkgSpec spec;
		spec.downstreamSelfContained = true;
		spec.omitDownstreamStamp = true;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("Downstream device record 0: ") != std::string::npos);
	}
	SUBCASE("downstream descriptor longer than its record")
	{
		// RecordLength and the header CRC still match the bytes written; only DescriptorLength is wrong
		PkgSpec spec;
		spec.downstreamDescLen = 0xFFFF;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("Downstream device record 0: Descriptor data runs past RecordLength") != std::string::npos);

		// One byte too long still fits in the record, so the overrun shows up at a later field
		spec.downstreamDescLen = 3;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("Downstream device record 0: ") != std::string::npos);
		CHECK(err.find("runs past RecordLength") != std::string::npos);
	}
	SUBCASE("downstream descriptor shorter than its record")
	{
		PkgSpec spec;
		spec.downstreamDescLen = 1;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("Downstream device record 0 has RecordLength") != std::string::npos);
	}
	SUBCASE("ComponentBitmapBitLength not a multiple of 8")
	{
		PkgSpec spec;
		spec.bitmapBits = 12;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
	}
	SUBCASE("header checksum")
	{
		PkgSpec spec;
		spec.corruptHeaderCrc = true;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("header checksum") != std::string::npos);
	}
	SUBCASE("payload checksum")
	{
		PkgSpec spec;
		spec.corruptPayloadCrc = true;
		CHECK_FALSE(parse(makePackage(spec), pkg, err));
		CHECK(err.find("payload checksum") != std::string::npos);
	}
	SUBCASE("every truncation")
	{
		PkgSpec spec;
		auto bytes = makePackage(spec);
		const size_t hdrSize = static_cast<size_t>(bytes[17] | (bytes[18] << 8));
		for (size_t n = 0; n < hdrSize; n++) {
			std::vector<uint8_t> cut(bytes.begin(), bytes.begin() + static_cast<long>(n));
			CHECK_FALSE(parse(cut, pkg, err));
		}
	}
}
