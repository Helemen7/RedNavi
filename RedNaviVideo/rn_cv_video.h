// SPDX-License-Identifier: BSD-3-Clause
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
#ifndef RN_CV_VIDEO_H
#define RN_CV_VIDEO_H
#include "rn_vk_video.h"
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <errno.h>
#include <unistd.h>

static inline void rn_cv_video_retain(void *owner) { CVPixelBufferRetain((CVPixelBufferRef)owner); }
static inline void rn_cv_video_release(void *owner) { CVPixelBufferRelease((CVPixelBufferRef)owner); }
static inline void rn_cv_io_retain(void *owner) { CFRetain((CFTypeRef)owner); }
static inline void rn_cv_io_release(void *owner) { CFRelease((CFTypeRef)owner); }

// Rows of bottom padding that leave room for the page-rounded import of the
// chroma tail. Only a hint: transfer checks the real surface bounds.
static inline int rn_cv_video_padding_rows(uint32_t w, uint32_t depth) {
    size_t pitch = (size_t)w * (depth == 10 ? 2 : 1);
    size_t page = (size_t)getpagesize();
    return pitch ? (int)(2 * (page / pitch + (page % pitch != 0))) : 0;
}

// Download a decoded picture into a CVPixelBuffer. When backed by an IOSurface,
// retain the IOSurfaceRef (not the CVPixelBufferRef) as the host-import owner so
// CVPixelBufferPool can immediately recycle the wrapper while keeping the surface
// virtual mapping alive for persistent host-import caching.
static inline int rn_cv_transfer_picture(rn_vk_video_picture_t *picture, CVPixelBufferRef pb,
                                         uint32_t width, uint32_t height, uint32_t depth) {
    if (!pb || (depth != 8 && depth != 10) || CVPixelBufferGetPlaneCount(pb) != 2 ||
        CVPixelBufferGetWidth(pb) != width || CVPixelBufferGetHeight(pb) != height ||
        CVPixelBufferGetWidthOfPlane(pb, 0) < width || CVPixelBufferGetHeightOfPlane(pb, 0) < height ||
        CVPixelBufferGetWidthOfPlane(pb, 1) < (width / 2u + width % 2u) ||
        CVPixelBufferGetHeightOfPlane(pb, 1) < (height / 2u + height % 2u))
        return -EINVAL;
    OSType format = CVPixelBufferGetPixelFormatType(pb);
    if (depth == 8 ? (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) :
                     (format != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr10BiPlanarFullRange))
        return -EINVAL;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return -EIO;
    rn_vk_video_frame_out_t out = {
        .width = width, .height = height, .bit_depth = depth,
        .y_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0),
        .y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
        .uv_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 1),
        .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
    };
    IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
    rn_vk_video_vram_share_t share = {
        .surface_id = io ? (uint32_t)IOSurfaceGetID(io) : 0u,
        .fourcc = (uint32_t)format,
        .force_host_copy = false,
    };
    int rc = rn_vk_video_transfer_picture_vram(
        picture, &out,
        io ? IOSurfaceGetBaseAddress(io) : NULL,
        io ? IOSurfaceGetAllocSize(io) : 0,
        io ? (void *)io : (void *)pb,
        io ? rn_cv_io_retain : rn_cv_video_retain,
        io ? rn_cv_io_release : rn_cv_video_release,
        io ? &share : NULL);
    CVReturn unlock = CVPixelBufferUnlockBaseAddress(pb, 0);
    if (rc == 0 && unlock == kCVReturnSuccess && io && share.twin_written) {
        uint32_t post_seed = IOSurfaceGetSeed(io);
        (void)rn_vk_video_publish_vram_twin(picture, &share, post_seed);
    }
    return rc ? rc : (unlock == kCVReturnSuccess ? 0 : -EIO);
}
#endif
