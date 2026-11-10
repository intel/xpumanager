# Copyright (C) 2025-2026 Intel Corporation
# SPDX-License-Identifier: MIT

# OAL (OS Abstraction Layer) build

# Platform-specific source files
oal_inc_dirs = [include_directories('.')] # Include the oal folder itself
oal_deps = [thread_dep, levelzero_dep, bdf_dep, igsc_dep, compat_dep]

if is_windows
  oal_sources = files(
    'progress.cpp',
    'win/dllmain.cpp',
    'win/dynload.cpp',
    'win/eu_stall.cpp',
    'win/fs_lock.cpp',
    'win/gpu_count.cpp',
    'win/http_client.cpp',
    'win/i2c_interface.cpp',
    'win/kernel_driver.cpp',
    'win/pci_link.cpp',
    'win/privilege.cpp',
    'win/process_exit.cpp',
    'win/module_info.cpp',
    'win/path_lookup_win.cpp',
    'win/privilege.cpp',
    'win/proc_fdinfo.cpp',
    'win/process_platform.cpp',
    'win/board_cache.cpp',
    'win/terminal.cpp',
    'win/watchdog_os.cpp',
    'win/thread.cpp',
    'win/win.cpp',
  )
  oal_inc_dirs += [include_directories('win')]
  oal_deps += windows_deps
elif is_linux
  oal_sources = files(
    'progress.cpp',
    'lin/crashlog_lin.cpp',
    'lin/dynload.cpp',
    'lin/eu_stall.cpp',
    'lin/crashlog_lin_exec.cpp',
    'lin/dbg_log.cpp',
    'lin/dmi_reader.cpp',
    'lin/fs_lock.cpp',
    'lin/gpu_count.cpp',
    'lin/http_client.cpp',
    'lin/i2c_interface.cpp',
    'lin/kernel_driver.cpp',
    'lin/lin.cpp',
    'lin/linvf.cpp',
    'lin/module_info.cpp',
    'lin/path_lookup.cpp',
    'lin/pci_database.cpp',
    'lin/pci_sysfs.cpp',
    'lin/privilege.cpp',
    'lin/proc_fdinfo.cpp',
    'lin/process_exit.cpp',
    'lin/process_platform.cpp',
    'lin/board_cache.cpp',
    'lin/terminal.cpp',
    'lin/topology.cpp',
    'lin/vf_lmem.cpp',
    'lin/pch_prod_state.cpp',
    'lin/vram_debugfs.cpp',
    'lin/watchdog_os.cpp',
  )
  oal_inc_dirs += [include_directories('lin')]
  oal_deps += [cpp.find_library('dl', required: false)]
  # Add hwloc dependency for Linux topology functionality
  # Treat as system dependency to avoid warnings in hwloc headers
  hwloc_dep = dependency('hwloc', required: true, include_type: 'system')
  oal_deps += [hwloc_dep]
  # Add curl dependency for Linux redfish functionality
  curl_dep = dependency('libcurl', required: true)
  oal_deps += [curl_dep]
  # Add pciaccess dependency for PCI/SRIOV functionality
  pciaccess_dep = dependency('pciaccess', required: true)
  oal_deps += [pciaccess_dep]
  metee_dep = dependency('metee', required: false)
  if not metee_dep.found()
    # Fallback if pkg-config files not found.
    metee_dep = declare_dependency(
      dependencies: cpp.find_library('metee', required: true, has_headers: ['metee.h']),
    )
  endif
  oal_deps += [metee_dep]

  subdir('lin/test')
endif

# Set correct CRT flags for Windows with override capability
oal_cpp_args = []
if is_windows
  if get_option('shared_library')
    oal_cpp_args += ['-DLIBXPUM_EXPORTS']
  else
    oal_cpp_args += ['-DLIBXPUM_STATIC']
  endif
  if get_option('buildtype').startswith('debug')
    # Use /FORCE to override any previous /MD settings from dependencies
    oal_cpp_args += ['/MDd', '/D_DEBUG']
  else
    oal_cpp_args += ['/MD', '/DNDEBUG']
  endif
endif

# OAL static library
oal_lib = static_library(
  'oal',
  oal_sources,
  include_directories: [global_inc, include_directories('../hal/core')] + oal_inc_dirs,
  dependencies: oal_deps,
  cpp_args: oal_cpp_args,
  install: false,
)

# OAL dependency for other components
oal_dep = declare_dependency(link_with: oal_lib, include_directories: oal_inc_dirs)
