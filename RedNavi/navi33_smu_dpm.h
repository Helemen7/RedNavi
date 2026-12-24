// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_DPM_H
#define REDNAVI_NAVI33_SMU_DPM_H

// Host-portable policy and execution helper for Navi 33 SMU 13.0.7 DPM queries
// and display-safe UCLK pinning.
//
// Message IDs, PPCLK_e indices, feature bits, and locking semantics
// (SetHardMinByFreq + SetSoftMaxByFreq/SetSoftMinByFreq, level-count masking
// of GetDpmFreqByIndex(..., 0xff)) are taken from the upstream Linux references
// smu_v13_0_7_ppsmc.h, smu13_driver_if_v13_0_7.h, smu_v13_0.c, and
// dcn32_clk_mgr.c. Runtime UCLK locking behavior on RX 7600 hardware remains
// unverified until booted on the machine.

#include <stddef.h>
#include <stdint.h>

namespace rn_navi33 {
namespace smu_dpm {

// SMU 13.0.7 MP1 mailbox message IDs (upstream smu_v13_0_7_ppsmc.h).
constexpr uint32_t kMsgGetRunningSmuFeaturesLow = 0xCu;
constexpr uint32_t kMsgGetRunningSmuFeaturesHigh = 0xDu;
constexpr uint32_t kMsgSetSoftMinByFreq = 0x19u;
constexpr uint32_t kMsgSetSoftMaxByFreq = 0x1Au;
constexpr uint32_t kMsgSetHardMinByFreq = 0x1Bu;
constexpr uint32_t kMsgGetMinDpmFreq = 0x1Du;
constexpr uint32_t kMsgGetMaxDpmFreq = 0x1Eu;
constexpr uint32_t kMsgGetDpmFreqByIndex = 0x1Fu;
constexpr uint32_t kMsgNotifyPowerSource = 0x35u;

// PPCLK_e indices (upstream smu13_driver_if_v13_0_7.h).
constexpr uint32_t kClkGfx = 0u;
constexpr uint32_t kClkSoc = 1u;
constexpr uint32_t kClkUclk = 2u;
constexpr uint32_t kClkFclk = 3u;
constexpr uint32_t kClkCount = 4u;

// Feature bit positions in SMU 13.0.7 running-features masks.
constexpr uint32_t kFeatureDpmUclkBit = 3u;
constexpr uint32_t kFeatureDpmFclkBit = 4u;
constexpr uint32_t kFeatureDsUclkBit = 16u;

// Clock validation bounds in MHz.
constexpr uint32_t kMinGfxclkMhz = 200u;
constexpr uint32_t kMaxGfxclkMhz = 3200u;
constexpr uint32_t kMinUclkMhz = 97u;
constexpr uint32_t kMaxUclkMhz = 1500u;
constexpr uint32_t kMaxDpmLevels = 16u;

struct Config {
    bool dpmQueryRequested = false;
    bool displayActiveBoot = false;
    bool hasUclkLockArg = false;
    uint32_t uclkLockArg = 0u;
    uint32_t gfxclkReq = 0u;
    uint32_t gfxclkMinReq = 0u;
    uint32_t gfxclkMaxReq = 0u;
    uint32_t uclkReq = 0u;
};

struct Policy {
    bool pinGfxclk = false;
    bool capGfxclk = false;
    bool explicitUclk = false;
    bool autoPinUclk = false;
    bool pinUclk = false;
    bool queryAllClocks = false;
    bool queryUclk = false;
    bool queryFeatures = false;
    bool shouldRun = false;
};

struct Transport {
    void *ctx = nullptr;
    int (*send)(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) = nullptr;
    int timeoutErrno = -1;
};

struct ClockRange {
    bool queried = false;
    int32_t countRc = -1;
    uint32_t count = 0u;
    uint32_t minMhz = 0u;
    uint32_t maxMhz = 0u;
};

struct Result {
    Policy policy{};
    bool smuTimedOut = false;
    int32_t runningLoRc = -1;
    int32_t runningHiRc = -1;
    int32_t powerSourceRc = -1;
    uint32_t runningLo = 0u;
    uint32_t runningHi = 0u;
    ClockRange clocks[kClkCount]{};
    bool uclkMaxFromDirectMsg = false;
    uint32_t gfxclkRequestMhz = 0u;
    uint32_t gfxclkMinRequestMhz = 0u;
    uint32_t gfxclkMaxRequestMhz = 0u;
    int32_t gfxclkSoftMaxRc = -1;
    int32_t gfxclkSoftMinRc = -1;
    uint32_t uclkRequestMhz = 0u;
    int32_t uclkSoftMaxRc = -1;
    int32_t uclkSoftMinRc = -1;
    int32_t uclkHardMinRc = -1;
    bool uclkLockAttempted = false;
    bool uclkLocked = false;
    bool uclkLockSkippedNoRange = false;
};

constexpr uint32_t encodeClkArg(uint32_t clkId, uint32_t value) {
    return ((clkId & 0xffffu) << 16) | (value & 0xffffu);
}

// Bits 7:0 carry the DPM level count when GetDpmFreqByIndex(..., 0xff) is queried;
// bits 28..31 carry mode/fine-grained status flags (upstream dcn30_smu_get_dpm_freq_by_index).
constexpr uint32_t decodeDpmLevelCount(uint32_t raw) {
    return raw & 0xffu;
}

// Frequency in MHz occupies the low 16 bits of the SMU response argument.
constexpr uint32_t decodeFreqMhz(uint32_t raw) {
    return raw & 0xffffu;
}

constexpr bool validGfxclkMhz(uint32_t mhz) {
    return mhz >= kMinGfxclkMhz && mhz <= kMaxGfxclkMhz;
}

constexpr bool validUclkMhz(uint32_t mhz) {
    return mhz >= kMinUclkMhz && mhz <= kMaxUclkMhz;
}

/** Resolve whether to query DPM tables and pin/cap GFXCLK / UCLK for a boot. */
inline Policy resolvePolicy(const Config &cfg) {
    Policy p{};
    p.pinGfxclk = validGfxclkMhz(cfg.gfxclkReq);
    p.capGfxclk = !p.pinGfxclk && validGfxclkMhz(cfg.gfxclkMaxReq);
    p.explicitUclk = validUclkMhz(cfg.uclkReq);
    p.autoPinUclk = cfg.hasUclkLockArg ? (cfg.uclkLockArg != 0u) : cfg.displayActiveBoot;
    p.pinUclk = p.explicitUclk || p.autoPinUclk;
    p.queryAllClocks = cfg.dpmQueryRequested || p.pinUclk || p.pinGfxclk || p.capGfxclk;
    p.queryUclk = cfg.dpmQueryRequested || p.pinUclk;
    p.queryFeatures = cfg.dpmQueryRequested || p.pinUclk || p.capGfxclk;
    p.shouldRun = p.queryFeatures || p.pinGfxclk;
    return p;
}

namespace detail {

inline int sendChecked(const Transport &tx, uint32_t msg, uint32_t arg, uint32_t *out, bool &timedOut) {
    if (timedOut || !tx.send) return tx.timeoutErrno;
    uint32_t val = 0u;
    uint32_t resp = 0u;
    const int rc = tx.send(tx.ctx, msg, arg, &val, &resp);
    if (out && rc == 0) *out = val;
    if (rc == tx.timeoutErrno) timedOut = true;
    return rc;
}

inline void queryClockRange(const Transport &tx, uint32_t clkId, ClockRange &cr, Result &res) {
    cr.queried = true;
    uint32_t rawCount = 0u;
    cr.countRc = sendChecked(tx, kMsgGetDpmFreqByIndex, encodeClkArg(clkId, 0xffu), &rawCount, res.smuTimedOut);
    if (res.smuTimedOut) return;

    if (cr.countRc == 0) {
        cr.count = decodeDpmLevelCount(rawCount);
        if (cr.count >= 1u && cr.count <= kMaxDpmLevels) {
            uint32_t rawMin = 0u;
            const int32_t rcMin = sendChecked(tx, kMsgGetDpmFreqByIndex, encodeClkArg(clkId, 0u), &rawMin, res.smuTimedOut);
            if (res.smuTimedOut) return;
            if (rcMin == 0) cr.minMhz = decodeFreqMhz(rawMin);

            uint32_t rawMax = 0u;
            const int32_t rcMax =
                sendChecked(tx, kMsgGetDpmFreqByIndex, encodeClkArg(clkId, cr.count - 1u), &rawMax, res.smuTimedOut);
            if (res.smuTimedOut) return;
            if (rcMax == 0) cr.maxMhz = decodeFreqMhz(rawMax);
        }
    }

    if (clkId != kClkUclk) return;

    if (!validUclkMhz(cr.maxMhz)) {
        uint32_t rawMax = 0u;
        const int32_t rcMax = sendChecked(tx, kMsgGetMaxDpmFreq, encodeClkArg(kClkUclk, 0u), &rawMax, res.smuTimedOut);
        if (res.smuTimedOut) return;
        const uint32_t maxMhz = decodeFreqMhz(rawMax);
        if (rcMax == 0 && validUclkMhz(maxMhz)) {
            cr.maxMhz = maxMhz;
            res.uclkMaxFromDirectMsg = true;
        }
    }

    if (cr.minMhz == 0u) {
        uint32_t rawMin = 0u;
        const int32_t rcMin = sendChecked(tx, kMsgGetMinDpmFreq, encodeClkArg(kClkUclk, 0u), &rawMin, res.smuTimedOut);
        if (res.smuTimedOut) return;
        const uint32_t minMhz = decodeFreqMhz(rawMin);
        if (rcMin == 0 && validUclkMhz(minMhz)) cr.minMhz = minMhz;
    }
}

} // namespace detail

/** Query SMU DPM state and apply GFXCLK / UCLK pinning according to policy. */
inline Result apply(const Config &cfg, const Transport &tx) {
    Result res{};
    res.policy = resolvePolicy(cfg);
    if (!res.policy.shouldRun || !tx.send) return res;

    if (res.policy.queryFeatures) {
        res.runningLoRc =
            detail::sendChecked(tx, kMsgGetRunningSmuFeaturesLow, 0u, &res.runningLo, res.smuTimedOut);
        if (!res.smuTimedOut) {
            res.runningHiRc =
                detail::sendChecked(tx, kMsgGetRunningSmuFeaturesHigh, 0u, &res.runningHi, res.smuTimedOut);
        }
        if (!res.smuTimedOut) {
            res.powerSourceRc =
                detail::sendChecked(tx, kMsgNotifyPowerSource, 0u, nullptr, res.smuTimedOut);
        }
    }

    for (uint32_t c = 0u; c < kClkCount && !res.smuTimedOut; ++c) {
        if (res.policy.queryAllClocks || (c == kClkUclk && res.policy.queryUclk))
            detail::queryClockRange(tx, c, res.clocks[c], res);
    }

    if (!res.smuTimedOut && res.policy.pinGfxclk) {
        res.gfxclkRequestMhz = cfg.gfxclkReq;
        res.gfxclkMinRequestMhz = cfg.gfxclkReq;
        res.gfxclkMaxRequestMhz = cfg.gfxclkReq;
        res.gfxclkSoftMaxRc = detail::sendChecked(
            tx, kMsgSetSoftMaxByFreq, encodeClkArg(kClkGfx, cfg.gfxclkReq), nullptr, res.smuTimedOut);
        if (!res.smuTimedOut) {
            res.gfxclkSoftMinRc = detail::sendChecked(
                tx, kMsgSetSoftMinByFreq, encodeClkArg(kClkGfx, cfg.gfxclkReq), nullptr, res.smuTimedOut);
        }
    } else if (!res.smuTimedOut && res.policy.capGfxclk) {
        const uint32_t hwMin = res.clocks[kClkGfx].minMhz;
        const uint32_t hwMax = res.clocks[kClkGfx].maxMhz;
        uint32_t targetMax = cfg.gfxclkMaxReq;
        if (validGfxclkMhz(hwMin) && targetMax < hwMin) targetMax = hwMin;
        if (hwMax >= kMinGfxclkMhz && hwMax <= 3200u && targetMax > hwMax) targetMax = hwMax;

        uint32_t targetMin = 0u;
        if (validGfxclkMhz(cfg.gfxclkMinReq) && cfg.gfxclkMinReq <= targetMax &&
            (!validGfxclkMhz(hwMin) || cfg.gfxclkMinReq >= hwMin)) {
            targetMin = cfg.gfxclkMinReq;
        } else if (validGfxclkMhz(hwMin) && hwMin <= targetMax) {
            targetMin = hwMin;
        }

        res.gfxclkMinRequestMhz = targetMin;
        res.gfxclkMaxRequestMhz = targetMax;
        if (targetMin != 0u) {
            res.gfxclkSoftMinRc = detail::sendChecked(
                tx, kMsgSetSoftMinByFreq, encodeClkArg(kClkGfx, targetMin), nullptr, res.smuTimedOut);
        }
        if (!res.smuTimedOut) {
            res.gfxclkSoftMaxRc = detail::sendChecked(
                tx, kMsgSetSoftMaxByFreq, encodeClkArg(kClkGfx, targetMax), nullptr, res.smuTimedOut);
        }
    }

    if (!res.smuTimedOut && res.policy.pinUclk) {
        const uint32_t target = res.policy.explicitUclk ? cfg.uclkReq : res.clocks[kClkUclk].maxMhz;
        if (!validUclkMhz(target)) {
            res.uclkLockSkippedNoRange = true;
            return res;
        }
        res.uclkLockAttempted = true;
        res.uclkRequestMhz = target;
        res.uclkSoftMaxRc = detail::sendChecked(
            tx, kMsgSetSoftMaxByFreq, encodeClkArg(kClkUclk, target), nullptr, res.smuTimedOut);
        if (!res.smuTimedOut) {
            res.uclkSoftMinRc = detail::sendChecked(
                tx, kMsgSetSoftMinByFreq, encodeClkArg(kClkUclk, target), nullptr, res.smuTimedOut);
        }
        if (!res.smuTimedOut) {
            res.uclkHardMinRc = detail::sendChecked(
                tx, kMsgSetHardMinByFreq, encodeClkArg(kClkUclk, target), nullptr, res.smuTimedOut);
        }
        res.uclkLocked = !res.smuTimedOut &&
            (res.uclkHardMinRc == 0 || (res.uclkSoftMaxRc == 0 && res.uclkSoftMinRc == 0));
    }

    return res;
}

struct GfxSoftRangeResult {
    bool smuTimedOut = false;
    bool invalidArgs = false;
    int32_t softMinRc = -1;
    int32_t softMaxRc = -1;
    uint32_t appliedMinMhz = 0u;
    uint32_t appliedMaxMhz = 0u;
    uint32_t boundMinMhz = 0u;
    uint32_t boundMaxMhz = 0u;
};

/** Apply a runtime GFXCLK soft min/max range (0 restores hardware DPM min/max). */
inline GfxSoftRangeResult setGfxclkSoftRange(const Transport &tx,
                                             uint32_t reqMinMhz,
                                             uint32_t reqMaxMhz,
                                             uint32_t hwMinMhz,
                                             uint32_t hwMaxMhz) {
    GfxSoftRangeResult out{};
    const uint32_t boundMin = (hwMinMhz >= kMinGfxclkMhz && hwMinMhz <= 3200u) ? hwMinMhz : kMinGfxclkMhz;
    const uint32_t boundMax = (hwMaxMhz >= boundMin && hwMaxMhz <= 3200u) ? hwMaxMhz : kMaxGfxclkMhz;
    out.boundMinMhz = boundMin;
    out.boundMaxMhz = boundMax;

    const uint32_t targetMin = (reqMinMhz == 0u) ? boundMin : reqMinMhz;
    const uint32_t targetMax = (reqMaxMhz == 0u) ? boundMax : reqMaxMhz;
    if (!tx.send || targetMin < boundMin || targetMax > boundMax || targetMin > targetMax) {
        out.invalidArgs = true;
        return out;
    }

    out.appliedMinMhz = targetMin;
    out.appliedMaxMhz = targetMax;
    out.softMaxRc = detail::sendChecked(
        tx, kMsgSetSoftMaxByFreq, encodeClkArg(kClkGfx, targetMax), nullptr, out.smuTimedOut);
    if (!out.smuTimedOut) {
        out.softMinRc = detail::sendChecked(
            tx, kMsgSetSoftMinByFreq, encodeClkArg(kClkGfx, targetMin), nullptr, out.smuTimedOut);
    }
    return out;
}

/** Fast runtime GFXCLK soft-max update without re-sending SetSoftMinByFreq. */
inline GfxSoftRangeResult setGfxclkSoftMaxOnly(const Transport &tx,
                                               uint32_t targetMaxMhz,
                                               uint32_t hwMinMhz,
                                               uint32_t hwMaxMhz) {
    GfxSoftRangeResult out{};
    const uint32_t boundMin = (hwMinMhz >= kMinGfxclkMhz && hwMinMhz <= kMaxGfxclkMhz) ? hwMinMhz : kMinGfxclkMhz;
    const uint32_t boundMax = (hwMaxMhz >= boundMin && hwMaxMhz <= kMaxGfxclkMhz) ? hwMaxMhz : kMaxGfxclkMhz;
    out.boundMinMhz = boundMin;
    out.boundMaxMhz = boundMax;

    const uint32_t targetMax = (targetMaxMhz == 0u) ? boundMax : targetMaxMhz;
    if (!tx.send || targetMax < boundMin || targetMax > boundMax) {
        out.invalidArgs = true;
        return out;
    }

    out.appliedMinMhz = boundMin;
    out.appliedMaxMhz = targetMax;
    out.softMaxRc = detail::sendChecked(
        tx, kMsgSetSoftMaxByFreq, encodeClkArg(kClkGfx, targetMax), nullptr, out.smuTimedOut);
    if (!out.smuTimedOut && out.softMaxRc == 0) {
        out.softMinRc = 0;
    }
    return out;
}

} // namespace smu_dpm
} // namespace rn_navi33

#endif
