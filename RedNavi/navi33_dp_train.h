// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 DisplayPort 1.4 SST link training state machine (pure C++,
// host-testable). Implements VESA DP 1.4 Clock Recovery (TPS1) and Channel
// Equalization (TPS2/TPS3/TPS4) with voltage swing / pre-emphasis stepping and
// link rate / lane count fallback.
#ifndef REDNAVI_NAVI33_DP_TRAIN_H
#define REDNAVI_NAVI33_DP_TRAIN_H

#include <stdint.h>
#include <string.h>
#include "edid.h"

namespace rn_navi33 {
namespace dp_train {

// DPCD register addresses (VESA DP 1.4).
constexpr uint32_t kDpcdRev = 0x0000u;
constexpr uint32_t kDpcdMaxLinkRate = 0x0001u;
constexpr uint32_t kDpcdMaxLaneCount = 0x0002u;
constexpr uint32_t kDpcdMaxDownspread = 0x0003u;
constexpr uint32_t kDpcdLinkBwSet = 0x0100u;
constexpr uint32_t kDpcdLaneCountSet = 0x0101u;
constexpr uint32_t kDpcdTrainingPatternSet = 0x0102u;
constexpr uint32_t kDpcdTrainingLane0Set = 0x0103u;
constexpr uint32_t kDpcdMainLinkCodingSet = 0x0108u;
constexpr uint32_t kDpcdAuxRdInterval = 0x000eu;
constexpr uint32_t kDpcdLane01Status = 0x0202u;
constexpr uint32_t kDpcdLane23Status = 0x0203u;
constexpr uint32_t kDpcdLaneAlignStatus = 0x0204u;
constexpr uint32_t kDpcdAdjustReqLane01 = 0x0206u;
constexpr uint32_t kDpcdAdjustReqLane23 = 0x0207u;

// Standard 8b/10b link rates (units of 270 Mbps).
constexpr uint8_t kRateRbr = 0x06u;  // 1.62 Gbps
constexpr uint8_t kRateHbr = 0x0au;  // 2.70 Gbps
constexpr uint8_t kRateHbr2 = 0x14u; // 5.40 Gbps
constexpr uint8_t kRateHbr3 = 0x1eu; // 8.10 Gbps

// DPCD TRAINING_PATTERN_SET bits.
constexpr uint8_t kTpsDisable = 0x00u;
constexpr uint8_t kTps1 = 0x21u;       // TPS1 + SCRAMBLING_DISABLE (bit 5)
constexpr uint8_t kTps2 = 0x22u;       // TPS2 + SCRAMBLING_DISABLE
constexpr uint8_t kTps3 = 0x23u;       // TPS3 + SCRAMBLING_DISABLE
constexpr uint8_t kTps4 = 0x07u;       // TPS4 (scrambling stays enabled per DP 1.4)

// DCN 3.2.1 DP_DPHY_TRAINING_PATTERN_SEL register offsets (DMU segment 2, + dig * 0x100).
constexpr uint32_t kRegDpDphyCntl = 0x2117u;
constexpr uint32_t kRegDpDphyTrainingPatternSel = 0x2118u;
constexpr uint32_t kRegDpDphyScramCntl = 0x211eu;
constexpr uint32_t kRegDpLinkCntl = 0x2108u;
constexpr uint32_t kRegDpConfig = 0x210bu;

// DCN DP_DPHY_TRAINING_PATTERN_SEL encoding (bits 1:0).
constexpr uint32_t kHwPatNone = 0u;
constexpr uint32_t kHwPatTps1 = 0u;
constexpr uint32_t kHwPatTps2 = 1u;
constexpr uint32_t kHwPatTps3 = 2u;
constexpr uint32_t kHwPatTps4 = 3u;

struct SinkCaps {
    uint8_t rev {0x12};
    uint8_t maxLinkRate {kRateHbr2};
    uint8_t maxLaneCount {4};
    bool enhancedFraming {true};
    bool tps3Supported {false};
    bool tps4Supported {false};
    uint32_t eqAuxRdIntervalUs {400};
};

// Parse DPCD 0x0000..0x000E (15 bytes) into SinkCaps.
inline bool parseSinkCaps(const uint8_t dpcd[15], SinkCaps *out) {
    if (!dpcd || !out) return false;
    const uint8_t rate = dpcd[kDpcdMaxLinkRate];
    const uint8_t lanes = dpcd[kDpcdMaxLaneCount] & 0x1fu;
    if (rate != kRateRbr && rate != kRateHbr && rate != kRateHbr2 && rate != kRateHbr3)
        return false;
    if (lanes != 1u && lanes != 2u && lanes != 4u) return false;
    out->rev = dpcd[kDpcdRev];
    out->maxLinkRate = rate;
    out->maxLaneCount = lanes;
    out->enhancedFraming = (dpcd[kDpcdMaxLaneCount] & 0x80u) != 0u;
    out->tps3Supported = (dpcd[kDpcdMaxLaneCount] & 0x40u) != 0u;
    out->tps4Supported = (dpcd[kDpcdMaxDownspread] & 0x80u) != 0u;
    const uint8_t rdInt = dpcd[kDpcdAuxRdInterval] & 0x7fu;
    out->eqAuxRdIntervalUs = rdInt == 0u ? 400u : static_cast<uint32_t>(rdInt) * 4000u;
    if (out->eqAuxRdIntervalUs > 16000u) out->eqAuxRdIntervalUs = 16000u;
    return true;
}

// Compute the highest usable EQ training pattern supported by the sink & link rate.
inline uint8_t selectEqPattern(const SinkCaps &caps, uint8_t linkRate) {
    if (linkRate >= kRateHbr3 && caps.tps4Supported) return kTps4;
    if (linkRate >= kRateHbr2 && caps.tps3Supported) return kTps3;
    return kTps2;
}

// True if (linkRate, lanes) has enough 8b/10b bandwidth (with 3% transport overhead)
// for a mode at `bitsPerPixel`.
inline bool configCarriesMode(uint8_t linkRate, uint8_t lanes, uint32_t pclkKhz, uint8_t bitsPerPixel) {
    if (!pclkKhz || !bitsPerPixel || (lanes != 1u && lanes != 2u && lanes != 4u)) return false;
    if (linkRate != kRateRbr && linkRate != kRateHbr && linkRate != kRateHbr2 && linkRate != kRateHbr3)
        return false;
    const uint64_t payload = static_cast<uint64_t>(linkRate) * 27000ull * lanes * 8ull;
    return static_cast<uint64_t>(pclkKhz) * bitsPerPixel * 100ull <= payload * 97ull;
}

// Pick the lowest-power (lane count, link rate) pair within sink caps that carries `m`.
// Prefers full lane count at lower rate first, matching standard DP link policy.
inline bool selectConfigForMode(const SinkCaps &caps, uint32_t pclkKhz, uint8_t bpp,
                                uint8_t *outRate, uint8_t *outLanes) {
    if (!outRate || !outLanes) return false;
    static constexpr uint8_t kRates[4] = {kRateRbr, kRateHbr, kRateHbr2, kRateHbr3};
    static constexpr uint8_t kLanes[3] = {1u, 2u, 4u};
    for (uint8_t l : kLanes) {
        if (l > caps.maxLaneCount) continue;
        for (uint8_t r : kRates) {
            if (r > caps.maxLinkRate) continue;
            if (configCarriesMode(r, l, pclkKhz, bpp)) {
                *outRate = r;
                *outLanes = l;
                return true;
            }
        }
    }
    return false;
}

// Step down to the next lower (rate, lanes) fallback candidate. Returns false when exhausted.
inline bool nextFallbackConfig(uint8_t curRate, uint8_t curLanes, uint8_t maxRate,
                               uint8_t *nextRate, uint8_t *nextLanes) {
    if (!nextRate || !nextLanes) return false;
    static constexpr uint8_t kRatesDesc[4] = {kRateHbr3, kRateHbr2, kRateHbr, kRateRbr};
    for (uint32_t i = 0u; i < 4u; i++) {
        if (kRatesDesc[i] < curRate) {
            *nextRate = kRatesDesc[i];
            *nextLanes = curLanes;
            return true;
        }
    }
    if (curLanes == 4u) { *nextRate = maxRate; *nextLanes = 2u; return true; }
    if (curLanes == 2u) { *nextRate = maxRate; *nextLanes = 1u; return true; }
    return false;
}

// Encode DPCD TRAINING_LANE_n_SET byte (VESA DP 1.4 Table 2-158).
inline uint8_t encodeLaneDrive(uint8_t swing, uint8_t preEmphasis) {
    if (swing > 3u) swing = 3u;
    if (preEmphasis > 3u) preEmphasis = 3u;
    if (swing + preEmphasis > 3u) preEmphasis = static_cast<uint8_t>(3u - swing);
    uint8_t v = static_cast<uint8_t>(swing & 3u);
    if (swing == 3u) v |= (1u << 2);       // MAX_SWING_REACHED
    v |= static_cast<uint8_t>((preEmphasis & 3u) << 3);
    if (preEmphasis == 3u || swing + preEmphasis >= 3u) v |= (1u << 5); // MAX_PRE-EMPHASIS_REACHED
    return v;
}

inline bool lanesClockRecovered(const uint8_t status[3], uint8_t lanes) {
    if (lanes != 1u && lanes != 2u && lanes != 4u) return false;
    for (uint8_t i = 0u; i < lanes; i++) {
        const uint8_t nib = static_cast<uint8_t>((status[i / 2u] >> ((i % 2u) * 4u)) & 0x0fu);
        if ((nib & 0x01u) == 0u) return false; // CR_DONE
    }
    return true;
}

inline bool lanesChannelEqualized(const uint8_t status[3], uint8_t lanes) {
    if ((lanes != 1u && lanes != 2u && lanes != 4u) || !(status[2] & 0x01u)) return false; // INTERLANE_ALIGN_DONE
    for (uint8_t i = 0u; i < lanes; i++) {
        const uint8_t nib = static_cast<uint8_t>((status[i / 2u] >> ((i % 2u) * 4u)) & 0x0fu);
        if ((nib & 0x07u) != 0x07u) return false; // CR_DONE | CHANNEL_EQ_DONE | SYMBOL_LOCKED
    }
    return true;
}

// Extract swing/pre-emphasis requests from DPCD 0x0206..0x0207.
inline void decodeAdjustRequest(const uint8_t adj[2], uint8_t lanes,
                                uint8_t outSwing[4], uint8_t outPre[4]) {
    for (uint8_t i = 0u; i < 4u; i++) {
        if (i >= lanes) { outSwing[i] = 0u; outPre[i] = 0u; continue; }
        const uint8_t b = adj[i / 2u];
        const uint8_t shift = (i % 2u) * 4u;
        uint8_t sw = static_cast<uint8_t>((b >> shift) & 3u);
        uint8_t pe = static_cast<uint8_t>((b >> (shift + 2u)) & 3u);
        if (sw + pe > 3u) pe = static_cast<uint8_t>(3u - sw);
        outSwing[i] = sw;
        outPre[i] = pe;
    }
}

struct TrainResult {
    bool ok {false};
    uint8_t trainedRate {0};
    uint8_t trainedLanes {0};
    uint8_t swing[4] {};
    uint8_t preEmphasis[4] {};
    uint32_t crAttempts {0};
    uint32_t eqAttempts {0};
    uint32_t fallbackCount {0};
};

// Execute full VESA DP 1.4 link training (with rate/lane fallback) through
// caller-supplied AUX/HW callbacks.
//
// Callbacks:
//   auxRead(uint32_t addr, uint8_t *buf, uint32_t len) -> bool
//   auxWrite(uint32_t addr, const uint8_t *buf, uint32_t len) -> bool
//   setPhyLink(uint8_t rate, uint8_t lanes, const uint8_t swing[4], const uint8_t pre[4]) -> bool
//   setHwPattern(uint8_t dpcdTps) -> void
//   delayUs(uint32_t us) -> void
template <typename AuxRead, typename AuxWrite, typename SetPhy, typename SetPat, typename DelayUs>
inline TrainResult trainLink(const SinkCaps &caps, uint8_t startRate, uint8_t startLanes,
                             AuxRead &&auxRead, AuxWrite &&auxWrite,
                             SetPhy &&setPhyLink, SetPat &&setHwPattern, DelayUs &&delayUs) {
    TrainResult res {};
    uint8_t rate = startRate;
    uint8_t lanes = startLanes;

    for (uint32_t attempt = 0u; attempt < 12u; attempt++) {
        // 1. Write LINK_BW_SET + LANE_COUNT_SET (enhanced framing bit 7).
        uint8_t linkCfg[2] = {
            rate,
            static_cast<uint8_t>((lanes & 0x1fu) | (caps.enhancedFraming ? 0x80u : 0x00u)),
        };
        uint8_t coding = 0x01u; // SET_ANSI_8B10B
        uint8_t swing[4] = {0, 0, 0, 0};
        uint8_t pre[4] = {0, 0, 0, 0};

        if (!setPhyLink(rate, lanes, swing, pre) ||
            !auxWrite(kDpcdLinkBwSet, linkCfg, 2u) ||
            !auxWrite(kDpcdMainLinkCodingSet, &coding, 1u)) {
            setHwPattern(kTpsDisable);
            break;
        }

        // 2. Clock Recovery (TPS1).
        setHwPattern(kTps1);
        uint8_t tps1 = kTps1;
        if (!auxWrite(kDpcdTrainingPatternSet, &tps1, 1u)) {
            setHwPattern(kTpsDisable);
            break;
        }

        bool crDone = false;
        uint32_t sameSwingCount = 0u;
        uint8_t prevSwing[4] = {0xff, 0xff, 0xff, 0xff};
        for (uint32_t iter = 0u; iter < 10u; iter++) {
            res.crAttempts++;
            uint8_t drive[4] {};
            for (uint8_t i = 0u; i < lanes; i++) drive[i] = encodeLaneDrive(swing[i], pre[i]);
            setPhyLink(rate, lanes, swing, pre);
            if (!auxWrite(kDpcdTrainingLane0Set, drive, lanes)) break;

            delayUs(100u); // VESA DP 1.4 CR AUX_RD_INTERVAL = 100 us
            uint8_t st[6] {};
            if (!auxRead(kDpcdLane01Status, st, 6u)) break;
            if (lanesClockRecovered(st, lanes)) { crDone = true; break; }

            bool maxAll = true;
            for (uint8_t i = 0u; i < lanes; i++) {
                if (swing[i] < 3u) maxAll = false;
            }
            if (maxAll) break;

            bool same = true;
            for (uint8_t i = 0u; i < lanes; i++) {
                if (swing[i] != prevSwing[i]) same = false;
                prevSwing[i] = swing[i];
            }
            if (same) {
                sameSwingCount++;
                if (sameSwingCount >= 5u) break;
            } else {
                sameSwingCount = 1u;
            }

            uint8_t nextSw[4] {}, nextPe[4] {};
            decodeAdjustRequest(st + 4, lanes, nextSw, nextPe);
            for (uint8_t i = 0u; i < lanes; i++) { swing[i] = nextSw[i]; pre[i] = nextPe[i]; }
        }

        // 3. Channel Equalization (TPS2 / TPS3 / TPS4).
        bool eqDone = false;
        if (crDone) {
            const uint8_t eqPat = selectEqPattern(caps, rate);
            setHwPattern(eqPat);
            uint8_t patByte = eqPat;
            if (auxWrite(kDpcdTrainingPatternSet, &patByte, 1u)) {
                for (uint32_t iter = 0u; iter < 6u; iter++) {
                    res.eqAttempts++;
                    delayUs(caps.eqAuxRdIntervalUs);
                    uint8_t st[6] {};
                    if (!auxRead(kDpcdLane01Status, st, 6u)) break;
                    if (!lanesClockRecovered(st, lanes)) break; // lost CR -> drop rate
                    if (lanesChannelEqualized(st, lanes)) { eqDone = true; break; }

                    uint8_t nextSw[4] {}, nextPe[4] {};
                    decodeAdjustRequest(st + 4, lanes, nextSw, nextPe);
                    uint8_t drive[4] {};
                    for (uint8_t i = 0u; i < lanes; i++) {
                        swing[i] = nextSw[i];
                        pre[i] = nextPe[i];
                        drive[i] = encodeLaneDrive(swing[i], pre[i]);
                    }
                    setPhyLink(rate, lanes, swing, pre);
                    if (!auxWrite(kDpcdTrainingLane0Set, drive, lanes)) break;
                }
            }
        }

        // 4. End training pattern on both source and sink.
        setHwPattern(kTpsDisable);
        uint8_t tpsOff = kTpsDisable;
        auxWrite(kDpcdTrainingPatternSet, &tpsOff, 1u);

        if (crDone && eqDone) {
            res.ok = true;
            res.trainedRate = rate;
            res.trainedLanes = lanes;
            memcpy(res.swing, swing, sizeof(swing));
            memcpy(res.preEmphasis, pre, sizeof(pre));
            return res;
        }

        uint8_t nextRate = 0u, nextLanes = 0u;
        if (!nextFallbackConfig(rate, lanes, caps.maxLinkRate, &nextRate, &nextLanes)) break;
        rate = nextRate;
        lanes = nextLanes;
        res.fallbackCount++;
    }
    return res;
}

} // namespace dp_train
} // namespace rn_navi33

#endif
