/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Tests for cmdAmc::saveAmcFile(), which saves what the AMC returned for amc --file.
 * They write into a private temporary directory, and to /dev/full for the write failures, and need no AMC or GPU.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#ifdef INFO
#undef INFO
#endif

#include "cmd_amc.h"
#include "utility/logger/logger.h"
#include <ze_api.h>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numeric>
#include <span>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

std::string progName = "test";

namespace {

constexpr std::string_view GPU_BDF = "0000:03:00.0";

/**
 * @brief Captures stdout and stderr apart while alive. The default logger sinks write PRINT() to std::cout and ERR()
 *        to std::cerr, so the buffers of those two streams are swapped for string buffers, and restored afterwards.
 *        doctest reports to std::cout as well, so no check runs while a capture is alive.
 */
class StreamCapture
{
	std::ostringstream out;
	std::ostringstream err;
	std::streambuf *savedOut;
	std::streambuf *savedErr;

public:
	/** @brief Install the default logger sinks and send std::cout and std::cerr into this capture. */
	StreamCapture() : savedOut(std::cout.rdbuf(out.rdbuf())), savedErr(std::cerr.rdbuf(err.rdbuf()))
	{
		Logger::instance().setSink(nullptr);
	}
	/** @brief Give std::cout and std::cerr their own buffers back. */
	~StreamCapture()
	{
		std::cout.rdbuf(savedOut);
		std::cerr.rdbuf(savedErr);
	}
	StreamCapture(const StreamCapture &) = delete;
	StreamCapture &operator=(const StreamCapture &) = delete;
	StreamCapture(StreamCapture &&) = delete;
	StreamCapture &operator=(StreamCapture &&) = delete;

	/**
	 * @brief What was written to stdout so far.
	 * @return The captured stdout text.
	 */
	[[nodiscard]] std::string stdoutText() const { return out.str(); }

	/**
	 * @brief What was written to stderr so far.
	 * @return The captured stderr text.
	 */
	[[nodiscard]] std::string stderrText() const { return err.str(); }
};

/**
 * @brief A private temporary directory, removed with everything in it when the object goes away.
 */
class TempDir
{
	std::filesystem::path dir;

public:
	/** @brief Create the directory, failing the test case if that is not possible. */
	TempDir()
	{
		std::string name = (std::filesystem::temp_directory_path() / "amc_file_test.XXXXXX").string();
		REQUIRE(mkdtemp(name.data()) != nullptr);
		dir = name;
	}
	/** @brief Remove the directory and everything in it. */
	~TempDir()
	{
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
	}
	TempDir(const TempDir &) = delete;
	TempDir &operator=(const TempDir &) = delete;
	TempDir(TempDir &&) = delete;
	TempDir &operator=(TempDir &&) = delete;

	/**
	 * @brief Path of a file in the directory.
	 * @param[in] name File name.
	 * @return The path.
	 */
	[[nodiscard]] std::filesystem::path file(std::string_view name) const { return dir / name; }
};

/**
 * @brief What cmdAmc::saveAmcFile() returned and printed.
 */
struct SaveResult
{
	ze_result_t result;
	std::string stdoutText;
	std::string stderrText;
};

/**
 * @brief Run cmdAmc::saveAmcFile() for the test GPU, with stdout and stderr captured apart.
 * @param[in] data     Data the AMC returned for the file.
 * @param[in] file     Path of the output file.
 * @param[in] fileType AMC file type that was read.
 * @return What saveAmcFile() returned and printed.
 */
SaveResult save(std::span<const uint8_t> data, const std::filesystem::path &file, uint16_t fileType)
{
	const StreamCapture capture;
	const ze_result_t result = cmdAmc::saveAmcFile(data, file.string(), fileType, GPU_BDF);
	return {.result = result, .stdoutText = capture.stdoutText(), .stderrText = capture.stderrText()};
}

/**
 * @brief Read a whole file.
 * @param[in] file Path of the file.
 * @return The bytes of the file.
 */
std::vector<uint8_t> readBytes(const std::filesystem::path &file)
{
	std::ifstream in(file, std::ios::binary);
	REQUIRE(in);
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/**
 * @brief Write a file, as an earlier read would have left it.
 * @param[in] file Path of the file.
 * @param[in] size Number of bytes to write.
 */
void writeOldFile(const std::filesystem::path &file, size_t size)
{
	std::ofstream outFile(file, std::ios::binary);
	outFile << std::string(size, 'x');
	outFile.close();
	REQUIRE(outFile);
	REQUIRE(std::filesystem::file_size(file) == size);
}

} // namespace

TEST_CASE("An empty AMC file is saved as an empty file and reported on stdout, not as an error")
{
	const TempDir dir;
	const std::filesystem::path file = dir.file("syst_log.bin");

	const SaveResult saved = save({}, file, 2);

	CHECK(saved.result == ZE_RESULT_SUCCESS);
	REQUIRE(std::filesystem::exists(file));
	CHECK(std::filesystem::file_size(file) == 0);
	CHECK(saved.stdoutText ==
		  "AMC file of type 2 on GPU 0000:03:00.0 is empty (0 bytes). Wrote empty file: " + file.string() + "\n");
	CHECK(saved.stderrText.empty());
}

TEST_CASE("An empty AMC file replaces a file left from an earlier read")
{
	const TempDir dir;
	const std::filesystem::path file = dir.file("amc_crash_dump.bin");
	writeOldFile(file, 100);

	const SaveResult saved = save({}, file, 1);

	CHECK(saved.result == ZE_RESULT_SUCCESS);
	CHECK(std::filesystem::file_size(file) == 0);
	CHECK(saved.stderrText.empty());
}

TEST_CASE("AMC file data is saved byte for byte, replacing a longer file left from an earlier read")
{
	const TempDir dir;
	const std::filesystem::path file = dir.file("gpu_bulk_telemetry.bin");
	writeOldFile(file, 2000);
	// Every byte value 0 to 255, in 1000 bytes
	std::vector<uint8_t> data(1000);
	std::iota(data.begin(), data.end(), uint8_t{0});

	const SaveResult saved = save(data, file, 4);

	CHECK(saved.result == ZE_RESULT_SUCCESS);
	CHECK(readBytes(file) == data);
	CHECK(saved.stdoutText ==
		  "Successfully read AMC file of type 4 on GPU 0000:03:00.0 and saved to " + file.string() + "\n");
	CHECK(saved.stderrText.empty());
}

TEST_CASE("An output file that cannot be created is an error, with or without data")
{
	const TempDir dir;
	const std::filesystem::path file = dir.file("missing-directory") / "syst_log.bin";

	for (const std::vector<uint8_t> &data : {std::vector<uint8_t>{}, std::vector<uint8_t>{1, 2, 3}}) {
		CAPTURE(data.size());

		const SaveResult saved = save(data, file, 2);

		CHECK(saved.result == ZE_RESULT_ERROR_UNKNOWN);
		CHECK(saved.stderrText == "[Error] Failed to open output file: " + file.string() + "\n");
		CHECK(saved.stdoutText.empty());
		CHECK_FALSE(std::filesystem::exists(file));
	}
}

TEST_CASE("Data that cannot be written is an error, whether write() fails or only close() does")
{
	// /dev/full accepts the open and fails every write with ENOSPC. 16 bytes stay buffered until close(); 64 KiB is
	// more than the stream buffer holds, so it is written at once and write() itself fails.
	const std::filesystem::path full = "/dev/full";
	if (!std::filesystem::exists(full)) {
		MESSAGE("/dev/full is not available, skipped");
		return;
	}

	for (const size_t size : {size_t{16}, size_t{64} * 1024}) {
		CAPTURE(size);
		const std::vector<uint8_t> data(size, 0xA5);

		const SaveResult saved = save(data, full, 3);

		CHECK(saved.result == ZE_RESULT_ERROR_UNKNOWN);
		CHECK(saved.stderrText == "[Error] Failed to write data to output file: /dev/full\n");
		CHECK(saved.stdoutText.empty());
	}
}
