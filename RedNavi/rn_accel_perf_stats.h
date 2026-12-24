// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_ACCEL_PERF_STATS_H
#define REDNAVI_RN_ACCEL_PERF_STATS_H

// Host-portable GPU telemetry snapshot and 1-second rolling utilization window shared between
// RedNaviProbe (platform function "rednavi-accel-perf-stats") and RedNaviAccel2
// (RedNaviStatistics2::writePerformanceStats -> macOS Activity Monitor / SafeEjectGPU).
// No kernel includes so host unit tests and both kexts share the exact same ABI and math.

#include <stdint.h>

namespace rn_accel_stats {

constexpr uint32_t kAbiVersion = 1u;
constexpr uint32_t kAbiVersionV2 = 2u;

constexpr uint32_t kFlagUtilValid    = 1u << 0;
constexpr uint32_t kFlagVramValid    = 1u << 1;
constexpr uint32_t kFlagClocksValid  = 1u << 2;
constexpr uint32_t kFlagThermalValid = 1u << 3;
constexpr uint32_t kFlagPowerValid   = 1u << 4;
constexpr uint32_t kFlagFanValid     = 1u << 5;
constexpr uint32_t kFlagVcnValid     = 1u << 6;
constexpr uint32_t kFlagSdmaValid    = 1u << 7;

// POD snapshot exchanged over IOService::callPlatformFunction("rednavi-accel-perf-stats", ...).
struct Snapshot {
    uint32_t abiVersion = kAbiVersion;
    uint32_t structSize = sizeof(Snapshot);
    uint32_t flags = 0u;
    uint32_t deviceUtilPct = 0u;    // 0..100 smoothed real GPU utilization
    uint32_t coreClockMhz = 0u;
    uint32_t memClockMhz = 0u;
    uint32_t tempEdgeC = 0u;
    uint32_t tempHotspotC = 0u;
    uint32_t totalPowerW = 0u;
    uint32_t fanRpm = 0u;
    uint32_t fanPct = 0u;
    uint32_t reserved = 0u;
    uint64_t vramTotalBytes = 0ull;
    uint64_t vramUsedBytes = 0ull;
    uint64_t vramFreeBytes = 0ull;
};

// Extended v2 snapshot (backwards-compatible with v1 probe/accel2 mismatch via abiVersion/structSize).
struct SnapshotV2 {
    uint32_t abiVersion = kAbiVersionV2;
    uint32_t structSize = sizeof(SnapshotV2);
    uint32_t flags = 0u;
    uint32_t deviceUtilPct = 0u;
    uint32_t coreClockMhz = 0u;
    uint32_t memClockMhz = 0u;
    uint32_t tempEdgeC = 0u;
    uint32_t tempHotspotC = 0u;
    uint32_t totalPowerW = 0u;
    uint32_t fanRpm = 0u;
    uint32_t fanPct = 0u;
    uint32_t vcnUtilPct = 0u;       // 0..100 VCN4 video engine utilization
    uint64_t vramTotalBytes = 0ull;
    uint64_t vramUsedBytes = 0ull;
    uint64_t vramFreeBytes = 0ull;
    uint32_t sdmaUtilPct = 0u;      // 0..100 SDMA6 copy engine utilization
    uint32_t reserved2 = 0u;
    uint64_t vcnSubmitCount = 0ull;
    uint64_t sdmaSubmitCount = 0ull;
};

// Lightweight cached SMU scalar telemetry copied under a short spin/mutex lock so
// writePerformanceStats never blocks on SMU mailbox I/O.
struct SensorCache {
    uint32_t validFlags = 0u;
    uint32_t coreClockMhz = 0u;
    uint32_t memClockMhz = 0u;
    uint32_t tempEdgeC = 0u;
    uint32_t tempHotspotC = 0u;
    uint32_t totalPowerW = 0u;
    uint32_t fanRpm = 0u;
    uint32_t fanPct = 0u;
    uint64_t updatedNs = 0ull;
};

// Fixed-size rolling window over the last 50 governor ticks (50 * 20 ms = 1.0 s) paired with an
// oscillation-adaptive, time-aware Q16 EWMA smoother so Activity Monitor / menu-bar polling stays
// smooth under bursty or sawtooth workloads without adding lag to genuine sustained load changes.
struct UtilWindow {
    static constexpr uint32_t kBuckets = 50u;
    static constexpr uint64_t kMaxBucketUs = 5000000ull; // clamp single tick to 5 s
    static constexpr uint64_t kSmoothMaxDtUs = 200000ull; // clamp smoother dt to 200 ms
    static constexpr int64_t kQ16Scale = 65536;
    static constexpr int64_t kMaxQ16 = 100 * kQ16Scale;
    static constexpr int64_t kDeadbandQ16 = 3 * kQ16Scale; // +/- 3% crossing hysteresis
    static constexpr uint64_t kTauMinUs = 180000ull;       // fast response for sustained steps
    static constexpr uint64_t kTauMaxUs = 3600000ull;      // heavy damping under repeated oscillation
    static constexpr uint64_t kOscTauUs = 4000000ull;
    static constexpr uint64_t kSameSideFastUs = 2500000ull;
    static constexpr int64_t kOscIncQ16 = 16384;           // +0.25 per reversal (0..65536)
    static constexpr int64_t kOscDeadQ16 = 16384;          // ignore a single isolated spike return

    uint32_t dtUs[kBuckets]{};
    uint32_t busyUs[kBuckets]{};
    uint64_t sumDtUs = 0ull;
    uint64_t sumBusyUs = 0ull;
    uint32_t head = 0u;
    uint32_t count = 0u;
    uint64_t lastSampleNs = 0ull;

    int64_t smoothQ16 = 0;
    int64_t oscQ16 = 0;
    int64_t sameSideUs = 0;
    int8_t lastSign = 0;
    bool smoothValid = false;

    inline void reset() {
        for (uint32_t i = 0u; i < kBuckets; ++i) {
            dtUs[i] = 0u;
            busyUs[i] = 0u;
        }
        sumDtUs = 0ull;
        sumBusyUs = 0ull;
        head = 0u;
        count = 0u;
        lastSampleNs = 0ull;
        smoothQ16 = 0;
        oscQ16 = 0;
        sameSideUs = 0;
        lastSign = 0;
        smoothValid = false;
    }

    inline void updateAdaptiveSmooth(uint64_t rawDtUs, uint64_t clampedBusyUs) {
        const uint64_t dt = (rawDtUs > kSmoothMaxDtUs) ? kSmoothMaxDtUs : rawDtUs;
        const int64_t rawQ16 = static_cast<int64_t>((clampedBusyUs * static_cast<uint64_t>(kMaxQ16) + (rawDtUs / 2ull)) / rawDtUs);
        if (!smoothValid) {
            smoothQ16 = rawQ16;
            smoothValid = true;
            return;
        }
        if (count <= 2u) {
            // Exact cumulative average over the first two samples avoids startup bias.
            smoothQ16 = static_cast<int64_t>((sumBusyUs * static_cast<uint64_t>(kMaxQ16) + (sumDtUs / 2ull)) / sumDtUs);
            return;
        }

        const int64_t err = rawQ16 - smoothQ16;
        const int8_t sign = (err > kDeadbandQ16) ? 1 : ((err < -kDeadbandQ16) ? -1 : 0);
        if (sign != 0 && lastSign != 0 && sign != lastSign) {
            oscQ16 += kOscIncQ16;
            if (oscQ16 > kQ16Scale) oscQ16 = kQ16Scale;
            lastSign = sign;
            sameSideUs = 0;
        } else {
            if (sign != 0) lastSign = sign;
            sameSideUs += static_cast<int64_t>(dt);
            if (sameSideUs > 10000000) sameSideUs = 10000000;
            const uint64_t effOscTauUs = (sameSideUs >= static_cast<int64_t>(kSameSideFastUs))
                ? (kOscTauUs / 8ull)
                : kOscTauUs;
            int64_t decay = static_cast<int64_t>((static_cast<uint64_t>(oscQ16) * dt) / (effOscTauUs + dt));
            if (decay == 0 && oscQ16 > 0 && sameSideUs >= static_cast<int64_t>(kSameSideFastUs)) decay = 1;
            oscQ16 -= decay;
            if (oscQ16 < 0) oscQ16 = 0;
        }

        uint64_t tauUs = kTauMinUs;
        if (oscQ16 > kOscDeadQ16) {
            const uint64_t effOsc = static_cast<uint64_t>(oscQ16 - kOscDeadQ16);
            const uint64_t span = static_cast<uint64_t>(kQ16Scale - kOscDeadQ16);
            tauUs = kTauMinUs + ((kTauMaxUs - kTauMinUs) * effOsc) / span;
        }
        int64_t stepQ16 = (err * static_cast<int64_t>(dt)) / static_cast<int64_t>(tauUs + dt);
        if (stepQ16 == 0 && err != 0) stepQ16 = (err > 0) ? 1 : -1;
        smoothQ16 += stepQ16;
        if (smoothQ16 < 0) smoothQ16 = 0;
        if (smoothQ16 > kMaxQ16) smoothQ16 = kMaxQ16;
    }

    inline void record(uint64_t dtNs, uint64_t busyNs, uint64_t nowNs) {
        uint64_t d = dtNs / 1000ull;
        if (d == 0ull) return;
        if (d > kMaxBucketUs) d = kMaxBucketUs;
        uint64_t b = busyNs / 1000ull;
        if (b > d) b = d;

        if (count == kBuckets) {
            sumDtUs -= dtUs[head];
            sumBusyUs -= busyUs[head];
        } else {
            ++count;
        }
        dtUs[head] = static_cast<uint32_t>(d);
        busyUs[head] = static_cast<uint32_t>(b);
        sumDtUs += d;
        sumBusyUs += b;
        head = (head + 1u) % kBuckets;
        lastSampleNs = nowNs;
        updateAdaptiveSmooth(d, b);
    }

    // Record a fallback percentage (0..100) when EOP timestamps were unavailable for a tick.
    inline void recordPct(uint64_t dtNs, uint32_t pct, uint64_t nowNs) {
        if (pct > 100u) pct = 100u;
        const uint64_t busyNs = (dtNs / 100ull) * static_cast<uint64_t>(pct);
        record(dtNs, busyNs, nowNs);
    }

    // Raw unweighted boxcar utilization across the ring buffer.
    inline uint32_t rawPercent() const {
        if (count == 0u || sumDtUs == 0ull) return 0u;
        uint64_t pct = (sumBusyUs * 100ull + (sumDtUs / 2ull)) / sumDtUs;
        if (pct > 100ull) pct = 100ull;
        return static_cast<uint32_t>(pct);
    }

    // Oscillation-adaptive smoothed utilization percentage (0..100).
    inline uint32_t percent() const {
        if (!smoothValid || count == 0u) return 0u;
        int64_t pct = (smoothQ16 + (kQ16Scale / 2)) / kQ16Scale;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        return static_cast<uint32_t>(pct);
    }

    inline uint32_t oscPercent() const {
        return static_cast<uint32_t>((oscQ16 * 100 + (kQ16Scale / 2)) / kQ16Scale);
    }

    inline bool isFresh(uint64_t nowNs, uint64_t staleNs = 2500000000ull) const {
        return count > 0u && lastSampleNs > 0ull && nowNs >= lastSampleNs &&
               (nowNs - lastSampleNs) <= staleNs;
    }
};

// Populate Snapshot from VRAM pool totals, rolling utilization window, and cached SMU sensors.
inline void fillSnapshot(Snapshot &out,
                         uint32_t utilPct, bool utilValid,
                         uint64_t totalVramBytes, uint64_t freeVramBytes,
                         const SensorCache &sensors) {
    out = Snapshot{};
    out.abiVersion = kAbiVersion;
    out.structSize = sizeof(Snapshot);

    if (utilValid) {
        out.deviceUtilPct = (utilPct > 100u) ? 100u : utilPct;
        out.flags |= kFlagUtilValid;
    }

    if (totalVramBytes > 0ull) {
        const uint64_t clampedFree = (freeVramBytes > totalVramBytes) ? totalVramBytes : freeVramBytes;
        out.vramTotalBytes = totalVramBytes;
        out.vramFreeBytes = clampedFree;
        out.vramUsedBytes = totalVramBytes - clampedFree;
        out.flags |= kFlagVramValid;
    }

    if (sensors.validFlags & kFlagClocksValid) {
        out.coreClockMhz = sensors.coreClockMhz;
        out.memClockMhz = sensors.memClockMhz;
        out.flags |= kFlagClocksValid;
    }
    if (sensors.validFlags & kFlagThermalValid) {
        out.tempEdgeC = sensors.tempEdgeC;
        out.tempHotspotC = sensors.tempHotspotC;
        out.flags |= kFlagThermalValid;
    }
    if (sensors.validFlags & kFlagPowerValid) {
        out.totalPowerW = sensors.totalPowerW;
        out.flags |= kFlagPowerValid;
    }
    if (sensors.validFlags & kFlagFanValid) {
        out.fanRpm = sensors.fanRpm;
        out.fanPct = (sensors.fanPct > 100u) ? 100u : sensors.fanPct;
        out.flags |= kFlagFanValid;
    }
}

// Populate extended v2 snapshot with VCN4 and SDMA6 engine utilization + submit counts.
inline void fillSnapshotV2(SnapshotV2 &out,
                           uint32_t utilPct, bool utilValid,
                           uint64_t totalVramBytes, uint64_t freeVramBytes,
                           const SensorCache &sensors,
                           uint32_t vcnUtilPct, bool vcnValid, uint64_t vcnSubmits,
                           uint32_t sdmaUtilPct, bool sdmaValid, uint64_t sdmaSubmits) {
    Snapshot v1{};
    fillSnapshot(v1, utilPct, utilValid, totalVramBytes, freeVramBytes, sensors);
    out = SnapshotV2{};
    out.abiVersion = kAbiVersionV2;
    out.structSize = sizeof(SnapshotV2);
    out.flags = v1.flags;
    out.deviceUtilPct = v1.deviceUtilPct;
    out.coreClockMhz = v1.coreClockMhz;
    out.memClockMhz = v1.memClockMhz;
    out.tempEdgeC = v1.tempEdgeC;
    out.tempHotspotC = v1.tempHotspotC;
    out.totalPowerW = v1.totalPowerW;
    out.fanRpm = v1.fanRpm;
    out.fanPct = v1.fanPct;
    out.vramTotalBytes = v1.vramTotalBytes;
    out.vramUsedBytes = v1.vramUsedBytes;
    out.vramFreeBytes = v1.vramFreeBytes;
    if (vcnValid) {
        out.vcnUtilPct = (vcnUtilPct > 100u) ? 100u : vcnUtilPct;
        out.vcnSubmitCount = vcnSubmits;
        out.flags |= kFlagVcnValid;
    }
    if (sdmaValid) {
        out.sdmaUtilPct = (sdmaUtilPct > 100u) ? 100u : sdmaUtilPct;
        out.sdmaSubmitCount = sdmaSubmits;
        out.flags |= kFlagSdmaValid;
    }
}

// Per-process GPU time accounting shared over "rednavi-accel-client-usage" so RedNaviAccel2
// can publish IOAccelSubmitter2 properties ("accumulatedGPUTime", "lastSubmittedTime") for
// Activity Monitor's per-process "% GPU" and "GPU Time" columns via SafeEjectGPU.
constexpr uint32_t kUsageAbiVersion = 1u;
constexpr uint32_t kUsageAbiVersionV2 = 2u;
constexpr uint32_t kMaxPidUsageEntries = 64u;
constexpr uint32_t kUsageCreatorBytes = 64u;

struct PidUsageEntry {
    int32_t pid = 0;
    uint32_t activeSubmits = 0u;
    uint64_t accumulatedGPUTimeNs = 0ull;
    uint64_t lastSubmittedAbs = 0ull;
    char creator[kUsageCreatorBytes]{};
};

struct ClientUsageSnapshot {
    uint32_t abiVersion = kUsageAbiVersion;
    uint32_t structSize = sizeof(ClientUsageSnapshot);
    uint32_t count = 0u;
    uint32_t reserved = 0u;
    PidUsageEntry entries[kMaxPidUsageEntries]{};
};

// Extended v2 per-PID entry adding per-process VRAM bytes and VCN/SDMA/GFX submit counts.
struct PidUsageEntryV2 {
    int32_t pid = 0;
    uint32_t activeSubmits = 0u;
    uint64_t accumulatedGPUTimeNs = 0ull;
    uint64_t lastSubmittedAbs = 0ull;
    uint64_t vramBytes = 0ull;
    uint64_t gfxSubmits = 0ull;
    uint64_t vcnSubmits = 0ull;
    uint64_t sdmaSubmits = 0ull;
    char creator[kUsageCreatorBytes]{};
};

struct ClientUsageSnapshotV2 {
    uint32_t abiVersion = kUsageAbiVersionV2;
    uint32_t structSize = sizeof(ClientUsageSnapshotV2);
    uint32_t count = 0u;
    uint32_t reserved = 0u;
    PidUsageEntryV2 entries[kMaxPidUsageEntries]{};
};

// Parse PID from IOKit's "IOUserClientCreator" format: "pid 201, WindowServer".
inline int32_t parseCreatorPid(const char *creator) {
    if (!creator) return 0;
    if (creator[0] != 'p' || creator[1] != 'i' || creator[2] != 'd' || creator[3] != ' ') return 0;
    const char *p = creator + 4;
    if (*p < '0' || *p > '9') return 0;
    uint64_t val = 0ull;
    while (*p >= '0' && *p <= '9') {
        val = val * 10ull + static_cast<uint64_t>(*p - '0');
        if (val > 0x7fffffffULL) return 0;
        ++p;
    }
    if (*p != ',' && *p != '\0') return 0;
    return static_cast<int32_t>(val);
}

inline void copyCreatorStr(char dst[kUsageCreatorBytes], const char *src) {
    if (!src || !src[0]) return;
    uint32_t i = 0u;
    while (i + 1u < kUsageCreatorBytes && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

inline void zeroStructBytes(void *dst, uint32_t bytes) {
    auto *p = static_cast<uint8_t *>(dst);
    for (uint32_t i = 0u; i < bytes; ++i) p[i] = 0u;
}

// Fixed-capacity FIFO-attributed per-PID GPU execution timer (zero heap allocation).
// Credits GPU busy intervals sequentially to the head-of-FIFO in-flight PID, matching
// FIFO ring execution order and self-healing on missed EOPs after kStaleDrainNs.
struct PidUsageTable {
    static constexpr uint32_t kFifoCap = 64u;
    static constexpr uint64_t kStaleDrainNs = 1500000000ull;

    PidUsageEntry entries[kMaxPidUsageEntries]{};
    uint64_t vramBytes[kMaxPidUsageEntries]{};
    uint64_t gfxSubmits[kMaxPidUsageEntries]{};
    uint64_t vcnSubmits[kMaxPidUsageEntries]{};
    uint64_t sdmaSubmits[kMaxPidUsageEntries]{};
    int32_t fifoPids[kFifoCap]{};
    uint32_t fifoHead = 0u;
    uint32_t fifoCount = 0u;
    uint64_t lastAccountNs = 0ull;
    uint64_t lastActivityNs = 0ull;
    uint64_t totalVcnSubmits = 0ull;
    uint64_t totalSdmaSubmits = 0ull;
    uint64_t lastVcnSubmitNs = 0ull;
    uint64_t lastSdmaSubmitNs = 0ull;

    inline int32_t findSlot(int32_t pid) const {
        for (uint32_t i = 0u; i < kMaxPidUsageEntries; ++i) {
            if (entries[i].pid == pid) return static_cast<int32_t>(i);
        }
        return -1;
    }

    inline int32_t ensureSlot(int32_t pid, const char *creator) {
        int32_t idx = findSlot(pid);
        if (idx >= 0) {
            if (creator && creator[0]) copyCreatorStr(entries[idx].creator, creator);
            return idx;
        }
        // Prefer an empty slot; otherwise evict the oldest idle slot (activeSubmits == 0).
        int32_t evict = -1;
        uint64_t oldestAbs = ~0ull;
        for (uint32_t i = 0u; i < kMaxPidUsageEntries; ++i) {
            if (entries[i].pid == 0) {
                evict = static_cast<int32_t>(i);
                break;
            }
            if (entries[i].activeSubmits == 0u && entries[i].lastSubmittedAbs < oldestAbs) {
                oldestAbs = entries[i].lastSubmittedAbs;
                evict = static_cast<int32_t>(i);
            }
        }
        if (evict < 0) return -1;
        entries[evict] = PidUsageEntry{};
        entries[evict].pid = pid;
        vramBytes[evict] = 0ull;
        gfxSubmits[evict] = 0ull;
        vcnSubmits[evict] = 0ull;
        sdmaSubmits[evict] = 0ull;
        if (creator && creator[0]) copyCreatorStr(entries[evict].creator, creator);
        return evict;
    }

    // Track per-PID VRAM delta (+bytes on alloc, -bytes on free) clamped at 0.
    inline void adjustVram(int32_t pid, const char *creator, int64_t deltaBytes) {
        if (pid <= 0 || deltaBytes == 0) return;
        const int32_t slot = deltaBytes > 0 ? ensureSlot(pid, creator) : findSlot(pid);
        if (slot < 0) return;
        if (deltaBytes > 0) {
            vramBytes[slot] += static_cast<uint64_t>(deltaBytes);
        } else {
            const uint64_t sub = static_cast<uint64_t>(-deltaBytes);
            vramBytes[slot] = (sub >= vramBytes[slot]) ? 0ull : (vramBytes[slot] - sub);
        }
    }

    // Track engine-specific submit count (ring: 0=compute, 1=gfx, 2=vcn, 3=sdma).
    inline void onEngineSubmit(int32_t pid, const char *creator, uint32_t ring,
                               uint64_t nowNs, uint64_t nowAbs) {
        if (ring == 2u) {
            totalVcnSubmits++;
            lastVcnSubmitNs = nowNs;
        } else if (ring == 3u) {
            totalSdmaSubmits++;
            lastSdmaSubmitNs = nowNs;
        }
        if (pid <= 0) return;
        const int32_t slot = ensureSlot(pid, creator);
        if (slot < 0) return;
        entries[slot].lastSubmittedAbs = nowAbs;
        if (ring == 2u) vcnSubmits[slot]++;
        else if (ring == 3u) sdmaSubmits[slot]++;
        else gfxSubmits[slot]++;
    }

    inline void creditHead(uint64_t nowNs) {
        if (fifoCount == 0u || lastAccountNs == 0ull || nowNs <= lastAccountNs) return;
        const uint64_t delta = nowNs - lastAccountNs;
        const int32_t headPid = fifoPids[fifoHead];
        const int32_t slot = findSlot(headPid);
        if (slot >= 0) {
            entries[slot].accumulatedGPUTimeNs += delta;
        }
        lastAccountNs = nowNs;
    }

    inline void popOne() {
        if (fifoCount == 0u) return;
        const int32_t pid = fifoPids[fifoHead];
        fifoHead = (fifoHead + 1u) % kFifoCap;
        --fifoCount;
        const int32_t slot = findSlot(pid);
        if (slot >= 0 && entries[slot].activeSubmits > 0u) {
            --entries[slot].activeSubmits;
        }
    }

    inline void onSubmit(int32_t pid, const char *creator, uint64_t nowNs, uint64_t nowAbs) {
        if (pid <= 0) return;
        creditHead(nowNs);
        const int32_t slot = ensureSlot(pid, creator);
        if (slot < 0) return;
        entries[slot].lastSubmittedAbs = nowAbs;
        if (fifoCount == kFifoCap) {
            popOne();
        }
        const uint32_t tail = (fifoHead + fifoCount) % kFifoCap;
        fifoPids[tail] = pid;
        ++fifoCount;
        ++entries[slot].activeSubmits;
        if (lastAccountNs == 0ull) lastAccountNs = nowNs;
        lastActivityNs = nowNs;
    }

    inline void onEop(uint32_t eopDelta, uint64_t nowNs) {
        if (eopDelta == 0u || fifoCount == 0u) return;
        creditHead(nowNs);
        const uint32_t pops = (eopDelta > fifoCount) ? fifoCount : eopDelta;
        for (uint32_t i = 0u; i < pops; ++i) {
            popOne();
        }
        if (fifoCount == 0u) {
            lastAccountNs = 0ull;
        }
        lastActivityNs = nowNs;
    }

    inline void onTick(uint64_t nowNs) {
        if (fifoCount == 0u) return;
        if (lastActivityNs > 0ull && nowNs > lastActivityNs &&
            (nowNs - lastActivityNs) >= kStaleDrainNs) {
            while (fifoCount > 0u) popOne();
            lastAccountNs = 0ull;
            return;
        }
        creditHead(nowNs);
    }

    inline void exportSnapshot(ClientUsageSnapshot &out) const {
        // Clear in place: value-initializing a ~5.6 KB temporary on the 16 KB XNU kernel stack wastes stack headroom.
        zeroStructBytes(&out, static_cast<uint32_t>(sizeof(ClientUsageSnapshot)));
        out.abiVersion = kUsageAbiVersion;
        out.structSize = sizeof(ClientUsageSnapshot);
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxPidUsageEntries && n < kMaxPidUsageEntries; ++i) {
            const PidUsageEntry &e = entries[i];
            if (e.pid <= 0 || e.creator[0] == '\0') continue;
            if (e.accumulatedGPUTimeNs == 0ull && e.lastSubmittedAbs == 0ull) continue;
            out.entries[n++] = e;
        }
        out.count = n;
    }

    inline void exportSnapshotV2(ClientUsageSnapshotV2 &out) const {
        // Clear in place: ClientUsageSnapshotV2 is ~7.7 KB and must never materialize as a kernel-stack temporary.
        zeroStructBytes(&out, static_cast<uint32_t>(sizeof(ClientUsageSnapshotV2)));
        out.abiVersion = kUsageAbiVersionV2;
        out.structSize = sizeof(ClientUsageSnapshotV2);
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxPidUsageEntries && n < kMaxPidUsageEntries; ++i) {
            const PidUsageEntry &e = entries[i];
            if (e.pid <= 0 || e.creator[0] == '\0') continue;
            if (e.accumulatedGPUTimeNs == 0ull && e.lastSubmittedAbs == 0ull && vramBytes[i] == 0ull)
                continue;
            PidUsageEntryV2 &dst = out.entries[n++];
            dst.pid = e.pid;
            dst.activeSubmits = e.activeSubmits;
            dst.accumulatedGPUTimeNs = e.accumulatedGPUTimeNs;
            dst.lastSubmittedAbs = e.lastSubmittedAbs;
            dst.vramBytes = vramBytes[i];
            dst.gfxSubmits = gfxSubmits[i];
            dst.vcnSubmits = vcnSubmits[i];
            dst.sdmaSubmits = sdmaSubmits[i];
            copyCreatorStr(dst.creator, e.creator);
        }
        out.count = n;
    }
};

} // namespace rn_accel_stats

#endif
