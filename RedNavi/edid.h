// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// EDID parsing and video timings, no kernel or libc dependencies beyond memcpy/memset, so it builds in the kext and in
// the host tests (tests/host/edid_test.cpp).
//
// Sources of modes, in order: detailed timing descriptors of the base block (the first is the preferred mode),
// CTA-861 video data blocks (the VICs in the table below), DisplayID detailed timings (types I and VII, where most
// monitors list what does not fit an 18-byte descriptor), established timings, standard timings (generated with CVT
// reduced blanking). Interlaced modes are skipped.
#ifndef REDNAVI_EDID_H
#define REDNAVI_EDID_H

#include <stddef.h>
#include <stdint.h>

#define RN_EDID_MAX_MODES 64

struct rn_mode {
    uint32_t pclk_khz;
    uint16_t hactive, hfp, hsync, hbp, htotal;
    uint16_t vactive, vfp, vsync, vbp, vtotal;
    uint8_t hsync_pos, vsync_pos;      // 1 = positive polarity
    uint8_t preferred;
    uint8_t vic;                       // CTA-861 VIC when the mode came from one, else 0
    uint16_t refresh_hz;               // rounded
};

struct rn_edid_info {
    char name[16];                     // monitor name descriptor, "" if absent
    uint16_t manufacturer;             // 3 letters packed as in the EDID
    uint16_t product;
    uint16_t width_mm, height_mm;      // the picture, 0 when the monitor does not say
    uint16_t max_tmds_mhz;             // highest TMDS clock the HDMI data blocks name, 0 if none
    uint8_t hdmi;                      // 1 when an HDMI vendor data block (OUI 0x000C03) is present
    uint8_t hf_vsdb;                   // 1 when an HDMI Forum VSDB (OUI 0xC45DD8) is present
    uint8_t hf_scdb;                   // 1 when a CTA HDMI Forum SCDB (extended tag 0x79) is present
    uint8_t scdc_present;              // 1 when the HDMI Forum capabilities advertise SCDC_Present
    uint8_t rr_capable;                // 1 when the HDMI Forum capabilities advertise SCDC RR_Capable
    uint8_t lte_340mcsc_scramble;      // 1 when the HDMI Forum capabilities advertise LTE_340Mcsc_scramble
    uint8_t max_frl_rate;              // HDMI Forum Max_FRL_Rate (0=none, 1=3x3G .. 6=4x12G)
    unsigned mode_count;
    struct rn_mode modes[RN_EDID_MAX_MODES];
};

#ifdef __cplusplus
extern "C" {
#endif

// Returns 0 on success, a negative value if the header or the first block's checksum is wrong. Extension blocks
// with a wrong checksum are ignored.
int rn_edid_parse(const uint8_t *edid, size_t len, struct rn_edid_info *info);

// Appends a mode if it is valid, not already present (same active size and refresh), and space remains.
void rn_edid_add_mode(struct rn_edid_info *info, const struct rn_mode *m);

// CVT reduced blanking (VESA CVT 1.2) for a standard timing entry; returns 0 on success.
int rn_cvt_rb(unsigned hactive, unsigned vactive, unsigned refresh_hz, struct rn_mode *m);

// Pixel rate a mode needs on the link in bytes per second at 24 bits per pixel, and the lowest DisplayPort link
// rate (with 20% headroom) code (0x06 RBR 1.62, 0x0A HBR 2.7, 0x14 HBR2 5.4, 0x1E HBR3 8.1 Gbps per lane) that carries it on 4 lanes.
uint64_t rn_mode_bytes_per_second(const struct rn_mode *m);
int rn_min_dp_link_rate(const struct rn_mode *m, unsigned lanes);
// Whether a link already trained at rate code `rate` carries the mode at 24 bits per pixel: its whole payload less 3%, the
// limit Linux uses, where rn_min_dp_link_rate chooses a rate with room to spare.
int rn_dp_link_carries(const struct rn_mode *m, unsigned rate, unsigned lanes);

// The size in millimetres of a picture of w x h pixels on a monitor of panel_w x panel_h mm that keeps its shape, 0 when the
// monitor's is not known. Inline: RedNaviFB uses it and does not link edid.cpp.
static inline void rn_picture_mm(unsigned w, unsigned h, unsigned panel_w, unsigned panel_h, unsigned *out_w, unsigned *out_h) {
    *out_w = *out_h = 0;
    if (!w || !h || !panel_w || !panel_h) return;
    if ((uint64_t)w * panel_h < (uint64_t)panel_w * h) {               // narrower than the panel: bars at the sides
        *out_w = (unsigned)(((uint64_t)panel_h * w + h / 2) / h);
        *out_h = panel_h;
    } else {
        *out_w = panel_w;
        *out_h = (unsigned)(((uint64_t)panel_w * h + w / 2) / w);
    }
}

#ifdef __cplusplus
}
#endif

#endif
