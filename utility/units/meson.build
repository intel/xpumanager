# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT

# Units constants (header-only)

units_inc = include_directories('.')

units_dep = declare_dependency(
    include_directories: [units_inc],
)

# Unit tests (optional - enable with -Dwith_tests=true)
if get_option('with_tests')
    doctest_dep = dependency('doctest', required: true)

    units_test = executable(
        'units_test',
        'test/units_test.cpp',
        dependencies: [doctest_dep, units_dep],
        link_args: is_linux ? ['-pie'] : [],
        build_by_default: true,
    )

    test('units_tests', units_test)
endif
