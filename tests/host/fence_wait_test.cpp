// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

// The pauses of the fence poll (RedNavi/fence_wait.h): how long they are busy, where they end, and that none is just below the 10 us from which IODelay sleeps.
#include "fence_wait.h"
#include <cstdio>

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

int main() {
    uint32_t total = 0, busy = 0, last = 0;
    bool grows = true, clear = true;
    for (uint32_t i = 0; i < kFenceWaitSteps; i++) {
        const uint32_t us = rn_fence_wait_us(i);
        grows = grows && us && us >= last;
        clear = clear && (us <= 5 || us >= 12);
        if (us < 10) { check("the busy steps come first", busy == total); busy += us; }
        total += us;
        last = us;
    }
    check("no step is zero or shorter than the one before", grows);
    check("no step is close to the 10 us limit", clear);
    check("72 us busy", busy == 72);
    check("2066 us before the 1 ms sleeps", total == 2066);
    check("then the 1 ms sleeps", rn_fence_wait_us(kFenceWaitSteps) == 0 && rn_fence_wait_us(~0u) == 0);
    if (!failures) printf("fence_wait_test: ok\n");
    return failures != 0;
}
