/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "eu_stall.h"

// Windows has no xe EU stall stream to refuse.
void refuseEuStallStreams() noexcept {}
