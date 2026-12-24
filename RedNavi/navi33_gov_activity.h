// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#ifndef REDNAVI_NAVI33_GOV_ACTIVITY_H
#define REDNAVI_NAVI33_GOV_ACTIVITY_H

#include "navi33_gfxoff.h"
#include "navi33_smu_governor.h"
#include "rn_accel_perf_stats.h"
#include "rn_sync_order.h"

namespace rn_navi33 { namespace smu_governor {

constexpr bool tracksCp(uint32_t ring) {
    return ring == rn_sync_order::kRingCompute || ring == rn_sync_order::kRingGfx;
}

// Protected by govStatLock. queueLock serializes begin -> doorbell -> finish,
// but the IRQ handler and timer can run anywhere in that interval. Only CP
// submissions (compute and graphics) generate the EOPs counted here.
struct Activity {
    rn_accel_stats::PidUsageTable usage{};
    power::GfxOffController gfxOff{};
    Sample period{};
    uint64_t lastTickNs = 0;
    uint32_t inFlight = 0;
    uint64_t busySinceNs = 0;
    uint64_t postingNs = 0;
    uint64_t earlyEopNs = 0;
    uint32_t earlyEops = 0;
    uint32_t idleCorrections = 0;

    power::GfxOffAction begin(uint64_t nowNs) {
        postingNs = nowNs;
        return gfxOff.acquire();
    }

    void finish(bool success, uint32_t dwords, int32_t pid, const char *creator,
                uint64_t nowNs, uint64_t nowAbs) {
        const uint64_t start = postingNs;
        const uint64_t early = earlyEopNs;
        postingNs = earlyEopNs = 0;
        if (!success) {
            gfxOff.release(nowNs);
            return;
        }
        ++period.submits;
        period.submitDwords += dwords;
        // A tick may already have sampled part of this interval. Do not
        // charge it twice, or charge time spent waiting on a full ring.
        const uint64_t since = start > lastTickNs ? start : lastTickNs;
        if (inFlight++ == 0) busySinceNs = since;
        usage.onSubmit(pid, creator, since, nowAbs);
        if (early) {
            ++earlyEops;
            complete(1, early > since ? early : since);
        }
    }

    void complete(uint32_t count, uint64_t nowNs) {
        // At most one additional EOP can belong to the post in progress.
        // Never carry excess completions across a failed post or into the next one.
        if (count > inFlight && postingNs && !earlyEopNs) earlyEopNs = nowNs;
        const uint32_t done = count < inFlight ? count : inFlight;
        if (!done) return;
        period.eops += done;
        inFlight -= done;
        usage.onEop(done, nowNs);
        gfxOff.release(nowNs, done);
        if (!inFlight) {
            chargeBusy(nowNs);
            busySinceNs = 0;
            if (postingNs) postingNs = nowNs; // older work covered the overlap
        }
    }

    // Continuous activity warrants checking fences, never assuming completion.
    // New frames must not postpone the check indefinitely.
    bool needsFenceCheck(uint64_t nowNs) const {
        return inFlight && nowNs >= busySinceNs && nowNs - busySinceNs >= 100000000ull;
    }

    // Caller holds queueLock and has verified every client's completion fences.
    void reconcileIdle(uint64_t nowNs) {
        if (!inFlight || postingNs) return;
        ++idleCorrections;
        chargeBusy(nowNs);
        gfxOff.release(nowNs, inFlight);
        busySinceNs = 0;
        inFlight = 0;
        usage.onEop(usage.fifoCount, nowNs);
    }

    void chargeBusy(uint64_t nowNs) {
        const uint64_t since = busySinceNs > lastTickNs ? busySinceNs : lastTickNs;
        if (nowNs > since) period.busyNs += nowNs - since;
    }

    Sample sample(uint64_t nowNs) {
        period.dtNs = lastTickNs && nowNs > lastTickNs ? nowNs - lastTickNs : kTickMs * 1000000ull;
        if (inFlight) chargeBusy(nowNs);
        lastTickNs = nowNs;
        usage.creditHead(nowNs);
        const Sample out = period;
        period = Sample{};
        return out;
    }
};

}} // namespace rn_navi33::smu_governor
#endif
