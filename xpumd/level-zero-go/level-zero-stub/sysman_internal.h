/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef SYSMAN_INTERNAL_H
#define SYSMAN_INTERNAL_H

// Helpers shared by the stub sources. Kept out of sysman_state.h, which cgo and
// the generator also read.

#include <cyaml/cyaml.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define LOG_ERROR(fmt, ...) fprintf(stderr, "stub: ERROR: " fmt "\n", ##__VA_ARGS__)
// Like perror() but consistent with LOG_ERROR
#define LOG_ERRNO(fmt, ...) fprintf(stderr, "stub: ERROR: " fmt ": %s\n", ##__VA_ARGS__, strerror(errno))
#define LOG_INFO(fmt, ...) fprintf(stderr, "stub: INFO: " fmt "\n", ##__VA_ARGS__)

// The cyaml configuration for loading and saving YAML.
extern const cyaml_config_t g_sysman_cyaml_cfg;

#endif // SYSMAN_INTERNAL_H
