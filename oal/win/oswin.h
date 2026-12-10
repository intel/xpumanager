/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _OSWIN_H
#define _OSWIN_H

#if defined(_WIN32) && defined(_MSC_VER)

#define NOMINMAX
#include <cstdlib>
#include <string>
#include <string_view>
#include <system_error>
#include <windows.h>
#include <process.h>
#include <conio.h>
#include <io.h>
#include <vector>
#include <optional>
#include <unordered_map>
#include "slot_power.h"

#ifdef LIBXPUM_EXPORTS
#define LIBXPUM_API __declspec(dllexport)
#elif defined(LIBXPUM_STATIC)
#define LIBXPUM_API
#else
#define LIBXPUM_API __declspec(dllimport)
#endif

class thread_id
{

protected:
	HANDLE thread_hdl;

public:
	thread_id(HANDLE hdl) { thread_hdl = hdl; }
	HANDLE ret_thread_uid() { return thread_hdl; }
};

struct option
{
	const char *name;
	int has_arg;
	int *flag;
	int val;
};

#define ZERO_MEM(ptr, size) SecureZeroMemory(ptr, size)
#define AMC_PATH L"\\\\.\\NF_I2C_BUS_00_0x0040"
#define FOPEN_S(pFile, filename, mode) fopen_s((pFile), (filename), (mode))
#define MAX_I2C_BUFFER_SIZE 128
#define FILE_DEVICE_SPB_PERIPHERAL 0x400
#define IOCTL_SPBTESTTOOL_OPEN CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x700, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_CLOSE CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x701, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_LOCK CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x702, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_UNLOCK CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x703, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_WRITEREAD CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x704, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_LOCK_CONNECTION CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x705, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_UNLOCK_CONNECTION                                                                            \
	CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x706, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_SIGNAL_INTERRUPT CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x707, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_WAIT_ON_INTERRUPT                                                                            \
	CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x708, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_SEQUENCE CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x709, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_GPIO CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x710, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_INTENABLE CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x711, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_INTDISABLE CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x712, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_GPIO_SPECIAL CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x713, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_DELAYEDWRITE CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x714, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_DELAYEDWRITESTATUS                                                                           \
	CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x715, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_DELAYEDWRITECANCEL                                                                           \
	CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x716, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPBTESTTOOL_PDI CTL_CODE(FILE_DEVICE_SPB_PERIPHERAL, 0x717, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define STRCPY_S(dest, sz, src) strcpy_s(dest, sz, src)

/**
 * @brief Convert a wide string (UTF-16LE) to a UTF-8 std::string.
 *
 * Intended for logging only — wide-character values must not be passed
 * directly to the logger's narrow std::format strings.
 *
 * @param ws Wide-character string to convert.  May be null; returns "(null)".
 * @return UTF-8 encoded std::string.
 */
[[nodiscard]] inline std::string wtos(const wchar_t *ws)
{
	if (!ws)
		return "(null)";
	if (*ws == L'\0')
		return {};
	const int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
	if (len <= 0)
		return "(invalid wide string)";
	std::string out(static_cast<std::size_t>(len - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
	return out;
}
#define STRNCPY_S(dest, src, sz) strncpy_s(dest, sz, src, _TRUNCATE)
#define STRCASECMP _stricmp
#define THREAD_RET DWORD WINAPI
#define GETOPT_LONG getopt_long
#define no_argument 0
#define required_argument 1
#define optional_argument 2
#define GETGFXFWSTATUS(meiPath) GfxFwStatus::NORMAL
#define GETPCHPRODSTATE(meiPath) (UNUSED_VAR(meiPath), std::string{})
#define SETENV(name, value) _putenv_s(name, value)
#define UNSETENV(name) _putenv_s(name, "")
#define MSLEEP(ms) Sleep(ms)
#define GETCH (char)_getch
#define RESTORE_TERMINAL()
#define STDIN_ISATTY() _isatty(_fileno(stdin))
// Windows has no POSIX foreground-process-group concept; console processes can always
// write to the console regardless of launch context, so foreground == tty here.
#define STDIN_IS_FOREGROUND() _isatty(_fileno(stdin))
#define GET_LOCAL_CPUS(bdf) (UNUSED_VAR(bdf), std::string(""))
#define GET_CPU_LIST(bdf) (UNUSED_VAR(bdf), std::string(""))
#define GET_TOPOLOGY(bdf, e) (UNUSED_VAR(bdf), UNUSED_VAR(e), 0)
#define EXPORT_TOPOLOGY_XML(filename, gpuDevices) (UNUSED_VAR(filename), UNUSED_VAR(gpuDevices), 0)
#define GETLOGS(f) 0
#define CRASHLOG_AVAILABLE() false
#define CRASHLOG_LIST_SOURCES(bdfs, out) (UNUSED_VAR(bdfs), UNUSED_VAR(out), 1)
#define CRASHLOG_CONTROL(verb, bdf, out) (UNUSED_VAR(verb), UNUSED_VAR(bdf), UNUSED_VAR(out), 1)
#define CRASHLOG_EXTRACT(bdf, dir, files, out) (UNUSED_VAR(bdf), UNUSED_VAR(dir), UNUSED_VAR(files), UNUSED_VAR(out), 1)
#define CRASHLOG_DECODE(in, json, out) (UNUSED_VAR(in), UNUSED_VAR(json), UNUSED_VAR(out), 1)
#define GETDRMPATH(bdf) ""
/**
 * @brief Whether GPUs have DRM device nodes (/dev/dri/cardN) on this OS.
 *
 * They do not here, so discovery leaves the DRM Device field out rather than printing it blank.
 *
 * @retval false always
 */
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define DRM_DEVICE_SUPPORTED() false
#define CREATEVFS(deviceInfoPtr) (UNUSED_VAR(deviceInfoPtr), 0)
#define REMOVEVFS(deviceInfoPtr) (UNUSED_VAR(deviceInfoPtr), 0)
#define LISTVFS(deviceInfoPtr, result) (UNUSED_VAR(deviceInfoPtr), UNUSED_VAR(result), 0)
#define VMXSUPPORT() 0
#define IOMMUSUPPORT() 0
#define SRIOVSUPPORT(deviceInfoPtr) (UNUSED_VAR(deviceInfoPtr), 0)
#define GETKERNELVERSION() std::string("")
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define GETKERNELDRIVERVERSION(bdf) getKernelDriverVersion(bdf)
std::string getKernelDriverVersion(const std::string &bdf);
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define GETBOUNDPCIDRIVERNAME(bdf) (UNUSED_VAR(bdf), std::string(""))
#define GETPCISLOTLABEL(bdf, permissionDenied) (UNUSED_VAR(bdf), UNUSED_VAR(permissionDenied), std::string(""))
// PCI sysfs recovery is Linux-only: no device is recognised, so nothing is reset.
[[nodiscard]] constexpr bool isIntelGpu(UNUSED std::string_view bdf) noexcept { return false; }
[[nodiscard]] constexpr bool isRootComplexIntegrated(UNUSED std::string_view bdf) noexcept { return false; }
[[nodiscard]] inline std::error_code resetPciFunction(UNUSED std::string_view bdf)
{
	return std::make_error_code(std::errc::not_supported);
}
static constexpr std::string FINDRESOURCEFILE(UNUSED const std::string &relativePath) { return std::string{}; }
/**
 * @brief Cold reset is Linux-only: xpu-smi has no slot power control on Windows
 *
 * @param [in] gpuBdf BDF of the GPU, unused
 * @return A SlotPowerInfo whose support is SlotPowerSupport::NoSlotControl
 */
[[nodiscard]] static inline SlotPowerInfo getSlotPowerSupport(UNUSED const std::string &gpuBdf)
{
	SlotPowerInfo slot;
	slot.support = SlotPowerSupport::NoSlotControl;
	return slot;
}
static inline int coldResetViaSysfs(UNUSED const std::string &gpuBdf) { return -1; }
static inline std::string getParentOfUpstreamPortBdf(UNUSED const std::string &gpuBdf) { return std::string{}; }
static inline int maskSLDInPCIeConfig(UNUSED const std::string &portBdf, UNUSED bool *wasAlreadyMasked = nullptr)
{
	return -1;
}
static inline int unmaskSLDInPCIeConfig(UNUSED const std::string &portBdf, UNUSED bool keepMasked = false)
{
	return -1;
}
static inline int removePCIeDevice(UNUSED const std::string &bdf) { return -1; }
static inline int rescanPCIeDevice(UNUSED const std::string &bdf, UNUSED const std::string &deviceUid) { return -1; }
static inline std::vector<uint32_t> getGpuProcessesByBdf(UNUSED const std::string &gpuBdf) { return {}; }
static inline std::vector<std::string> getDevicesSharingSlotWith(UNUSED const std::string &gpuBdf) { return {}; }
static inline bool euMetricsSafeOnThisKernel(UNUSED std::string *unsafeKernelRelease = nullptr) { return true; }
/**
 * @brief Reads the PCI subsystem device ID of a device; not implemented on Windows.
 *
 * @param [in] bdf PCI BDF address of the device (unused)
 * @return Always std::nullopt
 */
[[nodiscard]] static inline std::optional<uint16_t> getPciSubsystemDeviceId(UNUSED std::string_view bdf)
{
	return std::nullopt;
}
/**
 * @brief Whether xpu-smi may open the Level Zero sysman engine counters on this host.
 *
 * Windows keeps engine utilization on the sysman engine counters; the Linux version says
 * why Linux does not.
 *
 * @retval true always
 */
[[nodiscard]] static inline bool sysmanEngineCountersAllowed() { return true; }
inline bool hasEnv(const char *name)
{
	char *value = nullptr;
	size_t length = 0;
	if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
		return false;
	}
	free(value); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
	return true;
}

inline std::optional<std::string> getEnv(const char *name)
{
	char *value = nullptr;
	size_t length = 0;
	if (_dupenv_s(&value, &length, name) != 0 || value == nullptr)
		return std::nullopt;
	std::string result{value};
	free(value); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
	return result;
}

using funcptr = DWORD(WINAPI *)(void *inputParams);
extern char *optarg; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
extern int optind;

// Topology types (Linux implementations not available on Windows)
struct NicInfo
{
	std::string name;
	std::string bdfAddress;
	std::string cpuAffinity;
};

// Forward declaration for topology (command not available on Windows)
struct GpuDeviceInfo
{
	int deviceIndex;
	std::string bdfAddress;
	std::string cpuAffinity;
};

inline std::optional<std::vector<NicInfo>> GET_SYSTEM_NICS() { return std::nullopt; }
inline std::unordered_map<std::string, std::optional<int>> GET_NUMA_NODES(const std::vector<std::string> &)
{
	return {};
} // NOLINT(readability-identifier-naming) // Match MACRO style while providing a better interface for navigation
struct PcieBridgeLink
{
	std::string bdf{};
	bool isHostBridge{};
};
using PciePath = std::vector<PcieBridgeLink>;
inline std::unordered_map<std::string, PciePath> GET_PCIE_PATHS(const std::vector<std::string> &)
{
	return {};
} // NOLINT(readability-identifier-naming) // Match MACRO style while providing a better interface for navigation

int getopt(int argc, char *argv[], char *optstring);
int getopt_long(int argc, char *const argv[], const char *optstring, const struct option *longopts, int *longindex);
void *align_alloc(size_t size);
thread_id *create_thread(funcptr thread, void *args);
void wait_for_thread(thread_id *tid);
std::string getLocalCpus(const std::string &bdf);
std::string getCpuList(const std::string &bdf);
int amcCardDiscovery(std::vector<amcCardInfo> *amcDeviceList);

/**
 * @brief Report whether an executable named @p name is reachable via %PATH%.
 *
 * Windows counterpart of the Linux helper, provided for future commands that
 * shell out on Windows. Only files matching the executable/script policy
 * (%PATHEXT%, or a built-in fallback including .ps1 when it is unset) count: a
 * @p name that carries an extension is accepted only when that extension is in
 * the policy, and a bare name is tried against each policy extension.
 */
bool isExecutableInPath(const std::string &name);

#endif // defined(_WIN32) && defined(_MSC_VER)

#endif
