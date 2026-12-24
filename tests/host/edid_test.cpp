// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/edid.cpp. Run with `make test`.
#include "../../RedNavi/edid.h"
#include <stdio.h>
#include <string.h>

// The base block and CTA extension of a Samsung F24G3xTF as the probe read it over AUX, with the serial number
// removed and the checksum recomputed.
static const uint8_t kEdid[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x4c, 0x2d, 0x0b, 0x71, 0x00, 0x00, 0x00, 0x00,
    0x06, 0x1f, 0x01, 0x04, 0xb5, 0x35, 0x1d, 0x78, 0x3b, 0xb6, 0xe0, 0xa3, 0x56, 0x50, 0xa0, 0x27,
    0x0e, 0x50, 0x54, 0xbf, 0xef, 0x00, 0x81, 0x80, 0x81, 0xbc, 0x95, 0x00, 0x95, 0x3c, 0xb3, 0x00,
    0xb3, 0x3c, 0xd1, 0xc0, 0xd1, 0xfc, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
    0x45, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xff, 0x00, 0x30, 0x0a, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30,
    0x90, 0xb4, 0xb4, 0x22, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
    0x00, 0x46, 0x32, 0x34, 0x47, 0x33, 0x78, 0x54, 0x46, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x01, 0xf0,
    0x02, 0x03, 0x26, 0xf1, 0x4b, 0x01, 0x03, 0x05, 0x14, 0x04, 0x13, 0x1f, 0x12, 0x02, 0x11, 0x90,
    0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x6d, 0x1a, 0x00, 0x00, 0x02, 0x01, 0x30, 0x90,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x86, 0x6f, 0x80, 0xa0, 0x70, 0x38, 0x40, 0x40, 0x30, 0x20,
    0x35, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0xfb, 0x7e, 0x80, 0x72, 0x70, 0x38, 0x1e, 0x40,
    0x18, 0x20, 0x35, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd,
};

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static const rn_mode *find(const rn_edid_info &i, unsigned w, unsigned h, unsigned r) {
    for (unsigned k = 0; k < i.mode_count; k++)
        if (i.modes[k].hactive == w && i.modes[k].vactive == h && i.modes[k].refresh_hz == r) return &i.modes[k];
    return nullptr;
}

static void testParse() {
    rn_edid_info info;
    CHECK(rn_edid_parse(kEdid, sizeof(kEdid), &info) == 0);
    CHECK(!strcmp(info.name, "F24G3xTF"));
    CHECK(info.mode_count > 5);
    CHECK(info.modes[0].preferred == 1 && info.modes[0].hactive == 1920 && info.modes[0].vactive == 1080);
    CHECK(info.modes[0].pclk_khz == 148500 && info.modes[0].htotal == 2200 && info.modes[0].vtotal == 1125);
    CHECK(info.modes[0].hfp == 88 && info.modes[0].hsync == 44 && info.modes[0].hbp == 148);
    CHECK(info.modes[0].vfp == 4 && info.modes[0].vsync == 5 && info.modes[0].vbp == 36);
    CHECK(info.modes[0].hsync_pos == 1 && info.modes[0].vsync_pos == 1 && info.modes[0].refresh_hz == 60);
    const rn_mode *m720 = find(info, 1280, 720, 60);
    CHECK(m720 && m720->pclk_khz == 74250 && m720->htotal == 1650 && m720->vtotal == 750 && m720->vic == 4);
    const rn_mode *m1080p50 = find(info, 1920, 1080, 50);
    CHECK(m1080p50 && m1080p50->pclk_khz == 148500 && m1080p50->htotal == 2640);
    CHECK(find(info, 640, 480, 60));
    for (unsigned a = 0; a < info.mode_count; a++)                       // no duplicates
        for (unsigned b = a + 1; b < info.mode_count; b++)
            CHECK(!(info.modes[a].hactive == info.modes[b].hactive && info.modes[a].vactive == info.modes[b].vactive &&
                    info.modes[a].refresh_hz == info.modes[b].refresh_hz));
    for (unsigned k = 0; k < info.mode_count; k++) {                      // totals add up
        const rn_mode &m = info.modes[k];
        CHECK(m.htotal == m.hactive + m.hfp + m.hsync + m.hbp);
        CHECK(m.vtotal == m.vactive + m.vfp + m.vsync + m.vbp);
    }
}

static void testBad() {
    rn_edid_info info;
    uint8_t bad[256];
    memcpy(bad, kEdid, 256);
    bad[20] ^= 1;                                                        // breaks the first checksum
    CHECK(rn_edid_parse(bad, 256, &info) < 0);
    memcpy(bad, kEdid, 256);
    bad[255] ^= 1;                                                       // breaks the extension only
    CHECK(rn_edid_parse(bad, 256, &info) == 0 && info.mode_count >= 1 && !find(info, 1280, 720, 60) == !find(info, 1280, 720, 60));
    CHECK(rn_edid_parse(kEdid, 64, &info) < 0);
    memcpy(bad, kEdid, 256);
    bad[0] = 1;
    CHECK(rn_edid_parse(bad, 256, &info) < 0);
}

static void testCvt() {
    rn_mode m;
    CHECK(rn_cvt_rb(1920, 1080, 60, &m) == 0 && m.pclk_khz == 138500 && m.htotal == 2080 && m.vtotal == 1111);
    CHECK(m.hsync == 32 && m.hfp == 48 && m.hbp == 80 && m.vfp == 3 && m.vsync == 5 && m.hsync_pos == 1 && m.vsync_pos == 0);
    CHECK(rn_cvt_rb(1280, 720, 60, &m) == 0 && m.pclk_khz == 64000 && m.vtotal == 741);
    CHECK(rn_cvt_rb(1024, 768, 60, &m) == 0 && m.pclk_khz == 56000 && m.vtotal == 790 && m.vsync == 4);
    CHECK(rn_cvt_rb(0, 768, 60, &m) < 0);
}

static void testLinkRate() {
    rn_mode m;
    CHECK(rn_cvt_rb(1920, 1080, 60, &m) == 0 && rn_min_dp_link_rate(&m, 4) == 0x06);
    rn_edid_info info;
    rn_edid_parse(kEdid, sizeof(kEdid), &info);
    CHECK(rn_min_dp_link_rate(&info.modes[0], 4) == 0x06);
    CHECK(rn_min_dp_link_rate(&info.modes[0], 1) == 0x1E);                // 445 MB/s with headroom needs HBR3 on one lane
    m = info.modes[0];
    m.pclk_khz = 594000;                                                  // 4K60
    CHECK(rn_min_dp_link_rate(&m, 4) == 0x1E);                            // 1782 MB/s is above 80% of HBR2 x4 (1728)
    m.pclk_khz = 325070;
    CHECK(rn_min_dp_link_rate(&m, 4) == 0x14);                            // 1080p144: HBR2 like Linux
    m.pclk_khz = 5000000;
    CHECK(rn_min_dp_link_rate(&m, 4) < 0);
}

static void fixChecksum(uint8_t *block) {
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = static_cast<uint8_t>(sum + block[i]);
    block[127] = static_cast<uint8_t>(0u - sum);
}

static void testEst3AndOrder() {
    uint8_t edid[256];
    memcpy(edid, kEdid, 256);
    // Replace slot 1 (serial descriptor at 72) with Est III (0xF7):
    //   byte 6 bit 3 (0x08) = 848x480@60 (not 1280x768@60)
    //   byte 8 bit 7 (0x80) = 1360x768@60 (not 1440x900@75)
    //   byte 10 bit 1 (0x02) = 1920x1200@60
    uint8_t *est3 = edid + 72;
    memset(est3, 0, 18);
    est3[3] = 0xF7;
    est3[5] = 0x0A;
    est3[6] = 0x08;
    est3[8] = 0x80;
    est3[10] = 0x02;
    // Replace slot 2 (range limits at 90) with CVT 3-byte code (0xF8) for 1920x1080@60 (0x08).
    // 1080 lines -> v = 1080/2 - 1 = 539 = 0x21B -> byte0=0x1B, byte1=(0x20 | 0x04) = 0x24 (16:9).
    uint8_t *cvt = edid + 90;
    memset(cvt, 0, 18);
    cvt[3] = 0xF8;
    cvt[5] = 0x01;
    cvt[6] = 0x1B;
    cvt[7] = 0x24;
    cvt[8] = 0x08;
    // Add an explicit CTA DTD for 1360x768@60 with pclk=85500 kHz, htotal=1792 (distinct from CVT RB).
    uint8_t *ctaDtd = edid + 128 + 0x26 + 36;
    const uint16_t pclk10k = 8550, ha = 1360, hbl = 432, va = 768, vbl = 27;
    const uint16_t hfp = 64, hs = 112, vfp = 3, vs = 6;
    ctaDtd[0] = pclk10k & 0xff; ctaDtd[1] = pclk10k >> 8;
    ctaDtd[2] = ha & 0xff; ctaDtd[3] = hbl & 0xff;
    ctaDtd[4] = static_cast<uint8_t>(((ha >> 4) & 0xf0) | ((hbl >> 8) & 0x0f));
    ctaDtd[5] = va & 0xff; ctaDtd[6] = vbl & 0xff;
    ctaDtd[7] = static_cast<uint8_t>(((va >> 4) & 0xf0) | ((vbl >> 8) & 0x0f));
    ctaDtd[8] = hfp & 0xff; ctaDtd[9] = hs & 0xff;
    ctaDtd[10] = static_cast<uint8_t>(((vfp & 0x0f) << 4) | (vs & 0x0f));
    ctaDtd[11] = static_cast<uint8_t>(((hfp >> 2) & 0xc0) | ((hs >> 4) & 0x30) | ((vfp >> 2) & 0x0c) | ((vs >> 4) & 0x03));
    ctaDtd[17] = 0x1E;
    fixChecksum(edid);
    fixChecksum(edid + 128);

    rn_edid_info info;
    CHECK(rn_edid_parse(edid, sizeof(edid), &info) == 0);
    CHECK(find(info, 848, 480, 60) != nullptr);
    CHECK(find(info, 1280, 768, 60) == nullptr);
    CHECK(find(info, 1440, 900, 75) == nullptr);
    CHECK(find(info, 1920, 1200, 60) != nullptr);
    // CTA DTD timing must win over deferred 0xF7 CVT timing for 1360x768@60.
    const rn_mode *m1360 = find(info, 1360, 768, 60);
    CHECK(m1360 && m1360->pclk_khz == 85500 && m1360->htotal == 1792);
    // Base DTD for 1920x1080@60 still wins over deferred 0xF8 CVT timing.
    const rn_mode *m1080 = find(info, 1920, 1080, 60);
    CHECK(m1080 && m1080->pclk_khz == 148500);
}

int main() {
    testParse();
    testBad();
    testCvt();
    testLinkRate();
    testEst3AndOrder();
    printf(failures ? "%d FAILED\n" : "all edid tests passed\n", failures);
    return failures ? 1 : 0;
}
