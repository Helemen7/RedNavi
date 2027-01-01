// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// A Vulkan device of its own for the VCN encoder: one graphics queue (upload and colour conversion) and one encode queue.
#ifndef REDNAVI_RN_VK_VENC_DEVICE_H
#define REDNAVI_RN_VK_VENC_DEVICE_H

#include "rn_vk_video_encode.h"

// vk_dir is the folder of libvulkan_radeon.dylib. NULL when the card or the driver has no encoder here; caps->status_reason then says why. Nothing is submitted to the card.
rn_vk_venc_ctx_t *rn_vk_venc_open_own(const char *vk_dir, rn_vk_venc_caps_t *caps);

#endif
