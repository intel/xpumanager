/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * The xe observation uAPI (include/uapi/drm/xe_drm.h) that refuseEuStallStreams() matches. It is
 * spelled out because distribution headers older than the observation interface lack it.
 */

#pragma once

#include <linux/ioctl.h>
#include <cstdint>

namespace eu_stall_detail {

/// struct drm_xe_observation_param
struct ObservationParam
{
	std::uint64_t extensions{0};
	std::uint64_t observationType{0};
	std::uint64_t observationOp{0};
	std::uint64_t param{0};
};

inline constexpr std::uint64_t OBSERVATION_TYPE_EU_STALL = 1;  ///< DRM_XE_OBSERVATION_TYPE_EU_STALL
inline constexpr std::uint64_t OBSERVATION_OP_STREAM_OPEN = 0; ///< DRM_XE_OBSERVATION_OP_STREAM_OPEN
/// DRM_IOCTL_XE_OBSERVATION: DRM_IOW(DRM_COMMAND_BASE + DRM_XE_OBSERVATION, ...)
inline constexpr auto IOCTL_XE_OBSERVATION = static_cast<unsigned long>(_IOW('d', 0x40 + 0x0b, ObservationParam));
static_assert(IOCTL_XE_OBSERVATION == 0x4020644bUL, "drm_xe_observation_param layout");

/**
 * @brief Whether an ioctl opens an xe EU stall stream.
 *
 * @param[in] request The ioctl request.
 * @param[in] param   Its argument; read only when @p request is IOCTL_XE_OBSERVATION.
 *
 * @retval true  DRM_IOCTL_XE_OBSERVATION opening a DRM_XE_OBSERVATION_TYPE_EU_STALL stream.
 * @retval false Any other ioctl, including an OA stream open.
 */
[[nodiscard]] constexpr bool opensEuStallStream(unsigned long request, const ObservationParam *param) noexcept
{
	return request == IOCTL_XE_OBSERVATION && param != nullptr && param->observationType == OBSERVATION_TYPE_EU_STALL &&
		   param->observationOp == OBSERVATION_OP_STREAM_OPEN;
}

} // namespace eu_stall_detail
