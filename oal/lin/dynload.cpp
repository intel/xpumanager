/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "dynload.h"
#include <algorithm>
#include <cctype>
#include <dlfcn.h>
#include <filesystem>
#include <link.h>
#include <ranges>
#include <system_error>

void *resolveL0Sym(const char *name) noexcept
{
	// RTLD_NOLOAD: attach to the already-loaded Level Zero loader without
	// triggering a fresh load, and without searching LD_PRELOAD-injected
	// libraries. Returns nullptr (gracefully) if ze_loader is not mapped.
	static void *handle = dlopen("libze_loader.so.1", RTLD_NOW | RTLD_NOLOAD);
	if (handle == nullptr) {
		return nullptr;
	}
	return dlsym(handle, name);
}

std::optional<std::string> driverVersionFromFileName(std::string_view fileName)
{
	constexpr std::string_view prefix = "libze_intel_gpu.so.";
	if (!fileName.starts_with(prefix)) {
		return std::nullopt;
	}
	const std::string_view version = fileName.substr(prefix.size());
	// major.minor.build, the form the zeInit path prints; "1" alone is the soname, not a version.
	constexpr std::size_t versionParts = 3;
	std::size_t parts = 0;
	for (const auto part : version | std::views::split('.')) {
		const std::string_view digits{part.begin(), part.end()};
		if (digits.empty() || !std::ranges::all_of(digits, [](unsigned char c) { return std::isdigit(c) != 0; })) {
			return std::nullopt;
		}
		++parts;
	}
	return parts == versionParts ? std::optional<std::string>{version} : std::nullopt;
}

std::optional<std::string> loadedGpuDriverVersion()
{
	void *handle = dlopen("libze_intel_gpu.so.1", RTLD_NOW | RTLD_NOLOAD);
	if (handle == nullptr) {
		return std::nullopt;
	}
	link_map *map = nullptr;
	const bool found = dlinfo(handle, RTLD_DI_LINKMAP, &map) == 0 && map != nullptr && map->l_name != nullptr;
	const std::string path = found ? map->l_name : "";
	dlclose(handle); // drops only the reference RTLD_NOLOAD added
	std::error_code ec;
	const std::filesystem::path resolved = std::filesystem::canonical(path, ec);
	return ec ? std::nullopt : driverVersionFromFileName(resolved.filename().string());
}

bool loadedGpuDriverVersionSupported() noexcept { return true; }
