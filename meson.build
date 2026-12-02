# Copyright (C) 2025-2026 Intel Corporation
# SPDX-License-Identifier: MIT

# Compilers' C++20 support is experimental / partial:
# - https://en.cppreference.com/w/cpp/compiler_support/20.html
# - https://gcc.gnu.org/projects/cxx-status.html
# - https://clang.llvm.org/cxx_status.html
# Buildtype vs. warnings:
# - Buildtype (optimization level) can affect GCC generated warnings
#   as its higher optimization levels do more extensive analysis:
#   - https://mesonbuild.com/Builtin-options.html#details-for-buildtype
#   - https://mesonbuild.com/Builtin-options.html#details-for-warning_level
project('xpum', 'c', 'cpp',
  license : 'MIT',
  default_options : [
    'cpp_std=c++20',
    'buildtype=release',
    'warning_level=3',
    'werror=true',
    'b_lto=true',
    ]
)

# File system module
fs = import('fs')

# Read version from file
xpum_version = fs.read('VERSION').strip()

# Project information
project_description = 'Intel(R) XPU Manager and XPU System Management Interface'

# Get build configuration
buildtype = get_option('buildtype')
is_debug = buildtype == 'debug'

# Compiler setup
cpp = meson.get_compiler('cpp')

# Common compiler arguments
compile_args = []
# Common link arguments
link_args = []

# Parse version
ver_arr = xpum_version.split('.')
if ver_arr.length() != 3
  error('Invalid VERSION format: "' + xpum_version + '". Expected format: MAJOR.MINOR.PATCH')
endif
major = ver_arr[0]
minor = ver_arr[1]
patch = ver_arr[2]

# Add version definitions
compile_args += [
  '-DXPUM_VERSION_MAJOR=' + major,
  '-DXPUM_VERSION_MINOR=' + minor,
  '-DXPUM_VERSION_PATCH=' + patch,
]

# Add _DEBUG flag
if is_debug
  compile_args += ['-D_DEBUG']
endif


# Platform detection
host_system = host_machine.system()
is_windows = host_system == 'windows'
is_linux = host_system == 'linux'

if is_windows
  message('Detected Windows platform')
elif is_linux
  message('Detected Linux platform')
else
  error('Unsupported platform: ' + host_system)
endif

# Standard compile flags
if is_windows
  compile_args += [
    '/DUNICODE',
    '/D_UNICODE',
    '/GS',
    '/permissive-',
    '/Zc:__cplusplus',
    '/Zc:preprocessor',
    '/Zc:rvalueCast',
    '-DWIN32',
    '-D_WINDOWS',
  ]

  if get_option('shared_library')
    compile_args += ['-DLIBXPUM_EXPORTS']
  else
    compile_args += ['-DLIBXPUM_STATIC']
  endif

elif is_linux
  compile_args += [
    '-pedantic',
  ]
endif

# Handle CRT conflicts based on dependency vs application build type
if is_windows
  conan_deps_build_type = get_option('conan_deps_build_type')
  conan_deps_runtime = get_option('conan_deps_runtime')

  message('Conan dependencies built with: ' + conan_deps_build_type)
  message('Conan dependencies runtime: ' + conan_deps_runtime)
  deps_are_release = conan_deps_build_type == 'Release'
  app_is_debug = is_debug

  # Handle mixed runtime scenarios
  if deps_are_release and app_is_debug
    message('Mixed build: Release deps + Debug app')
    # Dependencies built with /MD, app with /MDd
    # Exclude the dynamic release CRT that deps pull in
    link_args += ['/NODEFAULTLIB:MSVCRT']
  elif not deps_are_release and not app_is_debug
    message('Mixed build: Debug deps + Release app')
    # Dependencies built with /MDd, app with /MD
    # Exclude the dynamic debug CRT that deps pull in
    link_args += ['/NODEFAULTLIB:MSVCRTD']
  else
    message('Consistent build: same debug level')
  endif
endif

# Compiler warnings
if is_windows
  compile_args += [
    # W4 is pretty exhaustive, could add more as needed. Automatically set by the `warning_level` option
    ]
elif is_linux
  # Note: the 'warning_level' option is set to 3 by default, which is equivalent to '-Wall -Wextra -pedantic'
  if cpp.get_id() == 'clang'
    compile_args += [
      '-Weverything',
      '-Wno-c++98-compat',
      '-Wno-c++98-compat-pedantic',
      '-Wno-c++98-c++11-c++14-compat-pedantic',
      '-Wno-c++20-compat',
      '-Wno-gnu-zero-variadic-macro-arguments',
      '-Wno-undefined-func-template',
      '-Wno-ctad-maybe-unsupported',
      '-Wno-global-constructors',
      '-Wno-exit-time-destructors',
      '-Wno-extra-semi',
      '-Wno-extra-semi-stmt',
      '-Wno-unused-local-typedef',
      '-Wno-undef',
      '-Wno-unknown-warning-option'
    ]
  elif cpp.get_id() == 'gcc'
    # use "release" buildtype (-O3 = better analysis) to see all possible warnings
    compile_args += [
      '-Wimplicit-fallthrough',
      '-Wno-deprecated-declarations',
      '-Wfloat-equal',
      '-Wshadow',
      '-Wcast-align',
      '-Wcast-qual',
      '-Wconversion',
    ]
  endif
endif

# Security/hardening flags
if is_windows
  compile_args += [
    '/guard:cf',
    '/sdl',
    '/analyze',
    '/Gy',
  ]
  link_args += [
    '/CETCOMPAT',
    '/DYNAMICBASE',
    '/NXCOMPAT',
  ]
elif is_linux
  compile_args += ['-U_FORTIFY_SOURCE']
  # _FORTIFY_SOURCE requires optimization (-O); skip it for debug builds (-O0)
  if not is_debug
    compile_args += ['-D_FORTIFY_SOURCE=3']
    if not cpp.version().version_compare('>=13')
      # GCC 12 LTO emits false-positive -Wstringop-overflow when inlining
      # third-party headers (e.g. fmt/core.h); suppress at link stage only.
      if cpp.has_link_argument('-Wno-error=stringop-overflow')
        add_project_link_arguments(['-Wno-error=stringop-overflow'], language: 'cpp')
      else
        warning('Linker does not support flag: -Wno-error=stringop-overflow')
      endif
    endif
  endif
  compile_args += [
    '-fstack-protector-strong',
    '-fstack-clash-protection',
    '-Wformat-security',
    '-D_GLIBCXX_ASSERTIONS',
    '-fcf-protection=full',
    '-fPIE',
  ]
  link_args += [
    '-Wl,-z,noexecstack',
    '-Wl,-z,relro',
    '-Wl,-z,now',
  ]

  # Disable LTO when sanitizers are enabled (they cause significant false positives)
  sanitizers = get_option('b_sanitize')
  if sanitizers != 'none'
    message('Sanitizers enabled (' + sanitizers + '), disabling LTO to avoid conflicts')
    if cpp.has_argument('-fno-lto')
      add_project_arguments('-fno-lto', language: ['c', 'cpp'])
    else
      warning('Compiler does not support flag: -fno-lto')
    endif
    if cpp.has_link_argument('-fno-lto')
      add_project_link_arguments('-fno-lto', language: ['c', 'cpp'])
    else
      warning('Linker does not support flag: -fno-lto')
    endif
  endif
endif

# Add platform-specific arguments
if is_windows
  compile_args += ['-DWIN32', '-D_WINDOWS']
  if get_option('shared_library')
    compile_args += ['-DLIBXPUM_EXPORTS']
  else
    compile_args += ['-DLIBXPUM_STATIC']
  endif
elif is_linux
  compile_args += ['-fPIC']
endif

# Target for running static checkers:
# - https://mesonbuild.com/Run-targets.html
# - https://github.com/mesonbuild/meson/issues/2383
run_target('lint', command: 'scripts/lint.sh')

# Target for API documentation
run_target('docs', command: 'scripts/doxygen.sh')

# System dependencies
thread_dep = dependency('threads')

# Dependencies managed by Conan
levelzero_dep = dependency('level-zero', required : true)
igsc_dep = dependency('igsc', required: false)
if not igsc_dep.found()
  # pkg-config files not found; reconstruct the full dependency graph so that
  # transitive symbols (METEE, udev) are not silently dropped.
  # Graph: igsc (static) → metee (static) + pthread + udev (Linux only).
  metee_dep = dependency('metee', required: false)
  if not metee_dep.found()
    metee_dep = declare_dependency(
      dependencies: [
        cpp.find_library('metee', required: true),
        thread_dep,
      ],
    )
  endif
  igsc_transitive = [metee_dep, thread_dep]
  if is_linux
    udev_dep = dependency('libudev', required: false)
    if not udev_dep.found()
      udev_dep = declare_dependency(
        dependencies: cpp.find_library('udev', required: true),
      )
    endif
    igsc_transitive += [udev_dep]
  elif is_windows
    # IGSC (static) → METEE → Win32 APIs required by both
    # igsc:  kernel32, user32, advapi32, setupapi, cfgmgr32
    # metee: kernel32, user32, advapi32, cfgmgr32
    foreach lib : ['kernel32', 'user32', 'advapi32', 'setupapi', 'cfgmgr32']
      igsc_transitive += [cpp.find_library(lib, required: true)]
    endforeach
  endif
  igsc_dep = declare_dependency(
    dependencies: [
      cpp.find_library('igsc', required: true, has_headers: ['igsc_lib.h']),
    ] + igsc_transitive,
  )
endif
# xpu-smi reads whether the GSC firmware allows an in-band firmware update through
# igsc_device_fw_update_status(), added in IGSC 1.4.0. The version is checked through the
# API rather than through pkg-config, as a pkg-config file written by hand may carry none.
if not cpp.has_header_symbol('igsc_lib.h', 'igsc_device_fw_update_status', dependencies: igsc_dep)
  error('IGSC 1.4.0 or newer is required: igsc_lib.h does not declare igsc_device_fw_update_status()')
endif
nlohmann_json_dep = dependency('nlohmann_json', required : true, include_type : 'system')
cli11_dep = dependency('CLI11', required : true, include_type : 'system')

# {fmt} — used by utility/compat/format.h on compilers that lack std::format
# (e.g. GCC 12 / Debian 12). Always pulled in via Conan; the compat header
# selects std::format vs. fmt::format at compile time via __cpp_lib_format.
fmt_dep = dependency('fmt', required : false, include_type : 'system')

# Additional Linux-specific dependencies
if is_linux
  hwloc_dep = dependency('hwloc', required : true)
  pciaccess_dep = dependency('pciaccess', required : true)
endif

# Windows-specific libraries
windows_deps = []
if is_windows
  windows_deps = [
    cpp.find_library('advapi32'),
    cpp.find_library('kernel32'),
    cpp.find_library('user32'),
    cpp.find_library('psapi'),
    cpp.find_library('setupapi'),
    # CM_* devnode queries (oal/win/kernel_driver.cpp, oal/win/i2c_interface.cpp).
    cpp.find_library('cfgmgr32'),
  ]
endif

# Global include directories
global_inc = include_directories('.')

# ---- Build provenance header ------------------------------------------------
# xpum_build_info.h records the git commit and the build configuration so
# `xpu-smi -v` can identify a unique build. Regenerated on every build
# (build_always_stale) because a commit id captured only at configure time goes
# stale the moment anyone commits; the generator leaves the file alone when
# nothing but the timestamp would change, so this does not cause a rebuild on
# every invocation.
build_info_cmd = [
  import('python').find_installation(),
  files('scripts/gen_build_info.py'),
  '--source-root', meson.project_source_root(),
  '--version', xpum_version,
  '--buildtype', buildtype,
  '--platform', host_machine.system() + '/' + host_machine.cpu_family(),
]

# Also generate it once at configure time: lint jobs and IDE indexers consume
# compile_commands.json straight after `meson setup`, before any build step has
# run, and would otherwise fail to find the header at all.
run_command(build_info_cmd + ['--output', meson.project_build_root() / 'xpum_build_info.h'], check: true)

build_info_h = custom_target(
  'xpum_build_info_h',
  output: 'xpum_build_info.h',
  command: build_info_cmd + ['--output', '@OUTPUT@'],
  build_always_stale: true,
  build_by_default: true,
)

# Consumers list this dependency to get the generated header built before they
# compile; global_inc already covers the build root where it lands.
build_info_dep = declare_dependency(sources: [build_info_h])

# Specify compile flags before any xpum targets are compiled
foreach arg : compile_args
  if cpp.has_argument(arg)
    add_project_arguments(arg, language : 'cpp')
  else
    warning('Compiler does not support flag: ' + arg)
  endif
endforeach

# Specify link flags
foreach arg : link_args
  if cpp.has_link_argument(arg)
    add_project_link_arguments(arg, language : 'cpp')
  else
    warning('Linker does not support flag: ' + arg)
  endif
endforeach

# meson's built-in default prefix is /usr/local; on Linux the FHS standard is
# /usr. If the user didn't pass -Dprefix=, apply the platform-appropriate
# default instead of the generic meson one. Windows keeps the meson default.
if is_linux and get_option('prefix') == '/usr/local'
  _install_prefix = '/usr'
else
  _install_prefix = get_option('prefix')
endif

# Install-path constant: used for resource/ files
if is_linux
  xpum_data_dir = _install_prefix / get_option('datadir') / 'xpum'
  add_project_arguments('-DXPUM_DATA_DIR="' + xpum_data_dir + '"', language : 'cpp')
endif

# Build subdirectories
subdir('utility')
subdir('oal')
subdir('hal')
subdir('ial')

if is_linux and get_option('with_tests')
  subdir('validation')
endif

# Copy resources to builddir for development builds
if is_linux
  run_command('cp', '-r',
    meson.project_source_root() / 'resources',
    meson.project_build_root(),
    check: false)
elif is_windows
  run_command('xcopy', 
    meson.project_source_root() / 'resources',
    meson.project_build_root() / 'resources',
    '/E', '/I', '/Y', '/Q',
    check: false)
endif

# Copy resources to build dir / ial / cli for development builds
if is_linux
  run_command('cp', '-r',
    meson.project_source_root() / 'resources',
    meson.project_build_root() / 'ial' / 'cli'/ 'resources',
    check: false)
elif is_windows
  run_command('xcopy', 
    meson.project_source_root() / 'resources',
    meson.project_build_root() / 'ial' / 'cli' / 'resources',
    '/E', '/I', '/Y', '/Q',
    check: false)
endif

# Copy test scripts to build dir / ial / cli 
if is_linux
  run_command('cp', '-r',
    meson.project_source_root() / 'scripts' / 'test_LinuxXpum.sh',
    meson.project_build_root() / 'ial' / 'cli' ,
    check: false)
elif is_windows
  run_command('xcopy', 
    meson.project_source_root() / 'scripts' / 'test_WinXpum.ps1',
    meson.project_build_root() / 'ial' / 'cli' ,
    '/E', '/I', '/Y', '/Q',
    check: false)
endif

# Install resources under the FHS data directory.
# Results in: /usr/share/xpum/resources/ (Linux default), or <prefix>/share/xpum/resources/
install_subdir('resources',
  install_dir: _install_prefix / get_option('datadir') / 'xpum',
  strip_directory: false)


# Summary
summary_info = {
  'Build type' : buildtype,
  'Platform' : host_system,
  'C++ standard' : get_option('cpp_std'),
  'Level Zero' : levelzero_dep.found() ? 'found' : 'not found',
  'IGSC' : igsc_dep.found() ? 'found' : 'not found',
  'nlohmann_json' : nlohmann_json_dep.found() ? 'found' : 'not found',
}

if is_linux
  summary_info += {'PCIAccess' : pciaccess_dep.found() ? 'found' : 'not found'}
  summary_info += {'hwloc' : hwloc_dep.found() ? 'found' : 'not found'}
endif
