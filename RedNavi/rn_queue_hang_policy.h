#ifndef REDNAVI_RN_QUEUE_HANG_POLICY_H
#define REDNAVI_RN_QUEUE_HANG_POLICY_H
// SPDX-License-Identifier: BSD-3-Clause
//
// What to do with a queue that stopped making progress.
//
// Navi 32 keeps its existing watchdog reset. On Navi 33 a stalled fence does
// not prove the engine has stopped fetching or writing memory. The watchdog
// reports a timeout. A separate administrator diagnostic can remap a drained
// MES compute queue.
//
// Pure policy: no MMIO, no locks, no allocation, no knowledge of the driver
// types. The kernel only applies what this file decides, and the tests here
// decide it without a card.
#include <stdint.h>

namespace rn_queue_hang {

enum class Card : uint8_t {
    Navi32,
    Navi33,
};

enum class Action : uint8_t {
    ResetLegacyQueue,
    ReportTimeout,
};

struct Input {
    Card card = Card::Navi32;
    bool optInNavi33Reset = false;
};

inline Action inspect(const Input &i) {
    if (i.card == Card::Navi33)
        return i.optInNavi33Reset ? Action::ResetLegacyQueue : Action::ReportTimeout;
    return Action::ResetLegacyQueue;
}

// Snapshot of the first unfinished GPU work item observed during a syncobj wait.
struct PendingWork {
    uint32_t ring = 0u;
    uint32_t seq = 0u;
    uint32_t owner = 0u;
    uint32_t fence = 0u;
    bool hasWork = false;
    bool hasFence = false;  // true when `fence` is directly read from the local fence page
};

// Tracks whether a syncobj wait has made zero GPU fence progress for at least `hangMs`
// across a single long wait OR consecutive retries on the same pending work (e.g. an 8s
// submit wait followed by a 1s recovery wait). Pure policy: no locks, no allocation.
struct SyncStallTracker {
    uint32_t ring = 0u;
    uint32_t seq = 0u;
    uint32_t owner = 0u;
    uint32_t fence = 0u;
    uint64_t sinceNs = 0u;
    bool active = false;
    bool reported = false;

    void reset() {
        ring = seq = owner = fence = 0u;
        sinceNs = 0u;
        active = false;
        reported = false;
    }

    bool checkStalled(const PendingWork &w, uint64_t nowNs, uint32_t hangMs) {
        if (!w.hasWork || hangMs == 0u) {
            reset();
            return false;
        }
        const bool same = active && ring == w.ring && seq == w.seq &&
                          owner == w.owner && (!w.hasFence || fence == w.fence);
        if (!same) {
            ring = w.ring;
            seq = w.seq;
            owner = w.owner;
            fence = w.fence;
            sinceNs = nowNs;
            active = true;
            reported = false;
            return false;
        }
        if (reported) return false;
        const uint64_t elapsedMs = nowNs >= sinceNs ? (nowNs - sinceNs) / 1000000ull : 0ull;
        if (elapsedMs >= hangMs) {
            reported = true;
            return true;
        }
        return false;
    }
};

}  // namespace rn_queue_hang
#endif
