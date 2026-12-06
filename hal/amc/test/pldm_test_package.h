/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef __PLDM_TEST_PACKAGE_H
#define __PLDM_TEST_PACKAGE_H

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

// A DSP0267 v1.0 firmware update package with several components, built in memory, for the tests that run a
// firmware update on it: the AMC update (hal/amc) and the COMPOSITE update (hal/core). Both package parsers
// accept it; pldm_fwpackage_test covers the layouts of the other format revisions.
namespace pldm_test {

/** @brief One component image of a test package */
struct Component
{
	uint16_t identifier = 0;
	std::string version = "1.0";
	std::vector<uint8_t> image = std::vector<uint8_t>(64, 0xA5);
	uint16_t options = 0x0001; // ComponentOptions: bit 0 Force Update supported
	uint16_t classification = 0x000A;
};

namespace detail {

inline void u8(std::vector<uint8_t> &b, uint8_t v) { b.push_back(v); }
inline void u16(std::vector<uint8_t> &b, uint16_t v)
{
	b.push_back(static_cast<uint8_t>(v & 0xFF));
	b.push_back(static_cast<uint8_t>(v >> 8));
}
inline void u32(std::vector<uint8_t> &b, uint32_t v)
{
	u16(b, static_cast<uint16_t>(v & 0xFFFF));
	u16(b, static_cast<uint16_t>(v >> 16));
}
inline void put16(std::vector<uint8_t> &b, size_t at, uint16_t v)
{
	b[at] = static_cast<uint8_t>(v & 0xFF);
	b[at + 1] = static_cast<uint8_t>(v >> 8);
}
inline void put32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
	put16(b, at, static_cast<uint16_t>(v & 0xFFFF));
	put16(b, at + 2, static_cast<uint16_t>(v >> 16));
}
inline void str(std::vector<uint8_t> &b, const std::string &s) { b.insert(b.end(), s.begin(), s.end()); }

inline uint32_t crc32(const uint8_t *data, size_t len)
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

} // namespace detail

/**
 * @brief Builds a DSP0267 v1.0 package with one firmware device record that applies to every component
 *
 * @param [in] components The component images, in package order; at most 16
 * @return std::vector<uint8_t> The package, with a valid header checksum
 */
inline std::vector<uint8_t> makePackage(const std::vector<Component> &components)
{
	using namespace detail;
	// PackageHeaderIdentifier of DSP0267 v1.0
	static const uint8_t uuid[16] = {0xf0, 0x18, 0x87, 0x8c, 0xcb, 0x7d, 0x49, 0x43,
									 0x98, 0x00, 0xa0, 0x2f, 0x05, 0x9a, 0xca, 0x02};
	constexpr uint16_t bitmapBits = 16;

	std::vector<uint8_t> p(uuid, uuid + 16);
	u8(p, 0x01); // PackageHeaderFormatRevision
	const size_t hdrSizeAt = p.size();
	u16(p, 0);
	p.insert(p.end(), 13, 0x11); // PackageReleaseDateTime
	u16(p, bitmapBits);
	u8(p, 1); // ASCII
	u8(p, 4);
	str(p, "v1.0");

	// One firmware device ID record
	u8(p, 1);
	const size_t recStart = p.size();
	u16(p, 0); // RecordLength, patched below
	u8(p, 2);  // two descriptors
	u32(p, 0); // DeviceUpdateOptionFlags
	u8(p, 1);
	u8(p, 3);
	u16(p, 0); // FirmwareDevicePackageDataLength
	uint16_t applicable = 0;
	for (size_t i = 0; i < components.size(); i++) {
		applicable = static_cast<uint16_t>(applicable | (1u << i));
	}
	u16(p, applicable);
	str(p, "set");
	u16(p, 0x0000); // PCI vendor ID
	u16(p, 2);
	u16(p, 0x8086);
	u16(p, 0x0002); // UUID
	u16(p, 16);
	p.insert(p.end(), 16, 0x22);
	put16(p, recStart, static_cast<uint16_t>(p.size() - recStart));

	// Component image information area
	u16(p, static_cast<uint16_t>(components.size()));
	std::vector<size_t> locAt;
	for (const Component &c : components) {
		u16(p, c.classification);
		u16(p, c.identifier);
		u32(p, 0xFFFFFFFF); // ComponentComparisonStamp
		u16(p, c.options);
		u16(p, 0x0000); // RequestedComponentActivationMethod
		locAt.push_back(p.size());
		u32(p, 0); // ComponentLocationOffset, patched below
		u32(p, static_cast<uint32_t>(c.image.size()));
		u8(p, 1); // ASCII
		u8(p, static_cast<uint8_t>(c.version.size()));
		str(p, c.version);
	}

	const size_t crcAt = p.size();
	const size_t hdrSize = crcAt + 4;
	put16(p, hdrSizeAt, static_cast<uint16_t>(hdrSize));
	u32(p, 0); // PackageHeaderChecksum, patched below
	for (size_t i = 0; i < components.size(); i++) {
		put32(p, locAt[i], static_cast<uint32_t>(p.size()));
		p.insert(p.end(), components[i].image.begin(), components[i].image.end());
	}
	put32(p, crcAt, crc32(p.data(), crcAt));
	return p;
}

/** @brief A file holding a test package, removed when it goes out of scope */
struct PackageFile
{
	std::string path;

	/**
	 * @brief Writes the bytes to a new file made by mkstemp()
	 *
	 * @param [in] bytes The file content
	 */
	explicit PackageFile(const std::vector<uint8_t> &bytes)
	{
		char name[] = "/tmp/pldm_test_package_XXXXXX";
		const int fd = mkstemp(name);
		if (fd >= 0) {
			close(fd);
			path = name;
			std::ofstream(path, std::ios::binary)
				.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		}
	}

	PackageFile(const PackageFile &) = delete;
	PackageFile &operator=(const PackageFile &) = delete;

	/** @brief Removes the file */
	~PackageFile()
	{
		if (!path.empty()) {
			unlink(path.c_str());
		}
	}
};

} // namespace pldm_test

#endif // __PLDM_TEST_PACKAGE_H
