# Copyright (C) 2025-2026 Intel Corporation
# SPDX-License-Identifier: MIT

# HAL core (Hardware Abstraction Layer Core) build

hal_core_sources = files(
  'bounded_call.cpp',
  'debug.cpp',
  'device.cpp',
  'driver.cpp',
  'ecc.cpp',
  'enginegroup.cpp',
  'fabric.cpp',
  'fan.cpp',
  'file_io.cpp',
  'firmware.cpp',
  'frequency.cpp',
  'memory.cpp',
  'memory_vendor.cpp',
  'metric.cpp',
  'oem_serial.cpp',
  'pci.cpp',
  'power.cpp',
  'process.cpp',
  'ras.cpp',
  'scheduler.cpp',
  'standby.cpp',
  'sysman.cpp',
  'temperature.cpp',
  'threading.cpp',
  'vf.cpp',
)

hal_core_inc = include_directories('.')

# extensions-only sources (dev branch only)
# These files are only included when building with -Dextensions=true
extensions_enabled = get_option('extensions')
extensions_inc_dirs = []

if extensions_enabled
  message('Extensions: Building with extended features enabled')
  subdir('extensions')
  hal_core_sources += hal_core_extension_sources
  extensions_inc_dirs = [hal_core_extension_inc]
else
  hal_core_sources += files('cpu_visible_memory.cpp')
  hal_core_sources += files('offline_page.cpp')
endif
hal_core_sources += files('cperlog.cpp')

# Shared library
libxpum_shared = shared_library(
  'xpum',
  hal_core_sources,
  include_directories: [
    global_inc,
    hal_core_inc,
    oal_inc_dirs,
    include_directories('../fwupd'),
    include_directories('../amc'),
    include_directories('../../ial/cli'),
  ]
  + extensions_inc_dirs,
  dependencies: [levelzero_dep, igsc_dep, oal_dep, fwupd_dep, nlohmann_json_dep, compat_dep, units_dep, circuit_breaker_dep]
  + windows_deps,
  version: xpum_version,
  soversion: xpum_version.split('.')[0],
  build_by_default: get_option('shared_library'),
  install: get_option('shared_library'),
  install_dir: get_option('libdir'),
)

# Static library
libxpum_static = static_library(
  'xpum',
  hal_core_sources,
  include_directories: [
    global_inc,
    hal_core_inc,
    oal_inc_dirs,
    include_directories('../fwupd'),
    include_directories('../amc'),
    include_directories('../../ial/cli'),
  ]
  + extensions_inc_dirs,
  dependencies: [levelzero_dep, igsc_dep, oal_dep, fwupd_dep, amc_dep, nlohmann_json_dep, compat_dep, units_dep, circuit_breaker_dep]
  + windows_deps,
  install: get_option('static_library'),
  install_dir: get_option('libdir'),
)

# Create dependency object for the HAL core library
libxpum_dep = declare_dependency(
  link_with: get_option('shared_library') ? libxpum_shared : libxpum_static,
  include_directories: hal_core_inc,
  dependencies: [levelzero_dep, igsc_dep, nlohmann_json_dep],
)

# On Windows builds, copy the DLL next to xpu-smi.exe so it can be
# found at runtime without modifying PATH
# Alternatively, `meson devenv -C {builddir}` will set the path automatically
# NOTE: if it fails, it may need to be ran in cmd or with `meson devenv -C {builddir} --shell=cmd`
if is_windows and get_option('shared_library')
  python = import('python').find_installation(required: true)
  custom_target(
    'copy_xpum_dll',
    input: libxpum_shared,
    output: '.xpum_dll_copy.stamp',
    command: [
      python,
      '-c', 'import shutil, sys, pathlib; dst = sys.argv[2]; pathlib.Path(dst).parent.mkdir(parents=True, exist_ok=True); shutil.copy2(sys.argv[1], dst); open(sys.argv[3], "w").close()',
      '@INPUT0@',
      meson.project_build_root() / 'ial' / 'cli' / ('xpum-' + major + '.dll'),
      '@OUTPUT0@',
    ],
    build_by_default: true,
    install: false,
  )
endif

if get_option('with_tests')
  doctest_dep = dependency('doctest', required: true)
  # Fake Level Zero temperature calls, shared with the health tests in ial/cmn/test.
  fake_temperature_sysman_src = files('test/fake_temperature_sysman.cpp')
  temperature_test = executable(
    'temperature_test',
    files('test/temperature_test.cpp') + fake_temperature_sysman_src,
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('temperature_tests', temperature_test)

  bounded_call_test = executable(
    'bounded_call_test',
    files('test/bounded_call_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep, circuit_breaker_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('bounded_call_tests', bounded_call_test)

  # Pure logic: the NOT_READY retry, the choice of the reported power limit and the power health
  # threshold helpers; no GPU.
  power_limit_test = executable(
    'power_limit_test',
    files('test/power_limit_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('power_limit_tests', power_limit_test)

  # Defines the RAS entry points itself, so it runs without a GPU.
  ras_test = executable(
    'ras_test',
    files('test/ras_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep, circuit_breaker_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('ras_tests', ras_test)

  # Defines the Level Zero frequency calls itself, so it runs without a GPU.
  frequency_test = executable(
    'frequency_test',
    files('test/frequency_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('frequency_tests', frequency_test)
  message('Temperature unit tests enabled')

  memory_test = executable(
    'memory_test',
    files('test/memory_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('memory_tests', memory_test)
  message('Memory unit tests enabled')

  # The extensions builds of the CPU visible (BAR1) memory and of the offline memory pages. Each
  # defines the Level Zero entry points it calls itself, so they run without a GPU.
  if extensions_enabled
    cpu_visible_memory_test = executable(
      'cpu_visible_memory_test',
      files('test/cpu_visible_memory_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs] + extensions_inc_dirs,
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: is_linux ? ['-pie'] : [],
      build_by_default: true,
      install: false,
    )
    test('cpu_visible_memory_tests', cpu_visible_memory_test)

    page_offline_test = executable(
      'page_offline_test',
      files('test/page_offline_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs] + extensions_inc_dirs,
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: is_linux ? ['-pie'] : [],
      build_by_default: true,
      install: false,
    )
    test('page_offline_tests', page_offline_test)
  endif

  enginegroup_test = executable(
    'enginegroup_test',
    files('test/enginegroup_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('enginegroup_tests', enginegroup_test)
  message('Engine group unit tests enabled')

  amc_lease_test = executable(
    'amc_lease_test',
    files('../amc/test/amc_lease_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs, include_directories('../amc')],
    link_with: libxpum_static,
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('amc_lease_tests', amc_lease_test, timeout: 60)

  l0_loader_trace_test = executable(
    'l0_loader_trace_test',
    files('test/l0_loader_trace_test.cpp'),
    include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
    dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )
  test('l0_loader_trace_tests', l0_loader_trace_test)

  if is_linux
    gscupd_test = executable(
      'gscupd_test',
      files('../fwupd/test/gscupd_test.cpp'),
      include_directories: [
        global_inc,
        hal_core_inc,
        oal_inc_dirs,
        include_directories('../fwupd'),
        include_directories('../amc'),
      ],
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: [
        '-pie',
        '-Wl,--wrap=igsc_device_init_by_device',
        '-Wl,--wrap=igsc_device_fw_version',
        '-Wl,--wrap=igsc_image_fw_version',
        '-Wl,--wrap=igsc_get_last_firmware_status',
        '-Wl,--wrap=igsc_device_close',
        '-Wl,--wrap=igsc_device_iterator_create',
        '-Wl,--wrap=igsc_device_iterator_destroy',
        '-Wl,--wrap=igsc_image_fwdata_init',
        '-Wl,--wrap=igsc_image_fwdata_version2',
        '-Wl,--wrap=igsc_image_fwdata_release',
        '-Wl,--wrap=igsc_device_fwdata_version2',
        '-Wl,--wrap=igsc_device_fw_update_status',
        '-Wl,--wrap=zesFirmwareGetProperties',
        '-Wl,--wrap=zesFirmwareFlash',
        '-Wl,--wrap=zesFirmwareGetFlashProgress',
      ],
      build_by_default: true,
      install: false,
    )
    test('gscupd_tests', gscupd_test)
    message('GSC firmware update unit tests enabled')

    firmware_test = executable(
      'firmware_test',
      files('test/firmware_test.cpp'),
      include_directories: [
        global_inc,
        hal_core_inc,
        oal_inc_dirs,
        include_directories('../fwupd'),
        include_directories('../amc'),
        include_directories('../amc/test'), # pldm_test_package.h
      ],
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: [
        '-pie',
        '-Wl,--wrap=zesDeviceEnumFirmwares',
        '-Wl,--wrap=zesFirmwareGetProperties',
        '-Wl,--wrap=zesFirmwareFlash',
        '-Wl,--wrap=zesFirmwareGetFlashProgress',
        '-Wl,--wrap=zesDevicePciGetProperties',
        '-Wl,--wrap=zesDriverGetExtensionProperties',
        '-Wl,--wrap=zesDeviceGetState',
        '-Wl,--wrap=igsc_device_iterator_create',
        '-Wl,--wrap=igsc_device_iterator_next',
        '-Wl,--wrap=igsc_device_iterator_destroy',
        '-Wl,--wrap=igsc_device_init_by_device',
        '-Wl,--wrap=igsc_device_fw_version',
        '-Wl,--wrap=igsc_device_fw_update_status',
        '-Wl,--wrap=igsc_get_last_firmware_status',
        '-Wl,--wrap=igsc_device_close',
        # version checks of the GFX code and GFX_DATA components of a composite package
        '-Wl,--wrap=igsc_image_fw_version',
        '-Wl,--wrap=igsc_image_fwdata_init',
        '-Wl,--wrap=igsc_image_fwdata_version2',
        '-Wl,--wrap=igsc_image_fwdata_release',
        '-Wl,--wrap=igsc_device_fwdata_version2',
      ],
      build_by_default: true,
      install: false,
    )
    test('firmware_tests', firmware_test)
    message('Firmware unit tests enabled')

    process_test = executable(
      'process_test',
      files('test/process_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: ['-pie'],
      build_by_default: true,
      install: false,
    )
    test('process_tests', process_test)
    message('Process unit tests enabled')

    proc_fdinfo_test = executable(
      'proc_fdinfo_test',
      files('test/proc_fdinfo_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: ['-pie'],
      build_by_default: true,
      install: false,
    )
    test('proc_fdinfo_tests', proc_fdinfo_test)

    engine_policy_test = executable(
      'engine_policy_test',
      files('test/engine_policy_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
      link_with: libxpum_static,
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: ['-pie'],
      build_by_default: true,
      install: false,
    )
    test('engine_policy_tests', engine_policy_test)

    driver_util_test = executable(
      'driver_util_test',
      files('test/driver_util_test.cpp'),
      include_directories: [global_inc, hal_core_inc, oal_inc_dirs],
      dependencies: [doctest_dep, levelzero_dep, igsc_dep, nlohmann_json_dep],
      link_args: is_linux ? ['-pie'] : [],
      build_by_default: true,
      install: false,
    )
    test('driver_util_tests', driver_util_test)
    message('Driver util unit tests enabled')

  endif
else
  message('Skipping hal/core tests (pass -Dwith_tests=true to enable)')
endif
