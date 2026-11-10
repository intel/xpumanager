/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include <cerrno>
#include <climits>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif
#include <fstream>
#include <sstream>
#include <debug.h>
#include "file_io.h"

namespace {
// Unbuffered file descriptor I/O for writeFile(), on top of the POSIX calls or their MSVC CRT equivalents

/**
 * @brief Opens @p path for writing, creating or truncating it.
 *
 * @param[in] path Full path to the file
 * @param[out] fd The descriptor, valid only on success
 * @return 0 if successful, otherwise the errno of the failure (EIO if none was set)
 */
int openForWrite(const std::string &path, int &fd)
{
#ifdef _WIN32
	// _sopen_s rather than _open, which MSVC deprecates (an error under /sdl)
	const errno_t error = _sopen_s(&fd, path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT,
								   _SH_DENYNO, _S_IREAD | _S_IWRITE);
	return error == 0 ? 0 : (error > 0 ? static_cast<int>(error) : EIO);
#else
	fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	return fd >= 0 ? 0 : (errno != 0 ? errno : EIO);
#endif
}

/**
 * @brief Writes up to @p size bytes once.
 *
 * @return The number of bytes written, or a negative value with errno set
 */
long long writeOnce(int fd, const char *data, size_t size)
{
#ifdef _WIN32
	// _write takes an unsigned int count; the caller loops over anything larger
	const auto chunk = static_cast<unsigned int>(size < static_cast<size_t>(INT_MAX) ? size : INT_MAX);
	return _write(fd, data, chunk);
#else
	return ::write(fd, data, size);
#endif
}

/**
 * @brief Closes @p fd.
 *
 * @return 0 if successful, a non-zero value with errno set otherwise
 */
int closeFd(int fd)
{
#ifdef _WIN32
	return _close(fd);
#else
	return ::close(fd);
#endif
}
} // namespace

/**
 * @brief Helper function to read  text file contents, with trailing whitespace trimmed
 *
 * @param[in] path Full path to the file
 * @param[out] content String to store the file contents
 * @return 0 if successful, otherwise the errno of the failed open (EIO if none was set)
 */
int readFile(const std::string &path, std::string &content)
{
	std::ifstream ifs;
	std::stringstream ss;

	errno = 0;
	ifs.open(path);
	if (!ifs) {
		const int error = errno != 0 ? errno : EIO;
		ERR("read: {} open failed\n", path.c_str());
		ifs.close();
		return error;
	}
	ss << ifs.rdbuf();
	content.assign(ss.str());

	// Trim trailing whitespace (including newlines)
	content.erase(content.find_last_not_of(" \t\n\r\f\v") + 1);

	ifs.close();
	DBG("read: {} {}\n", path.c_str(), content.c_str());
	return 0;
}

/**
 * @brief Helper function to (over)write files
 *
 * @param[in] path Full path to the file
 * @param[in] content String to write to the file
 * @return 0 if successful, otherwise the errno of the failed open or write (EIO if none was set), so a
 *         sysfs or debugfs file reports the kernel's verdict on the value (EINVAL, EIO, ENOSPC, ...)
 */
int writeFile(const std::string &path, const std::string &content)
{
	// Unbuffered descriptor I/O, not std::ofstream: when an ofstream flush fails the data stays
	// buffered and the destructor writes it again, so a store the kernel rejected could still take
	// effect afterwards (e.g. sriov_numvfs enabling VFs after creation was reported failed).
	int fd = -1;
	const int openError = openForWrite(path, fd);
	if (openError != 0) {
		ERR("write: {} open failed\n", path.c_str());
		return openError;
	}
	size_t written = 0;
	while (written < content.size()) {
		errno = 0;
		const long long n = writeOnce(fd, content.data() + written, content.size() - written);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			const int error = (n < 0 && errno != 0) ? errno : EIO;
			ERR("write: {} failed\n", path.c_str());
			closeFd(fd);
			return error;
		}
		written += static_cast<size_t>(n);
	}
	errno = 0;
	if (closeFd(fd) != 0) {
		const int error = errno != 0 ? errno : EIO;
		ERR("write: {} close failed\n", path.c_str());
		return error;
	}
	return 0;
}

/**
 * @brief Split a string into tokens using a delimiter
 *
 * Utility function to tokenize a string by splitting on the specified delimiter.
 * Empty tokens are filtered out from the result.
 *
 * @param[in] s Input string to split
 * @param[in] delim Delimiter character to split on
 * @return std::vector<std::string> Vector of non-empty tokens
 */
std::vector<std::string> split(const std::string &s, char delim)
{
	std::vector<std::string> result;
	std::stringstream ss(s);
	std::string item;
	while (getline(ss, item, delim)) {
		if (item.size() > 0)
			result.push_back(item);
	}
	return result;
}