// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Mode change on the HDMI pipe the firmware (GOP) lit: the arithmetic and the DMCUB command layouts, no kernel
// dependencies, so it builds in the kext and in the host test (tests/host/hdmi_mode_test.cpp). The method and most of
// this code are darrenintr's, from the Navi 33 port (github.com/darrenintr/RedNavi_navi33, navi33_modeset.h), where
// it was run on an RX 7600. Command layouts are those of Linux dmub_cmd.h and atomfirmware.h (MIT).
#ifndef REDNAVI_HDMI_MODE_H
#define REDNAVI_HDMI_MODE_H

#include <stdint.h>
#include <string.h>
#include "edid.h"
#include "mode_regs.h"

namespace rn_hdmi {

// TMDS without HDMI 2.0 scrambling ends at 340 MHz; scrambling and FRL are not implemented here.
constexpr uint32_t kMaxTmdsKhz = 340000u;

// The timings computeRegs can program, whatever the link.
inline bool timingSupported(const rn_mode &m) {
    if (!m.pclk_khz || !m.refresh_hz) return false;
    if (m.hactive < 640 || m.vactive < 480 || m.hactive > 4096 || m.vactive > 2160) return false;
    if (m.htotal <= m.hactive || m.vtotal <= m.vactive + 1 || !m.hsync || !m.vsync) return false;
    return static_cast<uint32_t>(m.hactive) + m.hfp + m.hsync + m.hbp == m.htotal &&
           static_cast<uint32_t>(m.vactive) + m.vfp + m.vsync + m.vbp == m.vtotal;
}

inline bool modeSupported(const rn_mode &m) { return m.pclk_khz <= kMaxTmdsKhz && timingSupported(m); }

// The registers of pipe 0 as the firmware left them, with the mode they belong to. The firmware does not program the
// pipe the way Linux does, so a new mode is scaled from these and not from the Linux captures in mode_regs.cpp.
struct PipeBaseline {
    rn_mode mode;
    uint32_t hSyncCntl, vSyncCntl, vStartup, vUpdate, vReady, vtgControl;
    uint32_t pitch, blankOff0, blankOff1, dstDim, dstAfterScaler, vblank1, vblank3, nom1, nom5;
    uint32_t ttuQosWm, globalTtuCntl, ttuCntl0, ttuCntl1, perLineDel, perLineDelPre, refToPix;
    uint32_t lbCtrl;
};

struct PipeRegs {
    uint32_t hTotal, hBlank, hSync, hSyncCntl, vTotal, vBlank, vSync, vSyncCntl, vStartup, vUpdate, vReady, vtgControl;
    uint32_t viewport, pitch, lbCtrl;
    uint32_t blankOff0, blankOff1, dstDim, dstAfterScaler, vblank1, vblank3, nom1, nom5;
    uint32_t ttuQosWm, globalTtuCntl, ttuCntl0, ttuCntl1, perLineDel, perLineDelPre, refToPix;
};

inline uint32_t scale(uint32_t base, uint64_t num, uint64_t den) {
    if (!den) return base;
    const uint64_t v = (static_cast<uint64_t>(base) * num + den / 2) / den;
    return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
}

constexpr uint32_t kVtgEnable = 1u << 31;

// Exact: the OTG timing, the VTG, the sizes, the line the blank ends on. Kept from the baseline: the start-up line
// (lowered only when the blank is shorter), the width of the update pulse, the ready offset. Scaled from the baseline:
// what is counted in reference clock cycles, by the time of a line, by the pixel clock, or by the time of the active
// part of a line.
inline PipeRegs computeRegs(const PipeBaseline &b, const rn_mode &m) {
    PipeRegs r {};
    const uint32_t hBlankEnd = static_cast<uint32_t>(m.hsync) + m.hbp;
    const uint32_t vBlankEnd = static_cast<uint32_t>(m.vsync) + m.vbp;
    const uint32_t vBlankStart = static_cast<uint32_t>(m.vtotal) - m.vfp;
    const uint32_t vBlankLines = static_cast<uint32_t>(m.vtotal) - m.vactive;
    const uint32_t pclk = m.pclk_khz, basePclk = b.mode.pclk_khz;
    const uint32_t baseHBlankEnd = static_cast<uint32_t>(b.mode.hsync) + b.mode.hbp;
    const uint32_t baseVBlankLines = static_cast<uint32_t>(b.mode.vtotal) - b.mode.vactive;

    r.hTotal = m.htotal - 1u;
    r.hBlank = static_cast<uint32_t>(m.htotal - m.hfp) | (hBlankEnd << 16);
    r.hSync = static_cast<uint32_t>(m.hsync) << 16;
    r.hSyncCntl = (b.hSyncCntl & ~1u) | (m.hsync_pos ? 0u : 1u);
    r.vTotal = m.vtotal - 1u;
    r.vBlank = vBlankStart | (vBlankEnd << 16);
    r.vSync = static_cast<uint32_t>(m.vsync) << 16;
    r.vSyncCntl = (b.vSyncCntl & ~1u) | (m.vsync_pos ? 0u : 1u);
    uint32_t vStartup = b.vStartup & 0x3ffu;
    if (!vStartup || vStartup > vBlankLines - 1u) vStartup = vBlankLines - 1u;
    r.vStartup = vStartup;
    r.vUpdate = (b.vUpdate & 0x03ff0000u) | (m.htotal / 4u);
    r.vReady = b.vReady;
    // The vertical counter starts on the first line of the blank; FP2 is how far the start-up line lies behind the end
    // of the blank (optc1_program_timing).
    const uint32_t fp2 = vStartup > vBlankEnd ? vStartup - vBlankEnd : 0u;
    r.vtgControl = kVtgEnable | ((vBlankStart & 0x7fffu) << 16) | (fp2 & 0x7fffu);

    r.viewport = static_cast<uint32_t>(m.hactive) | (static_cast<uint32_t>(m.vactive) << 16);
    r.pitch = (b.pitch & 0xffff0000u) | (rn_pitch_pixels(m.hactive) - 1u);
    // Line buffer partitions: the firmware's own value at its width.
    uint32_t parts = 20480u / m.hactive;
    if (parts > 16u) parts = 16u;
    r.lbCtrl = m.hactive == b.mode.hactive ? b.lbCtrl : (b.lbCtrl & 0xffffu) | (parts << 24) | (parts << 16);

    const uint64_t lineNum = static_cast<uint64_t>(m.htotal) * basePclk;
    const uint64_t lineDen = static_cast<uint64_t>(b.mode.htotal) * pclk;
    const uint64_t actNum = static_cast<uint64_t>(m.hactive) * basePclk;
    const uint64_t actDen = static_cast<uint64_t>(b.mode.hactive) * pclk;
    r.blankOff0 = (scale(b.blankOff0 & 0x1fffu, static_cast<uint64_t>(hBlankEnd) * basePclk,
                         static_cast<uint64_t>(baseHBlankEnd) * pclk) & 0x1fffu) | (vBlankEnd << 16);
    // MIN_DST_Y_NEXT_START: kept for the baseline's vertical timing, else (VTotal - VFrontPorch + 1) in quarter lines.
    const bool sameVertical = m.vactive == b.mode.vactive && m.vtotal == b.mode.vtotal && m.vfp == b.mode.vfp &&
                              m.vsync == b.mode.vsync && m.vbp == b.mode.vbp;
    r.blankOff1 = sameVertical ? b.blankOff1 : ((vBlankStart + 1u) * 4u) & 0x3ffffu;
    r.dstDim = scale(b.dstDim, lineNum, lineDen);
    r.dstAfterScaler = (b.dstAfterScaler & ~0x1fffu) | (scale(b.dstAfterScaler & 0x1fffu, basePclk, pclk) & 0x1fffu);
    r.vblank1 = scale(b.vblank1, lineNum, lineDen);
    r.vblank3 = scale(b.vblank3, lineNum, lineDen);
    r.nom1 = scale(b.nom1, lineNum, lineDen);
    r.nom5 = scale(b.nom5, lineNum, lineDen);
    r.ttuQosWm = (b.ttuQosWm & 0xffffu) | ((scale((b.ttuQosWm >> 16) & 0x3fffu, lineNum, lineDen) & 0x3fffu) << 16);
    // MIN_TTU_VBLANK (bits 23:0) follows the duration of the vertical blank.
    const uint32_t minTtu = scale(scale(b.globalTtuCntl & 0x00ffffffu, lineNum, lineDen), vBlankLines, baseVBlankLines);
    r.globalTtuCntl = (b.globalTtuCntl & 0xff000000u) | (minTtu & 0x00ffffffu);
    r.ttuCntl0 = (b.ttuCntl0 & 0xff800000u) | (scale(b.ttuCntl0 & 0x007fffffu, basePclk, pclk) & 0x007fffffu);
    r.ttuCntl1 = scale(b.ttuCntl1, basePclk, pclk);
    r.perLineDel = scale(b.perLineDel, actNum, actDen);
    r.perLineDelPre = scale(b.perLineDelPre, actNum, actDen);
    r.refToPix = scale(b.refToPix, basePclk, pclk);
    return r;
}

// DCHUBBUB_ARB_DRAM_STATE_CNTL: with a vertical blank shorter than the memory clock change watermark the hub never
// allows a P-state change and the SMU stalls on later messages (seen on Navi 33). With the memory clock held, force
// "allowed" for such a mode, and take the force away otherwise.
constexpr uint32_t pstateForce = (1u << 4) | (1u << 5);
inline uint32_t dramStateCntl(uint32_t current, uint32_t globalTtuCntl, uint32_t uclkWatermark, bool uclkHeld) {
    const bool needed = uclkHeld && uclkWatermark && uclkWatermark != 0xffffffffu &&
                        (globalTtuCntl & 0x00ffffffu) < uclkWatermark;
    return needed ? current | pstateForce : current & ~pstateForce;
}

// The link the firmware lit.
struct Link {
    uint8_t phy;        // UNIPHY A=0..E=4, also the DIG back end
    uint8_t fe;         // stream encoder
    uint8_t hpd;        // HPD pin, 0-based
};

// Stream encoder registers (offsets of DIG0, 0x100 apart) a move to another stream encoder carries over from the one in use:
// DIG_FE_CNTL (with the timing generator it takes its pixels from), DIG_CLOCK_PATTERN, HDMI_CONTROL, HDMI_VBI_PACKET_CONTROL,
// HDMI_INFOFRAME_CONTROL0 and 1, HDMI_GC.
constexpr uint16_t kStreamEncoderRegs[] = {0x208b, 0x208e, 0x2094, 0x2098, 0x2099, 0x209a, 0x209e};
constexpr uint32_t kFeSymclkOn = 1u << 24;          // DIG_FE_CNTL: DIG_SYMCLK_FE_ON. In the Linux run of 2026-12-28 it is 0 until the transmitter is on, and Linux does not wait for the FIFO then.
// Their values when no encoder is in use to copy from (booted on DisplayPort): those of stream encoder 1 as the firmware of
// an RX 7800 XT leaves it on an HDMI boot (property "boot-pipe").
constexpr uint32_t kStreamEncoderValues[] = {0x01000000, 0x1f, 0x00010011, 0, 0, 0, 4};

// DIG_SOURCE_SELECT of DIG_FE_CNTL: the timing generator an encoder takes its pixels from. As the second screen beside DisplayPort a connector is on number 1, and that stays in
// the register. Copied into a move to the first pipe it left the monitor on the second pipe's picture (2026-12-29: two HDMI monitors with the same picture).
inline bool fromFirstPipe(uint32_t feCntl) { return !(feCntl & 7u); }

inline uint8_t encoderObjectId(uint8_t phy) { return phy <= 1 ? 0x1e : (phy <= 3 ? 0x20 : 0x21); }

// DMUB_CMD__VBIOS / SET_PIXEL_CLOCK (set_pixel_clock_parameter_v1_7): CRTC 1, HDMI, 8 bits per colour.
inline void setPixelClockCmd(uint8_t cmd[64], const Link &link, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128;                       // DMUB_CMD__VBIOS
    cmd[1] = 2;                         // SET_PIXEL_CLOCK
    cmd[3] = 16;                        // payload bytes
    const uint32_t clock100Hz = pclkKhz * 10u;
    memcpy(cmd + 4, &clock100Hz, 4);
    cmd[8] = static_cast<uint8_t>(20 + link.phy);   // ATOM_COMBOPHY_PLL0 + PHY
    cmd[9] = encoderObjectId(link.phy);
    cmd[10] = 3;                        // ATOM_ENCODER_MODE_HDMI
}

// SET_PIXEL_CLOCK with no clock, as Linux sends it for the PLL of a link it has turned off.
inline void pixelClockOffCmd(uint8_t cmd[64], const Link &link) {
    memset(cmd, 0, 64);
    cmd[0] = 128;
    cmd[1] = 2;
    cmd[3] = 16;
    cmd[8] = static_cast<uint8_t>(20 + link.phy);
    cmd[10] = 0x0f;
    cmd[11] = 1;
    cmd[12] = 0xff;                     // no CRTC
}

// PHYPLLx_PIXCLK_RESYNC_CNTL (DMU base index 1) of PHY A to E, and the value Linux writes after setting the pixel clock.
constexpr uint16_t kPllResyncRegs[5] = {0x40, 0x41, 0x42, 0x43, 0x4c};
constexpr uint32_t kPllResync = 0x123;

// DMUB_CMD__VBIOS / DIGX_ENCODER_CONTROL, stream setup (dig_encoder_stream_setup_parameters_v1_5): HDMI, bits per colour
// left 0 as in the Linux trace of this card.
inline void encoderSetupCmd(uint8_t cmd[64], const Link &link, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128;                       // sub type 0: DIGX_ENCODER_CONTROL
    cmd[3] = 12;                        // payload bytes
    cmd[4] = link.fe;
    cmd[5] = 0x0f;                      // ATOM_ENCODER_CMD_STREAM_SETUP
    cmd[6] = 3;                         // ATOM_ENCODER_MODE_HDMI
    cmd[7] = 4;                         // lanes
    const uint32_t pclk10k = pclkKhz / 10u;
    memcpy(cmd + 8, &pclk10k, 4);
}

// DMUB_CMD__VBIOS / DIG1_TRANSMITTER_CONTROL (dmub_dig_transmitter_control_data_v1_7). Disable names the connector and
// carries no lanes or clock; enable carries four lanes and the symbol clock and leaves the connector zero.
inline void transmitterCmd(uint8_t cmd[64], const Link &link, bool enable, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128;
    cmd[1] = 1;                         // DIG1_TRANSMITTER_CONTROL
    cmd[3] = 60;
    const uint32_t symclk10k = enable ? pclkKhz / 10u : 0u;
    cmd[4] = link.phy;
    cmd[5] = enable ? 1 : 0;            // ATOM_TRANSMITTER_ACTION_ENABLE / DISABLE
    cmd[6] = 3;                         // HDMI
    cmd[7] = enable ? 4 : 0;
    memcpy(cmd + 8, &symclk10k, 4);
    cmd[12] = static_cast<uint8_t>(link.hpd + 1);
    // Linux sends 0 here and no deep colour ratio in SET_PIXEL_CLOCK; with both so, a plain mode set lost the signal.
    cmd[13] = static_cast<uint8_t>(1u << link.fe);
    cmd[14] = enable ? 0 : 0x0c;        // connector object id: HDMI type A
    cmd[15] = 0xf6;                     // HPO instance of an output that is not HPO
}

}

#endif
