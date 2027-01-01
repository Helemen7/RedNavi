// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The VMID choice (RedNavi/vmid_sched.h) with programs that always have work in flight: everyone gets a turn, and no VMID changes hands under running work.
#include "vmid_sched.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static constexpr uint32_t N = 7;

// `busy` programs keep up to two jobs of 20 ms in flight each, one more (the last) submits a short job every 16 ms. Returns the longest wait of any submit in ms.
static int run(int busy, bool fair) {
    VmSlot slot[N + 1] {};
    const int spaces = busy + 1;
    int bound[64] {}, end[64][2] {}, waited[64] {}, next[64] {}, jobs[64] {}, worst = 0;
    uint64_t tick = 0;
    for (int t = 0; t < 20000; t++)
        for (int s = 1; s <= spaces; s++) {
            const bool desktop = s == spaces;
            auto idle = [&](int o) { return end[o][0] <= t && end[o][1] <= t; };
            int *free = end[s][0] <= t ? &end[s][0] : end[s][1] <= t ? &end[s][1] : nullptr;
            if (!free || next[s] > t) continue;
            const int v = vmidPick(slot, N, s, bound[s], fair && waited[s] >= 2, idle);
            if (v < 0) { if (++waited[s] > worst) worst = waited[s]; continue; }
            if (v != bound[s]) {
                const int o = slot[v].space;
                if (o) { CHECK(idle(o)); CHECK(bound[o] == v); bound[o] = 0; }
                slot[v].space = s; bound[s] = v;
            }
            for (uint32_t i = 1; i <= N; i++) CHECK(slot[i].heir != s);
            slot[v].lastUse = ++tick; waited[s] = 0; jobs[s]++;
            *free = t + (desktop ? 1 : 20); next[s] = desktop ? t + 16 : t;
        }
    for (int s = 1; s <= spaces; s++) if (fair) CHECK(jobs[s] > 20);
    return worst;
}

int main() {
    CHECK(run(6, true) == 0);                    // enough for all: nobody waits
    CHECK(run(8, false) > 10000);                // the fault: without reservations somebody never gets a turn
    const int loads[] = {7, 8, 16, 32};
    for (int busy : loads) { const int w = run(busy, true); printf("%d busy programs: longest wait %d ms\n", busy, w); CHECK(w < 1000); }
    VmSlot slot[N + 1] {};
    for (uint32_t i = 1; i <= N; i++) slot[i] = {static_cast<int>(i), 0, i, 0};
    auto never = [](int) { return false; };
    CHECK(vmidPick(slot, N, 9, 0, true, never) == -1 && slot[1].heir == 9);          // the one used longest ago
    CHECK(vmidPick(slot, N, 9, 0, true, never) == -1 && slot[2].heir == 0);          // one reservation at a time
    CHECK(vmidPick(slot, N, 1, 1, false, never) == -1 && vmidPick(slot, N, 2, 2, false, never) == 2);
    slot[1].pins = 1;
    CHECK(vmidPick(slot, N, 9, 0, true, [](int) { return true; }) == 2);             // a pinned one is not taken
    vmidUnreserve(slot, N, 9);
    CHECK(vmidPick(slot, N, 1, 1, false, never) == 1);
    printf("vmid_sched_test: ok\n");
    return 0;
}
