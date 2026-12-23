// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
//
// In-process VideoToolbox bridge for RedNavi VCN 4.0 hardware video decode.
// Installed inside non-WindowServer processes (browsers, media tools) when the
// shared rn_vk device has an active VK_QUEUE_VIDEO_DECODE_BIT_KHR queue.
// Rebinds public <VideoToolbox/VideoToolbox.h> GOT slots so browsers get VCN
// hardware decode over the already-open RADV VkDevice with zero extra VMIDs.
#ifndef REDNAVI_RN_VT_BRIDGE_H
#define REDNAVI_RN_VT_BRIDGE_H

#include "rn_vk.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef rn_vk *(*rn_vt_vk_opener_fn)(void);

// Convert Vulkan VkVideoCodecOperationFlagsKHR decode bits into RN_VDEC_MASK_* bits.
uint32_t rn_vt_codec_mask_from_vk_ops(uint32_t video_codec_ops);

// Arm the VideoToolbox bridge from lightweight physical-device probe metadata without
// opening a VkDevice yet. Capability queries answer from video_codec_ops and session
// creation opens the shared VkDevice lazily on demand via opener().
// Safe to call multiple times (idempotent); returns 1 if armed/active, 0 otherwise.
int rn_vt_bridge_install_lazy(uint32_t video_codec_ops, const char *device_name, rn_vt_vk_opener_fn opener);

// Offer the card's H.264 and HEVC encoder to the VideoToolbox clients of this process (VTCompressionSession), without the decode bridge. Nothing is opened until a session is created.
void rn_vt_encoder_install(void);

// Install the VideoToolbox bridge backed by the shared rn_vk device.
// Safe to call multiple times (idempotent). No-op in WindowServer, when
// RN_VIDEO_DISABLE=1 or RN_VT_BRIDGE_DISABLE=1, or when VCN decode is absent.
// Returns 1 if hardware VideoToolbox bridging is active, 0 otherwise.
int rn_vt_bridge_install(rn_vk *vk);

// Returns non-zero if the VideoToolbox bridge is installed and active.
int rn_vt_bridge_active(void);

// For the VideoToolbox decoder plug-in (RedNaviVideo/rn_vt_decoder.m): the bridge's sessions without the GOT hooks. rn_vt_direct_enable arms it with an opener and a codec
// mask (RN_VDEC_MASK_*); a session created here calls cb for each frame, with the refcon given to rn_vt_direct_decode.
#ifdef __OBJC__
#import <VideoToolbox/VideoToolbox.h>
int rn_vt_direct_enable(rn_vt_vk_opener_fn opener, uint32_t codec_mask);
OSStatus rn_vt_direct_create(CMVideoFormatDescriptionRef fmt, CFDictionaryRef destinationAttributes, const VTDecompressionOutputCallbackRecord *cb,
                             VTDecompressionSessionRef *out);
OSStatus rn_vt_direct_decode(VTDecompressionSessionRef session, CMSampleBufferRef sample, VTDecodeFrameFlags flags, void *refcon, VTDecodeInfoFlags *infoOut);
OSStatus rn_vt_direct_finish(VTDecompressionSessionRef session);
OSStatus rn_vt_direct_wait(VTDecompressionSessionRef session);
void rn_vt_direct_invalidate(VTDecompressionSessionRef session);
#endif

#ifdef __cplusplus
}
#endif

#endif
