// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 Variable Refresh Rate (Adaptive-Sync / HDMI VRR) EDID
// parser and OTG DRR register encoder (matches Linux v6.12 optc32_set_drr and
// dcn_3_2_1_offset.h / dcn_3_2_1_sh_mask.h, DMU segment 2).
#ifndef REDNAVI_NAVI33_DCN_VRR_H
#define REDNAVI_NAVI33_DCN_VRR_H

#include <stddef.h>
#include <stdint.h>
#include "edid.h"

namespace rn_navi33 {
namespace dcn_vrr {

constexpr uint32_t kMaxPipes = 4u;

// DMU segment 2 dword offsets (stride 0x80 per OTG pipe 0..3).
constexpr uint32_t kOtgVTotalMin[kMaxPipes] = {0x1b30u, 0x1bb0u, 0x1c30u, 0x1cb0u};
constexpr uint32_t kOtgVTotalMax[kMaxPipes] = {0x1b31u, 0x1bb1u, 0x1c31u, 0x1cb1u};
constexpr uint32_t kOtgVTotalControl[kMaxPipes] = {0x1b33u, 0x1bb3u, 0x1c33u, 0x1cb3u};

// DMU segment 2 VPG / DIG / DP Generic Stream Packet (GSP) registers (+ fe * kDigStride).
constexpr uint32_t kDigStride = 0x0100u;
constexpr uint32_t kRegVpgGenericPacketAccessCtrl = 0x2068u;
constexpr uint32_t kRegVpgGenericPacketData = 0x2069u;
constexpr uint32_t kRegVpgGspFrameUpdateCtrl = 0x206au;
constexpr uint32_t kRegVpgGenericStatus = 0x206cu;
constexpr uint32_t kRegHdmiGenericPacketControl0 = 0x209bu;
constexpr uint32_t kRegDpSecCntl = 0x212bu;

// VPG_GENERIC_STATUS / HDMI_GENERIC_PACKET_CONTROL0 / DP_SEC_CNTL bits.
constexpr uint32_t kVpgConflictOccurred = 1u << 1;
constexpr uint32_t kVpgConflictClr = 1u << 4;
constexpr uint32_t kHdmiGeneric0Send = 1u << 0;
constexpr uint32_t kHdmiGeneric0Cont = 1u << 1;
constexpr uint32_t kDpSecStreamEnable = 1u << 0;
constexpr uint32_t kDpSecGsp0Enable = 1u << 20;
constexpr uint32_t kVpgPacketDwords = 9u; // 1 header dword + 8 payload dwords per GSP slot

// DisplayPort DPCD Adaptive-Sync registers (VESA DP 1.2a+ / 1.4a).
constexpr uint32_t kDpcdDownspreadCaps = 0x0007u;
constexpr uint8_t kDpcdMsaTimingParIgnoredCap = 1u << 6;
constexpr uint32_t kDpcdDownspreadCtrl = 0x0107u;
constexpr uint8_t kDpcdIgnoreMsaTimingParam = 1u << 7;

// OTG_V_TOTAL_CONTROL bits (dcn_3_2_1_sh_mask.h).
constexpr uint32_t kVTotalMinSel = 1u << 0;
constexpr uint32_t kVTotalMaxSel = 1u << 1;
constexpr uint32_t kForceLockOnEvent = 1u << 4;
constexpr uint32_t kSetVTotalMinMaskTrigA = (1u << 1) << 16; // TRIGA manual/flip trigger

struct RangeCaps {
    bool supported {false};
    uint16_t minHz {0};
    uint16_t maxHz {0};
    bool fromHdmiHfVsdb {false};
    bool fromMonitorRangeDesc {false};
};

// Parse EDID base block Monitor Range Limits descriptor (tag 0xFD) and CTA-861
// HDMI Forum VSDB (OUI 0xC45DD8) VRRmin/VRRmax fields.
inline RangeCaps parseEdidVrrCaps(const uint8_t *edid, size_t len) {
    RangeCaps caps {};
    if (!edid || len < 128u) return caps;

    // 1. Base block 18-byte descriptors at offsets 54, 72, 90, 108.
    for (size_t off = 54u; off + 18u <= 126u; off += 18u) {
        if (edid[off] == 0u && edid[off + 1u] == 0u && edid[off + 2u] == 0u &&
            edid[off + 3u] == 0xfdu) {
            const uint8_t flags = edid[off + 4u];
            const uint16_t minV = static_cast<uint16_t>(edid[off + 5u]) + ((flags & 0x01u) ? 255u : 0u);
            const uint16_t maxV = static_cast<uint16_t>(edid[off + 6u]) + ((flags & 0x02u) ? 255u : 0u);
            if (minV >= 24u && maxV > minV && maxV <= 500u) {
                caps.minHz = minV;
                caps.maxHz = maxV;
                caps.fromMonitorRangeDesc = true;
                caps.supported = true;
            }
        }
    }

    // 2. CTA-861 extension blocks: look for HF-VSDB (OUI 0xC45DD8) VRR fields.
    for (size_t blk = 128u; blk + 128u <= len; blk += 128u) {
        if (edid[blk] != 0x02u) continue; // CTA-861 tag
        const uint8_t dtdOff = edid[blk + 2u];
        if (dtdOff < 4u || dtdOff > 127u) continue;
        size_t pos = blk + 4u;
        const size_t end = blk + dtdOff;
        while (pos < end) {
            const uint8_t hdr = edid[pos];
            const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x7u);
            const uint8_t blen = static_cast<uint8_t>(hdr & 0x1fu);
            if (pos + 1u + blen > end) break;
            if (tag == 3u && blen >= 10u &&
                edid[pos + 1u] == 0xd8u && edid[pos + 2u] == 0x5du && edid[pos + 3u] == 0xc4u) {
                // HDMI 2.1 HF-VSDB: byte 9 bits 5:0 = VRRmin, byte 9 bits 7:6 = VRRmax[9:8], byte 10 = VRRmax[7:0].
                const uint8_t b9 = edid[pos + 9u];
                const uint8_t b10 = edid[pos + 10u];
                const uint16_t vrrMin = static_cast<uint16_t>(b9 & 0x3fu);
                const uint16_t vrrMax = static_cast<uint16_t>(((b9 & 0xc0u) << 2) | b10);
                if (vrrMin >= 20u && (vrrMax == 0u || vrrMax > vrrMin)) {
                    caps.minHz = vrrMin;
                    if (vrrMax > vrrMin && vrrMax <= 500u) caps.maxHz = vrrMax;
                    caps.fromHdmiHfVsdb = true;
                    caps.supported = (caps.maxHz > caps.minHz);
                }
            }
            pos += 1u + blen;
        }
    }
    return caps;
}

struct DrrRegs {
    bool enabled {false};
    uint32_t vTotalMinReg {0};     // OTG_V_TOTAL_MIN (actual - 1)
    uint32_t vTotalMaxReg {0};     // OTG_V_TOTAL_MAX (actual - 1)
    uint32_t vTotalControlReg {0}; // OTG_V_TOTAL_CONTROL
};

// Compute OTG DRR registers for `mode` clamped to `caps` (or fixed refresh when `enable == false`).
inline DrrRegs computeDrrRegs(const rn_mode &mode, const RangeCaps &caps, bool enable) {
    DrrRegs r {};
    if (!mode.htotal || !mode.vtotal || !mode.pclk_khz) return r;
    const uint32_t nominalVTotal = mode.vtotal;
    if (!enable || !caps.supported || caps.minHz == 0u || caps.maxHz <= caps.minHz) {
        r.enabled = false;
        r.vTotalMinReg = nominalVTotal - 1u;
        r.vTotalMaxReg = nominalVTotal - 1u;
        r.vTotalControlReg = 0u;
        return r;
    }

    // Clamp maxHz to the current mode's nominal refresh rate so vTotalMin >= nominalVTotal.
    const uint32_t pclkHz = static_cast<uint32_t>(mode.pclk_khz) * 1000u;
    uint32_t vMin = nominalVTotal;
    uint32_t vMax = static_cast<uint32_t>((static_cast<uint64_t>(pclkHz) +
                    (static_cast<uint64_t>(mode.htotal) * caps.minHz) / 2ull) /
                    (static_cast<uint64_t>(mode.htotal) * caps.minHz));
    if (vMax < vMin) vMax = vMin;
    if (vMax > 0x7fffu) vMax = 0x7fffu;

    r.enabled = (vMax > vMin);
    r.vTotalMinReg = vMin - 1u;
    r.vTotalMaxReg = vMax - 1u;
    r.vTotalControlReg = r.enabled
        ? (kVTotalMinSel | kVTotalMaxSel | kSetVTotalMinMaskTrigA)
        : 0u;
    return r;
}

// Generic InfoFrame / Extended Metadata Packet payload for DCN 3.2.1 VPG GSP slots
// (9 dwords per slot: 1 header dword hb[0..3] + 8 payload dwords sb[0..31]).
struct GenericPacket {
    bool valid {false};
    uint8_t hb[4] {};
    uint8_t sb[32] {};

    uint32_t headerDword() const {
        return static_cast<uint32_t>(hb[0]) |
               (static_cast<uint32_t>(hb[1]) << 8) |
               (static_cast<uint32_t>(hb[2]) << 16) |
               (static_cast<uint32_t>(hb[3]) << 24);
    }

    uint32_t payloadDword(uint32_t idx) const {
        if (idx >= 8u) return 0u;
        const uint32_t b = idx * 4u;
        return static_cast<uint32_t>(sb[b]) |
               (static_cast<uint32_t>(sb[b + 1u]) << 8) |
               (static_cast<uint32_t>(sb[b + 2u]) << 16) |
               (static_cast<uint32_t>(sb[b + 3u]) << 24);
    }
};

// Build an AMD FreeSync Source Product Description (SPD) InfoFrame (CTA-861 type 0x83,
// IEEE OUI 0x00001A, min/max refresh in Hz, supported/enabled/active flags).
inline GenericPacket buildFreeSyncSpdInfoFrame(const RangeCaps &caps, bool active) {
    GenericPacket p {};
    p.valid = caps.supported && caps.minHz > 0u && caps.maxHz > caps.minHz;
    p.hb[0] = 0x83u; // CTA-861 SPD InfoFrame
    p.hb[1] = 0x01u; // Version 1 (FreeSync v1)
    p.hb[2] = 0x08u; // Payload length (8 bytes: checksum + 3 OUI + 2 rsvd + flags + min + max)
    // sb[0] = checksum, sb[1..3] = AMD IEEE OUI 0x00001A (LSB first: 0x1A, 0x00, 0x00)
    p.sb[1] = 0x1au;
    p.sb[2] = 0x00u;
    p.sb[3] = 0x00u;
    // sb[6]: bit0=FreeSync supported, bit1=enabled, bit2=active
    uint8_t flags = 0u;
    if (caps.supported) flags |= 0x01u;
    if (p.valid && active) flags |= (0x02u | 0x04u);
    p.sb[6] = flags;
    p.sb[7] = static_cast<uint8_t>(caps.minHz > 255u ? 255u : caps.minHz);
    p.sb[8] = static_cast<uint8_t>(caps.maxHz > 255u ? 255u : caps.maxHz);
    uint32_t sum = p.hb[0] + p.hb[1] + p.hb[2];
    for (uint32_t i = 1u; i <= 8u; i++) sum += p.sb[i];
    p.sb[0] = static_cast<uint8_t>((0x100u - (sum & 0xffu)) & 0xffu);
    return p;
}

// Build an HDMI 2.1 Video Timing Extended Metadata Packet (VTEM / VRR EMP,
// CTA-861-G Extended Metadata Packet, OrgID=1 HDMI Forum, DataSetTag=1 VTEM).
inline GenericPacket buildHdmiVrrEmp(bool active, uint16_t baseRefreshHz = 60u,
                                     uint8_t baseVFrontPorch = 0u) {
    GenericPacket p {};
    p.valid = true;
    p.hb[0] = 0x7fu; // Extended Metadata Packet (EMP)
    p.hb[1] = 0xc0u; // First=1 (bit 7), Last=1 (bit 6)
    p.hb[2] = 0x00u; // Sequence Index = 0
    // PB0: New=1 (bit 7), End=0, DS_Type=0, AFR=0, VFR=1 (bit 2), Sync=1 (bit 1)
    p.sb[0] = 0x86u;
    p.sb[1] = 0x00u; // Reserved
    p.sb[2] = 0x01u; // Organization_ID = 1 (HDMI Forum)
    p.sb[3] = 0x00u; // Data_Set_Tag MSB
    p.sb[4] = 0x01u; // Data_Set_Tag LSB = 1 (VTEM)
    p.sb[5] = 0x00u; // Data_Set_Length MSB
    p.sb[6] = 0x04u; // Data_Set_Length LSB = 4 bytes (MD0..MD3)
    // MD0 (PB7): bit 0 = VRR_EN, bit 1 = M_CONST
    p.sb[7] = active ? 0x01u : 0x00u;
    // MD1 (PB8): Base_Vfront
    p.sb[8] = baseVFrontPorch;
    // MD2 (PB9): bit 2 = RB, bits 1:0 = Base_Refresh_Rate[9:8]
    const uint16_t brr = baseRefreshHz > 1023u ? 1023u : baseRefreshHz;
    p.sb[9] = static_cast<uint8_t>((brr >> 8) & 0x03u);
    // MD3 (PB10): Base_Refresh_Rate[7:0]
    p.sb[10] = static_cast<uint8_t>(brr & 0xffu);
    return p;
}

// DisplayPort Adaptive-Sync DPCD capability and control helpers.
inline bool dpcdAdaptiveSyncSupported(uint8_t dpcd0007) {
    return (dpcd0007 & kDpcdMsaTimingParIgnoredCap) != 0u;
}

inline uint8_t dpcdDownspreadCtrlForVrr(uint8_t curDpcd0107, bool enableVrr) {
    return enableVrr
        ? static_cast<uint8_t>(curDpcd0107 | kDpcdIgnoreMsaTimingParam)
        : static_cast<uint8_t>(curDpcd0107 & ~kDpcdIgnoreMsaTimingParam);
}

// Write a GenericPacket into VPG GSP slot `slot` (0..14) on front-end `fe` (0..4)
// via caller-supplied DMU segment-2 register reader/writer.
template <typename ReadFn, typename WriteFn>
inline void writeVpgGenericPacket(uint32_t fe, uint32_t slot, const GenericPacket &pkt,
                                  ReadFn &&rd2, WriteFn &&wr2) {
    if (fe >= 5u || slot > 14u) return;
    const uint32_t off = fe * kDigStride;
    for (int i = 0; i < 32 && (rd2(kRegVpgGenericStatus + off) & kVpgConflictOccurred); i++) {}
    wr2(kRegVpgGenericStatus + off, kVpgConflictClr);
    wr2(kRegVpgGenericPacketAccessCtrl + off, slot * kVpgPacketDwords);
    wr2(kRegVpgGenericPacketData + off, pkt.headerDword());
    for (uint32_t i = 0u; i < 8u; i++) {
        wr2(kRegVpgGenericPacketData + off, pkt.payloadDword(i));
    }
    wr2(kRegVpgGspFrameUpdateCtrl + off, 1u << slot);
}

} // namespace dcn_vrr
} // namespace rn_navi33

#endif
