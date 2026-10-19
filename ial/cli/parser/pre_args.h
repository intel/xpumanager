/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef PRE_ARGS_H
#define PRE_ARGS_H

#include <span>
#include <string>
#include <string_view>
#include <vector>

// Pre-extracted top-level arguments (stripped before CLI11 parsing).
struct PreArgs
{
	bool queryGpuFlag = false;
	std::string queryGpu;
	std::string deviceSpec;
	std::string displayType;
	// Which of --display / --metrics supplied displayType, so a rejection can name the flag the
	// user actually typed. Points at a flag-name literal, or empty if neither was given.
	std::string_view displayFlag;
	std::string loopStr;
	std::string countStr;
	std::string logFilePath;
	bool loopInMs = false;
	bool showAll = false; // --all: keep idle runtime contexts in the default view's process table
};

struct PreArgsResult
{
	PreArgs pre;
	std::vector<std::string> rest; ///< Tokens left for CLI11 and subcommand dispatch
};

/// Splits top-level flags from argv; see pre_args.cpp.
[[nodiscard]] PreArgsResult extractPreArgs(std::span<char *const> argv);

#endif // PRE_ARGS_H
