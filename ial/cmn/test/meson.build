# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT

# IAL common unit tests (doctest)

doctest_dep = dependency('doctest', required: true)

ial_cmn_test_deps = ial_cmn_deps + [doctest_dep]

metrics_registry_test = executable(
  'metrics_registry_test',
  'metrics_registry_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('metrics_registry_test', metrics_registry_test)

smi_test = executable(
  'smi_test',
  'smi_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  cpp_args: ial_cmn_cpp_args,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('smi_test', smi_test)

frame_loop_test = executable(
  'frame_loop_test',
  'frame_loop_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  cpp_args: ial_cmn_cpp_args,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('frame_loop_test', frame_loop_test)

query_test = executable(
  'query_test',
  'query_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  cpp_args: ial_cmn_cpp_args,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('query_test', query_test,
  env: {'QUERY_DOCS': meson.project_source_root() / 'docs' / 'sphinx' / 'xpu-smi' / 'query.rst'},
)

discovery_test = executable(
  'discovery_test',
  'discovery_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  dependencies: [doctest_dep, nlohmann_json_dep],
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('discovery_test', discovery_test)

version_report_test = executable(
  'version_report_test',
  'version_report_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  cpp_args: ial_cmn_cpp_args,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('version_report_test', version_report_test)
requirements_test = executable(
  'requirements_test',
  'requirements_test.cpp',
  include_directories: [
    global_inc,
    ial_cmn_inc,
  ],
  link_with: ial_cmn_lib,
  dependencies: ial_cmn_test_deps,
  link_args: is_linux ? ['-pie'] : [],
  build_by_default: true,
  install: false,
)

test('requirements_test', requirements_test)

if is_linux
  topology_test = executable(
    'topology_test',
    'topology_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: [ial_cmn_lib],
    dependencies: ial_cmn_test_deps,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('topology_test', topology_test)

  driver_mode_test = executable(
    'driver_mode_test',
    'driver_mode_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: [ial_cmn_lib],
    dependencies: ial_cmn_test_deps,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('driver_mode_test', driver_mode_test)

  dump_test = executable(
    'dump_test',
    'dump_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )

  test('dump_test', dump_test)

  raslog_test = executable(
    'raslog_test',
    'raslog_test.cpp',
    include_directories: [global_inc, ial_cmn_inc],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: is_linux ? ['-pie'] : [],
    build_by_default: true,
    install: false,
  )

  test('raslog_tests', raslog_test)

  # cmdAmc::saveAmcFile(): how amc --file saves what the AMC returned, written to a temporary directory and /dev/full
  amc_file_test = executable(
    'amc_file_test',
    'amc_file_test.cpp',
    include_directories: [global_inc, ial_cmn_inc],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('amc_file_test', amc_file_test)

  vgpu_test = executable(
    'vgpu_test',
    'vgpu_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: [ial_cmn_lib],
    dependencies: ial_cmn_test_deps,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('vgpu_test', vgpu_test)

  ps_test = executable(
    'ps_test',
    'ps_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('ps_test', ps_test)

  offline_pages_test = executable(
    'offline_pages_test',
    'offline_pages_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('offline_pages_test', offline_pages_test)

  cmd_stats_fdinfo_test = executable(
    'cmd_stats_fdinfo_test',
    'cmd_stats_fdinfo_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('cmd_stats_fdinfo_test', cmd_stats_fdinfo_test)

  cmd_stats_ras_test = executable(
    'cmd_stats_ras_test',
    'cmd_stats_ras_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('cmd_stats_ras_test', cmd_stats_ras_test)

  cmd_stats_vr_temp_test = executable(
    'cmd_stats_vr_temp_test',
    'cmd_stats_vr_temp_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('cmd_stats_vr_temp_test', cmd_stats_vr_temp_test)

  cmd_stats_freq_range_test = executable(
    'cmd_stats_freq_range_test',
    'cmd_stats_freq_range_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('cmd_stats_freq_range_test', cmd_stats_freq_range_test)

  crashlog_test = executable(
    'crashlog_test',
    'crashlog_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('crashlog_test', crashlog_test)

  # The IGSC device iterator is wrapped so that a test device given a PCI address
  # does not list the host's MEI devices.
  config_test = executable(
    'config_test',
    'config_test.cpp',
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: [
      '-pie',
      '-Wl,--wrap=igsc_device_iterator_create',
      '-Wl,--wrap=igsc_device_iterator_next',
      '-Wl,--wrap=igsc_device_iterator_destroy',
    ],
    build_by_default: true,
    install: false,
  )

  test('config_test', config_test)

  health_test = executable(
    'health_test',
    ['health_test.cpp', fake_temperature_sysman_src],
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('health_test', health_test)

  temperature_metrics_test = executable(
    'temperature_metrics_test',
    ['temperature_metrics_test.cpp', fake_temperature_sysman_src],
    include_directories: [
      global_inc,
      ial_cmn_inc,
    ],
    link_with: ial_cmn_lib,
    dependencies: ial_cmn_test_deps,
    cpp_args: ial_cmn_cpp_args,
    link_args: ['-pie'],
    build_by_default: true,
    install: false,
  )

  test('temperature_metrics_test', temperature_metrics_test)

endif
