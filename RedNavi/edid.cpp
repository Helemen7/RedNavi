// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#include "edid.h"

#include <string.h>

namespace {

// Common progressive CTA-861 video formats (VIC, active size, pixel clock, horizontal and vertical timing).
struct Vic {
    uint8_t vic;
    uint32_t pclk_khz;
    uint16_t ha, hfp, hs, hbp, va, vfp, vs, vbp;
    uint8_t hpos, vpos;
};

const Vic kVics[] = {
    {1, 25200, 640, 16, 96, 48, 480, 10, 2, 33, 0, 0},
    {2, 27000, 720, 16, 62, 60, 480, 9, 6, 30, 0, 0},
    {3, 27000, 720, 16, 62, 60, 480, 9, 6, 30, 0, 0},
    {4, 74250, 1280, 110, 40, 220, 720, 5, 5, 20, 1, 1},
    {16, 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, 1, 1},
    {17, 27000, 720, 12, 64, 68, 576, 5, 5, 39, 0, 0},
    {18, 27000, 720, 12, 64, 68, 576, 5, 5, 39, 0, 0},
    {19, 74250, 1280, 440, 40, 220, 720, 5, 5, 20, 1, 1},
    {31, 148500, 1920, 528, 44, 148, 1080, 4, 5, 36, 1, 1},
    {32, 74250, 1920, 638, 44, 148, 1080, 4, 5, 36, 1, 1},
    {33, 74250, 1920, 528, 44, 148, 1080, 4, 5, 36, 1, 1},
    {34, 74250, 1920, 88, 44, 148, 1080, 4, 5, 36, 1, 1},
    {41, 148500, 1280, 440, 40, 220, 720, 5, 5, 20, 1, 1},   // 720p100
    {47, 148500, 1280, 110, 40, 220, 720, 5, 5, 20, 1, 1},   // 720p120
    {63, 297000, 1920, 88, 44, 148, 1080, 4, 5, 36, 1, 1},   // 1080p120
    {64, 297000, 1920, 528, 44, 148, 1080, 4, 5, 36, 1, 1},  // 1080p100
    {86, 99000, 2560, 998, 44, 148, 1080, 4, 5, 11, 1, 1},   // 2560x1080@24
    {87, 90000, 2560, 448, 44, 148, 1080, 4, 5, 36, 1, 1},   // 2560x1080@25
    {88, 118800, 2560, 768, 44, 148, 1080, 4, 5, 36, 1, 1},  // 2560x1080@30
    {89, 185625, 2560, 548, 44, 148, 1080, 4, 5, 36, 1, 1},  // 2560x1080@50
    {90, 198000, 2560, 248, 44, 148, 1080, 4, 5, 11, 1, 1},  // 2560x1080@60
    {91, 371250, 2560, 218, 44, 148, 1080, 4, 5, 161, 1, 1}, // 2560x1080@100
    {92, 495000, 2560, 548, 44, 148, 1080, 4, 5, 161, 1, 1}, // 2560x1080@120
    {93, 297000, 3840, 1276, 88, 296, 2160, 8, 10, 72, 1, 1},
    {94, 297000, 3840, 1056, 88, 296, 2160, 8, 10, 72, 1, 1},
    {95, 297000, 3840, 176, 88, 296, 2160, 8, 10, 72, 1, 1},
    {96, 594000, 3840, 1056, 88, 296, 2160, 8, 10, 72, 1, 1},
    {97, 594000, 3840, 176, 88, 296, 2160, 8, 10, 72, 1, 1},
    {98, 297000, 4096, 1020, 88, 296, 2160, 8, 10, 72, 1, 1},
    {99, 297000, 4096, 968, 88, 128, 2160, 8, 10, 72, 1, 1},
    {100, 297000, 4096, 88, 88, 128, 2160, 8, 10, 72, 1, 1},
    {101, 594000, 4096, 968, 88, 128, 2160, 8, 10, 72, 1, 1},
    {102, 594000, 4096, 88, 88, 128, 2160, 8, 10, 72, 1, 1},
    {113, 198000, 2560, 998, 44, 148, 1080, 4, 5, 11, 1, 1}, // 2560x1080@48
    {115, 594000, 4096, 1020, 88, 296, 2160, 8, 10, 72, 1, 1},
    {117, 1188000, 3840, 1056, 88, 296, 2160, 8, 10, 72, 1, 1}, // 4K100
    {118, 1188000, 3840, 176, 88, 296, 2160, 8, 10, 72, 1, 1},  // 4K120
    {119, 1188000, 3840, 1056, 88, 296, 2160, 8, 10, 72, 1, 1}, // 4K100 64:27
    {120, 1188000, 3840, 176, 88, 296, 2160, 8, 10, 72, 1, 1},  // 4K120 64:27
    {218, 1188000, 4096, 800, 88, 296, 2160, 8, 10, 72, 1, 1},
    {219, 1188000, 4096, 88, 88, 128, 2160, 8, 10, 72, 1, 1},
};

// Established timings (bytes 35..36) with fixed VESA DMT definitions.
const Vic kDmt[] = {
    {0, 25175, 640, 16, 96, 48, 480, 10, 2, 33, 0, 0},       // 0: 640x480@60
    {0, 40000, 800, 40, 128, 88, 600, 1, 4, 23, 1, 1},       // 1: 800x600@60
    {0, 65000, 1024, 24, 136, 160, 768, 3, 6, 29, 0, 0},     // 2: 1024x768@60
    {0, 31500, 640, 24, 40, 128, 480, 9, 3, 28, 0, 0},       // 3: 640x480@72
    {0, 31500, 640, 16, 64, 120, 480, 1, 3, 16, 0, 0},       // 4: 640x480@75
    {0, 36000, 800, 24, 72, 128, 600, 1, 2, 22, 1, 1},       // 5: 800x600@56
    {0, 50000, 800, 56, 120, 64, 600, 37, 6, 23, 1, 1},      // 6: 800x600@72
    {0, 49500, 800, 16, 80, 160, 600, 1, 3, 21, 1, 1},       // 7: 800x600@75
    {0, 75000, 1024, 24, 136, 144, 768, 3, 6, 29, 0, 0},     // 8: 1024x768@70
    {0, 78750, 1024, 16, 96, 176, 768, 1, 3, 28, 1, 1},      // 9: 1024x768@75
    {0, 135000, 1280, 16, 144, 248, 1024, 1, 3, 38, 1, 1},   // 10: 1280x1024@75
};

// Established Timings III (descriptor tag 0xF7), exact Linux est3_modes[] byte/bit map.
struct Est3Entry { uint8_t byteIdx, bitMask; uint16_t w, h, refresh; };
const Est3Entry kEst3[] = {
    // byte 6
    {6, 0x80, 640, 350, 85},   {6, 0x40, 640, 400, 85},
    {6, 0x20, 720, 400, 85},   {6, 0x10, 640, 480, 85},
    {6, 0x08, 848, 480, 60},   {6, 0x04, 800, 600, 85},
    {6, 0x02, 1024, 768, 85},  {6, 0x01, 1152, 864, 75},
    // byte 7
    {7, 0x80, 1280, 768, 60},  {7, 0x40, 1280, 768, 60},
    {7, 0x20, 1280, 768, 75},  {7, 0x10, 1280, 768, 85},
    {7, 0x08, 1280, 960, 60},  {7, 0x04, 1280, 960, 85},
    {7, 0x02, 1280, 1024, 60}, {7, 0x01, 1280, 1024, 85},
    // byte 8
    {8, 0x80, 1360, 768, 60},  {8, 0x40, 1440, 900, 60},
    {8, 0x20, 1440, 900, 60},  {8, 0x10, 1440, 900, 75},
    {8, 0x08, 1440, 900, 85},  {8, 0x04, 1400, 1050, 60},
    {8, 0x02, 1400, 1050, 60}, {8, 0x01, 1400, 1050, 75},
    // byte 9
    {9, 0x80, 1400, 1050, 85}, {9, 0x40, 1680, 1050, 60},
    {9, 0x20, 1680, 1050, 60}, {9, 0x10, 1680, 1050, 75},
    {9, 0x08, 1680, 1050, 85}, {9, 0x04, 1600, 1200, 60},
    {9, 0x02, 1600, 1200, 65}, {9, 0x01, 1600, 1200, 70},
    // byte 10
    {10, 0x80, 1600, 1200, 75}, {10, 0x40, 1600, 1200, 85},
    {10, 0x20, 1792, 1344, 60}, {10, 0x10, 1792, 1344, 75},
    {10, 0x08, 1856, 1392, 60}, {10, 0x04, 1856, 1392, 75},
    {10, 0x02, 1920, 1200, 60}, {10, 0x01, 1920, 1200, 60},
    // byte 11
    {11, 0x80, 1920, 1200, 75}, {11, 0x40, 1920, 1200, 85},
    {11, 0x20, 1920, 1440, 60}, {11, 0x10, 1920, 1440, 75},
};

uint16_t refreshOf(const rn_mode &m) {
    uint64_t total = static_cast<uint64_t>(m.htotal) * m.vtotal;
    if (!total) return 0;
    return static_cast<uint16_t>((static_cast<uint64_t>(m.pclk_khz) * 1000 + total / 2) / total);
}

void fillFromVic(const Vic &v, rn_mode *m) {
    memset(m, 0, sizeof(*m));
    m->pclk_khz = v.pclk_khz;
    m->hactive = v.ha; m->hfp = v.hfp; m->hsync = v.hs; m->hbp = v.hbp;
    m->htotal = static_cast<uint16_t>(v.ha + v.hfp + v.hs + v.hbp);
    m->vactive = v.va; m->vfp = v.vfp; m->vsync = v.vs; m->vbp = v.vbp;
    m->vtotal = static_cast<uint16_t>(v.va + v.vfp + v.vs + v.vbp);
    m->hsync_pos = v.hpos; m->vsync_pos = v.vpos;
    m->vic = v.vic;
    m->refresh_hz = refreshOf(*m);
}

bool sameMode(const rn_mode &a, const rn_mode &b) {
    return a.hactive == b.hactive && a.vactive == b.vactive && a.refresh_hz == b.refresh_hz;
}

void addMode(rn_edid_info *info, const rn_mode &m) {
    if (!m.pclk_khz || !m.htotal || !m.vtotal) return;
    for (unsigned i = 0; i < info->mode_count; i++)
        if (sameMode(info->modes[i], m)) return;
    if (info->mode_count >= RN_EDID_MAX_MODES) return;
    info->modes[info->mode_count++] = m;
}

bool checksumOk(const uint8_t *block) {
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0;
}

// 18-byte detailed timing descriptor. Returns false for monitor descriptors and interlaced modes.
bool parseDtd(const uint8_t *d, rn_mode *m) {
    uint32_t clk = static_cast<uint32_t>(d[0] | (d[1] << 8)) * 10u;
    if (!clk) return false;
    if (d[17] & 0x80) return false;                       // interlaced
    memset(m, 0, sizeof(*m));
    m->pclk_khz = clk;
    m->hactive = static_cast<uint16_t>(d[2] | ((d[4] & 0xF0) << 4));
    uint16_t hblank = static_cast<uint16_t>(d[3] | ((d[4] & 0x0F) << 8));
    m->vactive = static_cast<uint16_t>(d[5] | ((d[7] & 0xF0) << 4));
    uint16_t vblank = static_cast<uint16_t>(d[6] | ((d[7] & 0x0F) << 8));
    m->hfp = static_cast<uint16_t>(d[8] | ((d[11] & 0xC0) << 2));
    m->hsync = static_cast<uint16_t>(d[9] | ((d[11] & 0x30) << 4));
    m->vfp = static_cast<uint16_t>((d[10] >> 4) | ((d[11] & 0x0C) << 2));
    m->vsync = static_cast<uint16_t>((d[10] & 0x0F) | ((d[11] & 0x03) << 4));
    m->htotal = static_cast<uint16_t>(m->hactive + hblank);
    m->vtotal = static_cast<uint16_t>(m->vactive + vblank);
    if (hblank < m->hfp + m->hsync || vblank < m->vfp + m->vsync) return false;
    m->hbp = static_cast<uint16_t>(hblank - m->hfp - m->hsync);
    m->vbp = static_cast<uint16_t>(vblank - m->vfp - m->vsync);
    m->hsync_pos = (d[17] >> 1) & 1;                       // digital separate sync: bit 1 hsync, bit 2 vsync positive
    m->vsync_pos = (d[17] >> 2) & 1;
    m->refresh_hz = refreshOf(*m);
    return m->hactive && m->vactive;
}

// The version byte starts the same HDMI Forum capability payload in both blocks.
void parseHdmiForumScds(const uint8_t *p, unsigned len, rn_edid_info *info) {
    if (len >= 2) {
        const uint16_t tmds = static_cast<uint16_t>(p[1]) * 5u;
        if (tmds > info->max_tmds_mhz) info->max_tmds_mhz = tmds;
    }
    if (len >= 3) {
        if (p[2] & 0x80u) info->scdc_present = 1;
        if (p[2] & 0x40u) info->rr_capable = 1;
        if (p[2] & 0x08u) info->lte_340mcsc_scramble = 1;
    }
    if (len >= 4) {
        const uint8_t frl = static_cast<uint8_t>(p[3] >> 4);
        if (frl <= 6u && frl > info->max_frl_rate) info->max_frl_rate = frl;
    }
}

void parseCta(const uint8_t *block, rn_edid_info *info) {
    if (block[0] != 0x02) return;
    uint8_t dtdOffset = block[2];
    if (dtdOffset < 4 || dtdOffset > 127) return;
    for (unsigned off = 4; off < dtdOffset;) {
        uint8_t tag = block[off] >> 5, len = block[off] & 0x1F;
        if (off + 1 + len > dtdOffset) break;
        if (tag == 2) {                                   // video data block: one VIC per byte
            for (unsigned i = 0; i < len; i++) {
                const uint8_t svd = block[off + 1 + i];
                // Only VICs 1 through 64 carry a native-mode flag in bit 7.
                const uint8_t vic = (svd >= 129u && svd <= 192u) ? svd & 0x7fu : svd;
                for (const Vic &v : kVics) {
                    if (v.vic != vic) continue;
                    rn_mode m;
                    fillFromVic(v, &m);
                    addMode(info, m);
                }
            }
        } else if (tag == 3) {                            // vendor specific data block
            const uint8_t *p = block + off + 1;
            if (len >= 3 && p[0] == 0x03 && p[1] == 0x0C && p[2] == 0x00) {   // HDMI VSDB (OUI 0x000C03)
                info->hdmi = 1;
                if (len >= 7 && p[6]) {
                    const uint16_t t = static_cast<uint16_t>(p[6]) * 5u;
                    if (t > info->max_tmds_mhz) info->max_tmds_mhz = t;
                }
            }
            if (len >= 4 && p[0] == 0xD8 && p[1] == 0x5D && p[2] == 0xC4) {   // HDMI Forum VSDB (OUI 0xC45DD8)
                info->hf_vsdb = 1;
                parseHdmiForumScds(p + 3, len - 3, info);
            }
        } else if (tag == 7 && len >= 7 && block[off + 1] == 0x79u) { // HDMI Forum SCDB
            info->hf_scdb = 1;
            parseHdmiForumScds(block + off + 4, len - 3, info);
        }
        off += 1 + len;
    }
    for (unsigned off = dtdOffset; off + 18 <= 127; off += 18) {      // extra detailed timings
        rn_mode m;
        if (parseDtd(block + off, &m)) addMode(info, m);
    }
}

// DisplayID Type I (v1.x, 10 kHz clock units) and Type VII (v2.0, 1 kHz clock units) 20-byte timing descriptors.
bool parseDisplayIdTiming(const uint8_t *d, bool type7, rn_mode *m) {
    if (d[3] & 0x10) return false; // interlaced
    const uint32_t rawClk = static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8) |
                            (static_cast<uint32_t>(d[2]) << 16);
    const uint32_t pclkKhz = type7 ? (rawClk + 1u) : ((rawClk + 1u) * 10u);
    const uint32_t hactive = (static_cast<uint32_t>(d[4]) | (static_cast<uint32_t>(d[5]) << 8)) + 1u;
    const uint32_t hblank = (static_cast<uint32_t>(d[6]) | (static_cast<uint32_t>(d[7]) << 8)) + 1u;
    const uint16_t hfpRaw = static_cast<uint16_t>(d[8] | (d[9] << 8));
    const uint32_t hfp = (hfpRaw & 0x7fffu) + 1u;
    const uint8_t hpos = (hfpRaw >> 15) & 1u;
    const uint32_t hsync = (static_cast<uint32_t>(d[10]) | (static_cast<uint32_t>(d[11]) << 8)) + 1u;
    const uint32_t vactive = (static_cast<uint32_t>(d[12]) | (static_cast<uint32_t>(d[13]) << 8)) + 1u;
    const uint32_t vblank = (static_cast<uint32_t>(d[14]) | (static_cast<uint32_t>(d[15]) << 8)) + 1u;
    const uint16_t vfpRaw = static_cast<uint16_t>(d[16] | (d[17] << 8));
    const uint32_t vfp = (vfpRaw & 0x7fffu) + 1u;
    const uint8_t vpos = (vfpRaw >> 15) & 1u;
    const uint32_t vsync = (static_cast<uint32_t>(d[18]) | (static_cast<uint32_t>(d[19]) << 8)) + 1u;
    if (!pclkKhz || !hactive || !vactive || hblank < hfp + hsync || vblank < vfp + vsync) return false;
    if (hactive + hblank > 0xffffu || vactive + vblank > 0xffffu) return false;
    memset(m, 0, sizeof(*m));
    m->pclk_khz = pclkKhz;
    m->hactive = static_cast<uint16_t>(hactive);
    m->hfp = static_cast<uint16_t>(hfp);
    m->hsync = static_cast<uint16_t>(hsync);
    m->hbp = static_cast<uint16_t>(hblank - hfp - hsync);
    m->htotal = static_cast<uint16_t>(hactive + hblank);
    m->vactive = static_cast<uint16_t>(vactive);
    m->vfp = static_cast<uint16_t>(vfp);
    m->vsync = static_cast<uint16_t>(vsync);
    m->vbp = static_cast<uint16_t>(vblank - vfp - vsync);
    m->vtotal = static_cast<uint16_t>(vactive + vblank);
    m->hsync_pos = hpos;
    m->vsync_pos = vpos;
    m->refresh_hz = refreshOf(*m);
    return m->refresh_hz > 0;
}

void parseDisplayId(const uint8_t *block, rn_edid_info *info) {
    if (block[0] != 0x70) return;
    const unsigned secLen = block[2];
    if (5u + secLen >= 127u) return;
    uint8_t sum = 0;
    for (unsigned i = 1; i <= 5u + secLen; i++) sum = static_cast<uint8_t>(sum + block[i]);
    if (sum != 0) return;
    const unsigned end = 5u + secLen;
    for (unsigned off = 5u; off + 3u <= end;) {
        const uint8_t tag = block[off];
        const uint8_t dlen = block[off + 2u];
        off += 3u;
        if (off + dlen > end) break;
        if (tag == 0x03u || tag == 0x22u) { // Type I (1.3) or Type VII (2.0) detailed timings
            const bool type7 = (tag == 0x22u);
            for (unsigned k = 0; k + 20u <= dlen; k += 20u) {
                rn_mode m;
                if (parseDisplayIdTiming(block + off + k, type7, &m)) addMode(info, m);
            }
        }
        off += dlen;
    }
}

void parseCvt3Byte(const uint8_t *desc, rn_edid_info *info) {
    for (int i = 0; i < 4; i++) {
        const uint8_t *c = desc + 6 + i * 3;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0) continue;
        const unsigned vactive = (static_cast<unsigned>(c[0]) | ((static_cast<unsigned>(c[1]) & 0xf0u) << 4) ) + 1u;
        const unsigned lines = vactive * 2u;
        unsigned hactive = 0;
        switch ((c[1] >> 2) & 0x3u) {
        case 0: hactive = (lines * 4u / 3u) & ~7u; break;
        case 1: hactive = (lines * 16u / 9u) & ~7u; break;
        case 2: hactive = (lines * 16u / 10u) & ~7u; break;
        case 3: hactive = (lines * 15u / 9u) & ~7u; break;
        }
        if (!hactive || !lines) continue;
        const uint8_t rates = c[2];
        static const struct { uint8_t mask; unsigned hz; } kCvtRates[] = {
            {0x10, 50}, {0x08, 60}, {0x04, 75}, {0x02, 85}, {0x01, 60},
        };
        for (const auto &r : kCvtRates) {
            if (!(rates & r.mask)) continue;
            rn_mode m;
            if (rn_cvt_rb(hactive, lines, r.hz, &m) == 0) addMode(info, m);
        }
    }
}

}

extern "C" {

void rn_edid_add_mode(struct rn_edid_info *info, const struct rn_mode *m) {
    if (!info || !m) return;
    addMode(info, *m);
}

int rn_cvt_rb(unsigned hactive, unsigned vactive, unsigned refresh_hz, struct rn_mode *m) {
    if (!hactive || !vactive || !refresh_hz) return -1;
    // Vertical sync width from the aspect ratio, as CVT defines it.
    unsigned vsync;
    if (vactive * 4 == hactive * 3) vsync = 4;
    else if (vactive * 16 == hactive * 9) vsync = 5;
    else if (vactive * 16 == hactive * 10) vsync = 6;
    else if (vactive * 4 == hactive * 5) vsync = 7;
    else if (vactive * 9 == hactive * 15) vsync = 7;
    else vsync = 10;
    const unsigned rbHBlank = 160, rbHSync = 32, rbHFp = 48, rbVFp = 3, minVBp = 6, minVBlankUs = 460;
    // h_period (ns*1000 resolution kept in 64-bit): (1e6/refresh - 460) / vactive microseconds.
    uint64_t frameUs1000 = 1000000ull * 1000 / refresh_hz;                      // frame time in 1e-3 us
    uint64_t hPeriod1000 = (frameUs1000 - minVBlankUs * 1000ull) / vactive;     // line time in 1e-3 us
    unsigned vbi = static_cast<unsigned>(minVBlankUs * 1000ull / hPeriod1000) + 1;
    unsigned minVbi = rbVFp + vsync + minVBp;
    if (vbi < minVbi) vbi = minVbi;
    unsigned vtotal = vactive + vbi;
    unsigned htotal = hactive + rbHBlank;
    uint64_t pclk = static_cast<uint64_t>(refresh_hz) * htotal * vtotal / 1000;             // kHz
    pclk = pclk / 250 * 250;                                                                // 0.25 MHz steps
    memset(m, 0, sizeof(*m));
    m->pclk_khz = static_cast<uint32_t>(pclk);
    m->hactive = static_cast<uint16_t>(hactive); m->hfp = rbHFp; m->hsync = rbHSync;
    m->hbp = static_cast<uint16_t>(rbHBlank - rbHFp - rbHSync);
    m->htotal = static_cast<uint16_t>(htotal);
    m->vactive = static_cast<uint16_t>(vactive); m->vfp = rbVFp; m->vsync = static_cast<uint16_t>(vsync);
    m->vbp = static_cast<uint16_t>(vbi - rbVFp - vsync);
    m->vtotal = static_cast<uint16_t>(vtotal);
    m->hsync_pos = 1; m->vsync_pos = 0;
    m->refresh_hz = refreshOf(*m);
    return 0;
}

int rn_edid_parse(const uint8_t *edid, size_t len, struct rn_edid_info *info) {
    static const uint8_t kHeader[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    memset(info, 0, sizeof(*info));
    if (len < 128 || memcmp(edid, kHeader, 8) != 0 || !checksumOk(edid)) return -1;

    info->manufacturer = static_cast<uint16_t>((edid[8] << 8) | edid[9]);
    info->product = static_cast<uint16_t>(edid[10] | (edid[11] << 8));
    info->width_mm = static_cast<uint16_t>(edid[21] * 10);          // cm in the base block
    info->height_mm = static_cast<uint16_t>(edid[22] * 10);

    // Detailed timings and monitor name: 4 slots from byte 54.
    // 0xF7/0xF8 descriptors are deferred until after extension blocks so generic
    // CVT timings never displace a monitor's explicit CTA/DisplayID timing.
    bool first = true;
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = edid + 54 + 18 * i;
        rn_mode m;
        if (d[0] || d[1]) {
            if (parseDtd(d, &m)) {
                if (first) m.preferred = 1;
                first = false;
                addMode(info, m);
            }
        } else if (d[3] == 0xFC) {                                  // monitor name
            unsigned n = 0;
            for (int k = 5; k < 18 && n < sizeof(info->name) - 1; k++) {
                if (d[k] == '\n') break;
                info->name[n++] = static_cast<char>(d[k]);
            }
            info->name[n] = 0;
        }
    }

    // Extension blocks (CTA-861 and DisplayID 1.x / 2.0).
    unsigned ext = edid[126];
    for (unsigned b = 1; b <= ext && (b + 1) * 128 <= len; b++) {
        const uint8_t *block = edid + b * 128;
        if (!checksumOk(block)) continue;
        if (block[0] == 0x02) parseCta(block, info);
        else if (block[0] == 0x70) parseDisplayId(block, info);
    }

    // Deferred 0xF8 (CVT 3-byte codes) and 0xF7 (Established Timings III) descriptors.
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = edid + 54 + 18 * i;
        if (d[0] || d[1]) continue;
        if (d[3] == 0xF8) {
            parseCvt3Byte(d, info);
        } else if (d[3] == 0xF7) {
            for (const Est3Entry &e : kEst3) {
                if (!(d[e.byteIdx] & e.bitMask)) continue;
                rn_mode cm;
                if (rn_cvt_rb(e.w, e.h, e.refresh, &cm) == 0) addMode(info, cm);
            }
        }
    }

    // Established timings I & II (bytes 35..36).
    const uint8_t est0 = edid[35], est1 = edid[36];
    if (est0 & 0x20) { rn_mode m; fillFromVic(kDmt[0], &m); addMode(info, m); }
    if (est0 & 0x08) { rn_mode m; fillFromVic(kDmt[3], &m); addMode(info, m); }
    if (est0 & 0x04) { rn_mode m; fillFromVic(kDmt[4], &m); addMode(info, m); }
    if (est0 & 0x02) { rn_mode m; fillFromVic(kDmt[5], &m); addMode(info, m); }
    if (est0 & 0x01) { rn_mode m; fillFromVic(kDmt[1], &m); addMode(info, m); }
    if (est1 & 0x80) { rn_mode m; fillFromVic(kDmt[6], &m); addMode(info, m); }
    if (est1 & 0x40) { rn_mode m; fillFromVic(kDmt[7], &m); addMode(info, m); }
    if (est1 & 0x08) { rn_mode m; fillFromVic(kDmt[2], &m); addMode(info, m); }
    if (est1 & 0x04) { rn_mode m; fillFromVic(kDmt[8], &m); addMode(info, m); }
    if (est1 & 0x02) { rn_mode m; fillFromVic(kDmt[9], &m); addMode(info, m); }
    if (est1 & 0x01) { rn_mode m; fillFromVic(kDmt[10], &m); addMode(info, m); }

    // Standard timings: 8 entries from byte 38, generated with CVT reduced blanking.
    for (int i = 0; i < 8; i++) {
        uint8_t a = edid[38 + 2 * i], b = edid[39 + 2 * i];
        if (a == 0x01 && b == 0x01) continue;
        unsigned hactive = (a + 31u) * 8, refresh = (b & 0x3F) + 60u, vactive = 0;
        switch (b >> 6) {
        case 0: vactive = hactive * 10 / 16; break;     // 16:10 (1:1 in EDID 1.0 is not handled)
        case 1: vactive = hactive * 3 / 4; break;
        case 2: vactive = hactive * 4 / 5; break;
        case 3: vactive = hactive * 9 / 16; break;
        }
        rn_mode m;
        if (rn_cvt_rb(hactive, vactive, refresh, &m) == 0) addMode(info, m);
    }
    return 0;
}

uint64_t rn_mode_bytes_per_second(const struct rn_mode *m) {
    return static_cast<uint64_t>(m->pclk_khz) * 1000 * 3;
}

int rn_min_dp_link_rate(const struct rn_mode *m, unsigned lanes) {
    // Payload per lane: link rate (Gbps) * 0.8 (8b/10b) / 8 bits = bytes; a mode may use 80% of it. Codes: 0x06 1.62, 0x0A 2.7, 0x14 5.4, 0x1E 8.1.
    static const struct { int code; uint64_t bytes_per_lane; } rates[] = {
        {0x06, 162000000ull}, {0x0A, 270000000ull}, {0x14, 540000000ull}, {0x1E, 810000000ull},
    };
    uint64_t need = rn_mode_bytes_per_second(m);
    for (const auto &r : rates)
        if (need * 10 <= r.bytes_per_lane * lanes * 8) return r.code;      // keep 20% headroom (blanking, overhead)
    return -1;
}

}
