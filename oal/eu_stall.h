/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#pragma once

/**
 * @brief Makes every xe EU stall stream this process opens from now on fail with EACCES.
 *
 * At its first zetMetricGroupGet, the Level Zero metrics library opens, enables and disables an
 * EU stall stream on every device, only to check that IP sampling works. xpu-smi never samples
 * IPs, so it refuses the open: a workaround for prerelease firmware and drivers. The library
 * then leaves out its IP sampling group, and still lists the OA groups the EU active, stall and
 * idle metrics come from. Runtimes that skip the probe open no EU stall stream while
 * enumerating, so for them the refusal never fires.
 *
 * Call before the first zetMetricGroupGet. Thread-safe. Windows has no xe EU stall stream, so
 * there it does nothing.
 */
void refuseEuStallStreams() noexcept;
