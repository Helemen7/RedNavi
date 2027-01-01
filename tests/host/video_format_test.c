// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// The chroma format and bit depth rn_vk_video_parse_extradata reads from avcC and hvcC records, and which of them the decoder accepts. The records are the first
// bytes of what FFmpeg wrote for the same test picture (testsrc2, 1280x720) encoded by libx264 and libx265 in each format.
#include "rn_vk_video.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const char *name;
    rn_vk_video_codec_t codec;
    const char *hex;
    uint8_t chroma, bits;
    bool ok;
} rn_case;

static const rn_case kCases[] = {
    {"H.264 baseline", RN_VDEC_H264, "0142c01fffe100196742c01fd9005005bb0110000003001000000303c0f183248001000568cb83cb20", 1, 8, true},
    {"H.264 High", RN_VDEC_H264, "0164001fffe1001a6764001facd9405005bb0110000003001000000303c0f183196001000668ebe3cb22c0fdf8f800", 1, 8, true},
    {"H.264 High 10", RN_VDEC_H264, "016e001fffe1001a676e001fa6cd9405005bb0110000030001000003003c0f18319601000668ebe3cb22c0fdfafa00", 1, 10, false},
    {"H.264 4:2:2", RN_VDEC_H264, "017a001fffe1001a677a001fbcd9405005bb0110000003001000000303c0f183196001000668ebe3cb22c0fef8f800", 2, 8, false},
    {"H.264 4:4:4", RN_VDEC_H264, "01f4001fffe1001a67f4001f919b280a00b76022000003000200000300781e30632c01000668ebe3c44844fff8f800", 3, 8, false},
    {"H.264 High with a cut SPS", RN_VDEC_H264, "0164001fffe100046764001f01000668ebe3cb22c0", 0, 0, true},
    {"HEVC Main", RN_VDEC_HEVC, "0101600000009000000000005df000fcfdf8f800000f00", 1, 8, true},
    {"HEVC Main 10", RN_VDEC_HEVC, "0102200000009000000000005df000fcfdfafa00000f00", 1, 10, true},
    {"HEVC 12 bits", RN_VDEC_HEVC, "0104080000009000000000005df000fcfdfcfc00000f00", 1, 12, false},
    {"HEVC 4:2:2", RN_VDEC_HEVC, "0104080000009d08000000005df000fcfef8f800000f00", 2, 8, false},
    {"HEVC 4:4:4", RN_VDEC_HEVC, "0104080000009e08000000005df000fcfff8f800000f00", 3, 8, false},
};

int main(void) {
    int bad = 0;
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
        const rn_case *c = &kCases[i];
        uint8_t b[128];
        size_t n = 0;
        for (const char *h = c->hex; *h; h += 2) {
            unsigned v = 0;
            sscanf(h, "%2x", &v);
            b[n++] = (uint8_t)v;
        }
        rn_vk_video_extradata_info_t info;
        memset(&info, 0xff, sizeof(info));
        const int rc = rn_vk_video_parse_extradata(c->codec, b, n, NULL, 0, &info);
        const bool ok = rc == 0 && rn_vk_video_format_decodable(c->codec, &info);
        if (rc || info.chroma_format_idc != c->chroma || info.bit_depth_luma != c->bits || info.bit_depth_chroma != c->bits || ok != c->ok) {
            printf("FAIL %s: rc %d, chroma %u, %u/%u bits, accepted %d\n", c->name, rc, info.chroma_format_idc, info.bit_depth_luma, info.bit_depth_chroma, ok);
            bad++;
        }
    }
    printf("video_format_test: %d of %zu failed\n", bad, sizeof(kCases) / sizeof(kCases[0]));
    return bad != 0;
}
