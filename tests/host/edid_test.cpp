// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/edid.cpp. Run with `make test`.
#include "../../RedNavi/edid.h"
#include <initializer_list>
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

static void seal(uint8_t *block) {                                        // the checksum of a block
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = static_cast<uint8_t>(sum + block[i]);
    block[127] = static_cast<uint8_t>(-sum);
}

// The checksum of a DisplayID section (bytes 1 to 4 + its length, then the checksum byte), as Linux validate_displayid checks it, then that of the block.
static void sealDisplayId(uint8_t *x) {
    const unsigned end = 5u + x[2];
    uint8_t sum = 0;
    for (unsigned i = 1; i < end; i++) sum = static_cast<uint8_t>(sum + x[i]);
    x[end] = static_cast<uint8_t>(-sum);
    seal(x);
}

static void put16(uint8_t *d, unsigned v) { d[0] = static_cast<uint8_t>(v); d[1] = static_cast<uint8_t>(v >> 8); }

// A DisplayID detailed timing, every field stored less one. The clock is in the unit of the data block.
static void putDisplayIdTiming(uint8_t *d, uint32_t clock, unsigned ha, unsigned hb, unsigned hfp, unsigned hs, unsigned va, unsigned vb, unsigned vfp, unsigned vs) {
    clock--;
    d[0] = static_cast<uint8_t>(clock); d[1] = static_cast<uint8_t>(clock >> 8); d[2] = static_cast<uint8_t>(clock >> 16); d[3] = 0;
    put16(d + 4, ha - 1); put16(d + 6, hb - 1); put16(d + 8, (hfp - 1) | 0x8000); put16(d + 10, hs - 1);
    put16(d + 12, va - 1); put16(d + 14, vb - 1); put16(d + 16, vfp - 1); put16(d + 18, vs - 1);
}

// A third block with DisplayID data, as monitors with modes too fast for an 18-byte descriptor have it.
static void testDisplayId() {
    uint8_t e[384] = {};
    memcpy(e, kEdid, 256);
    e[126] = 2;
    seal(e);
    uint8_t *x = e + 256;
    x[0] = 0x70; x[1] = 0x20; x[2] = 121;
    uint8_t *b = x + 5;
    b[0] = 0x7E; b[1] = 0; b[2] = 2;                                      // a block of another kind first
    b += 5;
    b[0] = 0x22; b[1] = 0; b[2] = 40;                                     // type VII, kHz
    putDisplayIdTiming(b + 3, 543500, 3440, 160, 48, 32, 1440, 69, 3, 10);
    putDisplayIdTiming(b + 23, 1086500, 3440, 160, 48, 32, 1440, 133, 3, 10);
    b += 43;
    b[0] = 0x03; b[1] = 0; b[2] = 20;                                     // type I, 10 kHz
    putDisplayIdTiming(b + 3, 49775, 2560, 160, 48, 32, 1440, 85, 3, 5);
    sealDisplayId(x);
    rn_edid_info info;
    CHECK(rn_edid_parse(e, sizeof(e), &info) == 0);
    const rn_mode *m = find(info, 3440, 1440, 100);
    CHECK(m && m->pclk_khz == 543500 && m->htotal == 3600 && m->vtotal == 1509);
    CHECK(m && m->hfp == 48 && m->hsync == 32 && m->hbp == 80 && m->vfp == 3 && m->vsync == 10 && m->vbp == 56);
    CHECK(m && m->hsync_pos == 1 && m->vsync_pos == 0 && !m->preferred);
    CHECK(find(info, 3440, 1440, 192));
    CHECK(find(info, 2560, 1440, 120) && find(info, 2560, 1440, 120)->pclk_khz == 497750);
    CHECK(info.modes[0].preferred && info.modes[0].hactive == 1920);
    CHECK(rn_edid_parse(e, 256, &info) == 0 && !find(info, 3440, 1440, 100));   // the third block not read
    b[2] = 200;                                                           // a data block that runs past the section
    sealDisplayId(x);
    CHECK(rn_edid_parse(e, sizeof(e), &info) == 0 && find(info, 3440, 1440, 100) && !find(info, 2560, 1440, 120));
    x[2] = 250;
    seal(x);
    CHECK(rn_edid_parse(e, sizeof(e), &info) == 0 && !find(info, 3440, 1440, 100));
}

static void testSize() {
    rn_edid_info info;
    uint8_t e[256];
    CHECK(rn_edid_parse(kEdid, 256, &info) == 0 && info.width_mm == 527 && info.height_mm == 296);
    memcpy(e, kEdid, 256);
    e[54 + 12] = 16; e[54 + 13] = 9; e[54 + 14] = 0;                      // an aspect ratio in the timing
    seal(e);
    CHECK(rn_edid_parse(e, 256, &info) == 0 && info.width_mm == 530 && info.height_mm == 290);
    e[22] = 0;
    seal(e);
    CHECK(rn_edid_parse(e, 256, &info) == 0 && !info.width_mm && !info.height_mm);
    unsigned w = 1, h = 1;
    rn_picture_mm(1920, 1080, 344, 193, &w, &h);
    CHECK(w == 343 && h == 193);
    rn_picture_mm(640, 480, 344, 193, &w, &h);                            // 257 x 193 in Intel's driver
    CHECK(w == 257 && h == 193);
    rn_picture_mm(1920, 1080, 797, 334, &w, &h);
    CHECK(w == 594 && h == 334);
    rn_picture_mm(1920, 1080, 0, 0, &w, &h);
    CHECK(!w && !h);
}

static void testLinkCarries() {
    rn_mode m = {};
    m.pclk_khz = 497800;                                                  // 2560x1440@120
    CHECK(rn_dp_link_carries(&m, 0x14, 4) && !rn_dp_link_carries(&m, 0x14, 2) && !rn_dp_link_carries(&m, 0x0A, 4));
    m.pclk_khz = 698000;
    CHECK(rn_dp_link_carries(&m, 0x14, 4));
    m.pclk_khz = 799000;                                                  // 3440x1440@144
    CHECK(!rn_dp_link_carries(&m, 0x14, 4) && rn_dp_link_carries(&m, 0x1E, 4));
    m.pclk_khz = 1320000;                                                 // @240: compression only
    CHECK(!rn_dp_link_carries(&m, 0x1E, 4));
}

// The TMDS limit in the vendor blocks of a CTA extension. Synthetic data: no monitor's own.
static void testTmdsLimit() {
    const auto limit = [](std::initializer_list<uint8_t> blocks, uint8_t end = 0) {
        uint8_t e[256] = {}; static rn_edid_info info;
        for (int i = 1; i < 7; i++) e[i] = 0xff;
        e[18] = 1; e[19] = 3; e[126] = 1; e[128] = 2; e[129] = 3;
        size_t n = 4; for (uint8_t b : blocks) e[128 + n++] = b;
        e[130] = end ? end : static_cast<uint8_t>(n);
        for (int b = 0; b < 2; b++) { unsigned sum = 0; for (int i = 0; i < 127; i++) sum += e[b * 128 + i]; e[b * 128 + 127] = static_cast<uint8_t>(0u - sum); }
        rn_edid_parse(e, sizeof(e), &info);
        return info.max_tmds_mhz * 1000;
    };
    CHECK(limit({}) == 0);
    CHECK(limit({0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x2d}) == 225000);                                        // HDMI 1.x: byte 7
    CHECK(limit({0x66, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00}) == 0);                                                   // too short to name one
    CHECK(limit({0x67, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x00}) == 600000);                                        // the HDMI Forum's: byte 5
    CHECK(limit({0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x44, 0x65, 0xd8, 0x5d, 0xc4, 0x01, 0x78}) == 600000);    // both: the higher one
    CHECK(limit({0x67, 0x01, 0x02, 0x03, 0x10, 0x00, 0x00, 0x2d}) == 0 && limit({0x47, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x2d}) == 0);      // another vendor, another kind of block
}

int main() {
    testTmdsLimit();
    testParse();
    testDisplayId();
    testSize();
    testLinkCarries();
    testBad();
    testCvt();
    testLinkRate();
    printf(failures ? "%d FAILED\n" : "all edid tests passed\n", failures);
    return failures ? 1 : 0;
}
