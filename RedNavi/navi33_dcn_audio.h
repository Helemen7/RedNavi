// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 HDMI/DP audio capability parser (CTA-861 SAD / ELD) and
// DIG audio clock regeneration (ACR N/CTS) + AFMT register encoder.
// Register offsets and shifts match Linux v6.12 dcn_3_2_1_offset.h and
// dcn_3_2_1_sh_mask.h (DMU segment 2, stride 0x100 per DIG 0..4).
#ifndef REDNAVI_NAVI33_DCN_AUDIO_H
#define REDNAVI_NAVI33_DCN_AUDIO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 {
namespace dcn_audio {

constexpr uint32_t kMaxDigs = 5u;
constexpr uint32_t kDigStride = 0x0100u;
constexpr uint32_t kMaxSads = 8u;
constexpr uint32_t kMaxEldBytes = 84u;

// DMU segment 2 DIG0 / AFMT0 / DP0 audio register dword offsets (+ dig * kDigStride).
constexpr uint32_t kRegAfmtVbiPacketControl = 0x2074u;
constexpr uint32_t kRegAfmtAudioPacketControl2 = 0x2075u;
constexpr uint32_t kRegAfmtAudioInfo0 = 0x2076u;
constexpr uint32_t kRegAfmtAudioInfo1 = 0x2077u;
constexpr uint32_t kRegAfmtAudioPacketControl = 0x2082u;
constexpr uint32_t kRegAfmtInfoframeControl0 = 0x2083u;
constexpr uint32_t kRegHdmiAudioPacketControl = 0x2096u;
constexpr uint32_t kRegHdmiAcrPacketControl = 0x2097u;
constexpr uint32_t kRegHdmiInfoframeControl0 = 0x2099u;
constexpr uint32_t kRegHdmiAcr32_0 = 0x20a8u;
constexpr uint32_t kRegHdmiAcr32_1 = 0x20a9u;
constexpr uint32_t kRegHdmiAcr44_0 = 0x20aau;
constexpr uint32_t kRegHdmiAcr44_1 = 0x20abu;
constexpr uint32_t kRegHdmiAcr48_0 = 0x20acu;
constexpr uint32_t kRegHdmiAcr48_1 = 0x20adu;
constexpr uint32_t kRegAfmtCntl = 0x20b0u;
constexpr uint32_t kRegDpSecCntl = 0x212bu;
constexpr uint32_t kRegDpSecAudN = 0x2131u;
constexpr uint32_t kRegDpSecTimestamp = 0x2135u;
// DMU segment 2 Azalia F0 Codec Endpoint indirect index/data (endpoint 0 + ep * 0x20).
constexpr uint32_t kRegAzaliaEndpointIndex = 0x0386u;
constexpr uint32_t kRegAzaliaEndpointData = 0x0387u;
constexpr uint32_t kAzaliaEndpointStride = 0x20u;
constexpr uint32_t kAzaliaRegEldData = 0x24u;

// DIGn_AFMT_CNTL bits.
constexpr uint32_t kAfmtAudioClockEn = 1u << 0;
constexpr uint32_t kAfmtAudioClockOn = 1u << 8;

// AFMTn_AFMT_AUDIO_PACKET_CONTROL bits.
constexpr uint32_t kAfmtAudioSampleSend = 1u << 0;
constexpr uint32_t kAfmtResetFifoWhenDis = 1u << 11;

// AFMTn_AFMT_AUDIO_PACKET_CONTROL2 bits.
constexpr uint32_t kAfmtAudioLayoutOvrd = 1u << 0;
constexpr uint32_t kAfmtAudioLayoutSelect = 1u << 1;
constexpr uint32_t kAfmtAudioChannelEnableShift = 8u;
constexpr uint32_t kAfmtAudioChannelEnableMask = 0xff00u;

// AFMTn_AFMT_INFOFRAME_CONTROL0 bits.
constexpr uint32_t kAfmtAudioInfoSource = 1u << 6;
constexpr uint32_t kAfmtAudioInfoUpdate = 1u << 7;

// DIGn_HDMI_INFOFRAME_CONTROL0 bits.
constexpr uint32_t kHdmiAudioInfoSend = 1u << 4;
constexpr uint32_t kHdmiAudioInfoCont = 1u << 5;

// DPn_DP_SEC_CNTL bits (dcn_3_2_1_sh_mask.h).
constexpr uint32_t kDpSecStreamEnable = 1u << 0;
constexpr uint32_t kDpSecAspEnable = 1u << 4;
constexpr uint32_t kDpSecAtpEnable = 1u << 8;
constexpr uint32_t kDpSecAipEnable = 1u << 12;
constexpr uint32_t kDpSecAcmEnable = 1u << 16;
constexpr uint32_t kDpSecAudioMask = kDpSecAspEnable | kDpSecAtpEnable | kDpSecAipEnable;
constexpr uint32_t kDpSecAudNDefault = 0x008000u; // DP 1.4 spec standard Naud = 32768
constexpr uint32_t kDpSecTimestampModeProgrammable = 1u << 0;

// DIGn_HDMI_ACR_PACKET_CONTROL bits.
constexpr uint32_t kAcrSend = 1u << 0;
constexpr uint32_t kAcrCont = 1u << 1;
constexpr uint32_t kAcrSelectShift = 4u; // 0=HW, 1=32kHz, 2=44.1kHz, 3=48kHz
constexpr uint32_t kAcrSourceSw = 1u << 8;
constexpr uint32_t kAcrAutoSend = 1u << 12;
constexpr uint32_t kAcrAudioPriority = 1u << 31;

struct Sad {
    uint8_t raw[3] {};
    uint8_t formatCode() const { return static_cast<uint8_t>((raw[0] >> 3) & 0x0fu); } // 1 = LPCM
    uint8_t maxChannels() const { return static_cast<uint8_t>((raw[0] & 0x07u) + 1u); }
    uint8_t sampleRateMask() const { return static_cast<uint8_t>(raw[1] & 0x7fu); }
    uint8_t bitDepthMask() const { return static_cast<uint8_t>(raw[2] & 0x07u); }
};

struct AudioCaps {
    bool supported {false};
    uint8_t sadCount {0};
    Sad sads[kMaxSads] {};
    uint8_t speakerAllocation {0}; // CTA-861 Speaker Allocation Data Block byte 0
};

// Parse CTA-861 Short Audio Descriptors (tag 1) and Speaker Allocation Data Block
// (tag 4) from an EDID buffer.
inline AudioCaps parseEdidAudioCaps(const uint8_t *edid, size_t len) {
    AudioCaps caps {};
    if (!edid || len < 256u) return caps;
    for (size_t blk = 128u; blk + 128u <= len; blk += 128u) {
        if (edid[blk] != 0x02u) continue;
        const bool basicAudio = (edid[blk + 3u] & 0x40u) != 0u;
        if (basicAudio) caps.supported = true;
        const uint8_t dtdOff = edid[blk + 2u];
        if (dtdOff < 4u || dtdOff > 127u) continue;
        size_t pos = blk + 4u;
        const size_t end = blk + dtdOff;
        while (pos < end) {
            const uint8_t hdr = edid[pos];
            const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x7u);
            const uint8_t blen = static_cast<uint8_t>(hdr & 0x1fu);
            if (pos + 1u + blen > end) break;
            if (tag == 1u) { // Audio Data Block: 3-byte SADs
                for (size_t s = 0u; s + 3u <= blen && caps.sadCount < kMaxSads; s += 3u) {
                    Sad &dst = caps.sads[caps.sadCount++];
                    dst.raw[0] = edid[pos + 1u + s];
                    dst.raw[1] = edid[pos + 1u + s + 1u];
                    dst.raw[2] = edid[pos + 1u + s + 2u];
                    caps.supported = true;
                }
            } else if (tag == 4u && blen >= 1u) { // Speaker Allocation Data Block
                caps.speakerAllocation = edid[pos + 1u];
            }
            pos += 1u + blen;
        }
    }
    if (caps.supported && caps.speakerAllocation == 0u) caps.speakerAllocation = 0x01u; // FL/FR stereo default
    return caps;
}

// Build a standard HDA/CEA-861 ELD (EDID-Like Data) v2 block for Azalia / audio stack.
// Returns total ELD byte length (<= kMaxEldBytes).
inline uint32_t buildEld(const AudioCaps &caps, const char *monitorName,
                         uint16_t manufacturer, uint16_t product, bool isDp,
                         uint8_t out[kMaxEldBytes]) {
    if (!out) return 0u;
    memset(out, 0, kMaxEldBytes);
    uint32_t mnl = 0u;
    if (monitorName) {
        while (monitorName[mnl] && mnl < 16u) mnl++;
    }
    const uint32_t sadBytes = static_cast<uint32_t>(caps.sadCount) * 3u;
    const uint32_t baselineLen = 16u + mnl + sadBytes; // bytes from offset 4
    const uint32_t totalLen = 4u + baselineLen;
    if (totalLen > kMaxEldBytes) return 0u;

    out[0] = 2u << 3;                                     // ELD_Ver = 2 (CEA-861D+)
    out[2] = static_cast<uint8_t>((baselineLen + 3u) / 4u); // Baseline_Eld_Len in dwords
    out[4] = static_cast<uint8_t>((mnl & 0x1fu) | (0x03u << 5)); // CEA_EDID_Ver = 3
    out[5] = static_cast<uint8_t>((static_cast<uint32_t>(caps.sadCount) << 4) | (isDp ? (1u << 2) : 0u)); // Conn_Type: 0=HDMI, 1=DP
    out[7] = caps.speakerAllocation;
    out[16] = static_cast<uint8_t>(manufacturer >> 8);
    out[17] = static_cast<uint8_t>(manufacturer & 0xffu);
    out[18] = static_cast<uint8_t>(product & 0xffu);
    out[19] = static_cast<uint8_t>(product >> 8);
    for (uint32_t i = 0u; i < mnl; i++) out[20u + i] = static_cast<uint8_t>(monitorName[i]);
    for (uint32_t i = 0u; i < caps.sadCount; i++) {
        out[20u + mnl + i * 3u + 0u] = caps.sads[i].raw[0];
        out[20u + mnl + i * 3u + 1u] = caps.sads[i].raw[1];
        out[20u + mnl + i * 3u + 2u] = caps.sads[i].raw[2];
    }
    return totalLen;
}

struct AcrParams {
    uint32_t sampleRateHz {48000};
    uint32_t n {6144};
    uint32_t cts {148500};
    uint32_t acrSelect {3}; // 1=32kHz, 2=44.1kHz, 3=48kHz
};

// Compute HDMI 1.4/2.0 Audio Clock Regeneration N and CTS values per HDMI spec
// Table 7-1..7-3 (exact table values for standard TMDS clocks, integer formula fallback).
inline AcrParams computeHdmiAcr(uint32_t tmdsKhz, uint32_t sampleRateHz) {
    AcrParams p {};
    p.sampleRateHz = sampleRateHz;
    if (sampleRateHz == 32000u) { p.acrSelect = 1u; p.n = 4096u; }
    else if (sampleRateHz == 44100u || sampleRateHz == 88200u || sampleRateHz == 176400u) {
        p.acrSelect = 2u;
        const uint32_t mult = sampleRateHz / 44100u;
        p.n = 6272u * mult;
    } else {
        p.acrSelect = 3u;
        const uint32_t mult = (sampleRateHz >= 96000u) ? (sampleRateHz / 48000u) : 1u;
        p.n = 6144u * mult;
    }

    // Exact HDMI specification N/CTS pairs for 74.25 / 148.5 / 297 / 594 MHz.
    if (sampleRateHz == 48000u) {
        if (tmdsKhz == 74250u)       { p.n = 6144u; p.cts = 74250u; return p; }
        if (tmdsKhz == 148500u)      { p.n = 6144u; p.cts = 148500u; return p; }
        if (tmdsKhz == 297000u)      { p.n = 5120u; p.cts = 247500u; return p; }
        if (tmdsKhz == 594000u)      { p.n = 6144u; p.cts = 594000u; return p; }
    } else if (sampleRateHz == 44100u) {
        if (tmdsKhz == 74250u)       { p.n = 6272u; p.cts = 82500u; return p; }
        if (tmdsKhz == 148500u)      { p.n = 6272u; p.cts = 165000u; return p; }
        if (tmdsKhz == 297000u)      { p.n = 4704u; p.cts = 247500u; return p; }
        if (tmdsKhz == 594000u)      { p.n = 9408u; p.cts = 990000u; return p; }
    } else if (sampleRateHz == 32000u) {
        if (tmdsKhz == 74250u)       { p.n = 4096u; p.cts = 74250u; return p; }
        if (tmdsKhz == 148500u)      { p.n = 4096u; p.cts = 148500u; return p; }
        if (tmdsKhz == 297000u)      { p.n = 3072u; p.cts = 222750u; return p; }
        if (tmdsKhz == 594000u)      { p.n = 3072u; p.cts = 445500u; return p; }
    }

    // General formula: CTS = (tmds_hz * N) / (128 * sampleRateHz).
    const uint64_t denom = 128ull * (sampleRateHz ? sampleRateHz : 48000ull);
    const uint64_t num = static_cast<uint64_t>(tmdsKhz) * 1000ull * p.n;
    p.cts = static_cast<uint32_t>((num + denom / 2ull) / denom);
    if (p.cts > 0xfffffu) p.cts = 0xfffffu;
    return p;
}

// Pack DIGn_HDMI_ACR_xx_0 (CTS in bits 31:12) and DIGn_HDMI_ACR_xx_1 (N in bits 19:0).
inline uint32_t packAcrReg0(uint32_t cts) { return (cts & 0xfffffu) << 12; }
inline uint32_t packAcrReg1(uint32_t n) { return n & 0xfffffu; }

inline uint32_t packAcrPacketControl(const AcrParams &acr, bool enable) {
    if (!enable) return 0u;
    return kAcrSend | kAcrCont | kAcrAutoSend | kAcrSourceSw |
           ((acr.acrSelect & 3u) << kAcrSelectShift);
}

// Pack CTA-861 Audio InfoFrame (HB0=0x84, HB1=0x01, HB2=0x0A) into DCN 3.2.1
// AFMT_AUDIO_INFO0 / AFMT_AUDIO_INFO1 registers (dcn_3_2_1_sh_mask.h).
struct AudioInfoFrameRegs {
    uint32_t info0 {0};
    uint32_t info1 {0};
    uint8_t checksum {0};
};

inline AudioInfoFrameRegs buildAudioInfoFrame(uint8_t channels, uint8_t speakerAllocation,
                                              uint8_t codingType = 0u) {
    AudioInfoFrameRegs r {};
    const uint8_t ch = (channels >= 2u && channels <= 8u) ? channels : 2u;
    const uint8_t cc = static_cast<uint8_t>(ch - 1u); // CTA-861 Table 17: 1=2ch .. 7=8ch
    const uint8_t ct = static_cast<uint8_t>(codingType & 0x0fu); // 0=refer to stream header
    const uint8_t ca = (ch <= 2u && speakerAllocation == 0u) ? 0x00u : speakerAllocation;
    const uint8_t pb1 = static_cast<uint8_t>((static_cast<uint32_t>(ct) << 4) | (cc & 0x07u));
    const uint8_t pb4 = ca;
    // CTA-861 checksum: (0x84 + 0x01 + 0x0A + pb1 + pb4 + checksum) mod 256 == 0.
    const uint32_t sum = 0x84u + 0x01u + 0x0au + pb1 + pb4;
    r.checksum = static_cast<uint8_t>((0x100u - (sum & 0xffu)) & 0xffu);
    r.info0 = static_cast<uint32_t>(r.checksum) |
              (static_cast<uint32_t>(cc & 0x07u) << 8) |
              (static_cast<uint32_t>(ct & 0x0fu) << 11);
    r.info1 = static_cast<uint32_t>(ca);
    return r;
}

// Pack AFMT_AUDIO_PACKET_CONTROL2 channel-enable mask and multi-channel layout bit.
inline uint32_t packAudioPacketControl2(uint8_t channels) {
    const uint8_t ch = (channels >= 2u && channels <= 8u) ? channels : 2u;
    const uint32_t chMask = ((1u << ch) - 1u) & 0xffu;
    uint32_t v = (chMask << kAfmtAudioChannelEnableShift);
    if (ch > 2u) v |= kAfmtAudioLayoutOvrd | kAfmtAudioLayoutSelect;
    return v;
}

// Complete DisplayPort SST audio register configuration (AFMT + DP_SEC_CNTL).
struct DpAudioRegs {
    bool enabled {false};
    uint32_t dpSecCntl {0};
    uint32_t dpSecAudN {0};
    uint32_t dpSecTimestamp {0};
    uint32_t afmtPacketControl {0};
    uint32_t afmtPacketControl2 {0};
    uint32_t afmtInfo0 {0};
    uint32_t afmtInfo1 {0};
    uint32_t afmtInfoframeControl0 {0};
};

inline DpAudioRegs computeDpAudioRegs(uint32_t curDpSecCntl, uint8_t channels,
                                      uint8_t speakerAllocation, bool enable) {
    DpAudioRegs r {};
    r.enabled = enable;
    if (!enable) {
        r.dpSecCntl = curDpSecCntl & ~kDpSecAudioMask;
        r.afmtPacketControl = kAfmtResetFifoWhenDis;
        return r;
    }
    const AudioInfoFrameRegs info = buildAudioInfoFrame(channels, speakerAllocation, 0u);
    r.dpSecCntl = (curDpSecCntl & ~kDpSecAcmEnable) | kDpSecStreamEnable | kDpSecAudioMask;
    r.dpSecAudN = kDpSecAudNDefault;
    r.dpSecTimestamp = kDpSecTimestampModeProgrammable;
    r.afmtPacketControl = kAfmtAudioSampleSend | kAfmtResetFifoWhenDis;
    r.afmtPacketControl2 = packAudioPacketControl2(channels);
    r.afmtInfo0 = info.info0;
    r.afmtInfo1 = info.info1;
    r.afmtInfoframeControl0 = kAfmtAudioInfoSource | kAfmtAudioInfoUpdate;
    return r;
}

// Write an ELD buffer to the Azalia F0 Codec Endpoint indirect ELD register via
// caller-supplied segment-2 register writer.
template <typename WriteFn>
inline uint32_t writeAzaliaEld(uint32_t endpointIndex, const uint8_t *eld, uint32_t eldLen,
                               WriteFn &&wr2) {
    if (!eld || eldLen == 0u || endpointIndex >= 6u) return 0u;
    const uint32_t clamped = eldLen > kMaxEldBytes ? kMaxEldBytes : eldLen;
    const uint32_t idxReg = kRegAzaliaEndpointIndex + endpointIndex * kAzaliaEndpointStride;
    const uint32_t datReg = kRegAzaliaEndpointData + endpointIndex * kAzaliaEndpointStride;
    // Azalia ELD indirect write: select ELD data register index, write 1 byte per write
    // with byte-index packed in bits [15:8] and byte value in bits [7:0].
    for (uint32_t i = 0u; i < clamped; i++) {
        wr2(idxReg, kAzaliaRegEldData);
        wr2(datReg, (i << 8) | static_cast<uint32_t>(eld[i]));
    }
    return clamped;
}

} // namespace dcn_audio
} // namespace rn_navi33

#endif
