// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

// The pauses of the fence poll (RedNavi/fence_wait.h): how long they are busy, where they end, that none is just below the 10 us from which IODelay sleeps, and what a wait
// gains from the two before it.
#include "fence_wait.h"
#include <cstdio>
#include <initializer_list>

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

struct Result { uint32_t late, busy; bool clear; };
// One wait for a job that ends after `job` us, on a clock where a sleep takes 2 us longer than asked for.
// `slept` us more for the sleep during which the job ends: a busy machine.
static Result wait(FenceWaitHistory &h, uint32_t job, uint32_t slept = 0) {
    FenceWait w;
    w.guess = h.guess();
    Result r {0, 0, true};
    uint32_t now = 0;
    while (now < job) {
        const uint32_t us = w.pause(now);
        if (!us) { r.clear = false; break; }                                                    // the 1 ms sleeps: no job here is that long
        r.clear = r.clear && (us <= 5 || us >= 12);
        if (us < 10) r.busy += us;
        now += us < 10 ? us : us + 2;
        if (us >= 10 && now >= job) now += slept;
    }
    h.note(w.end(now));
    r.late = now - job;
    return r;
}

static void guesses() {
    bool clear = true, onTime = true, cheap = true, same = true;
    for (uint32_t job = 100; job <= 1000; job++) {
        FenceWaitHistory h, none;
        const Result plain = wait(none, job);
        wait(h, job);
        const Result second = wait(h, job);
        wait(h, job);                                                                           // the first guess comes from two sleeps, the next ones from close looks
        same = same && second.late == plain.late && second.busy == plain.busy;                  // one wait is no guess yet
        for (int i = 0; i < 4; i++) {
            const Result r = wait(h, job + (i & 1));
            clear = clear && r.clear; onTime = onTime && r.late <= 3; cheap = cheap && r.busy <= plain.busy + 24;
        }
        for (const uint32_t other : {job / 2 + 40, job * 2}) {                                  // a job of another length: no great harm, and it ends the guess
            FenceWaitHistory g = h, no;
            const Result alone = wait(no, other), r = wait(g, other);
            clear = clear && r.clear; cheap = cheap && r.busy <= alone.busy + 35 && r.late <= 27;
            if (other > 90 && (other > job + 40 || other + 40 < job)) same = same && !g.guess().to;
        }
    }
    check("a guess leads to no pause close to the 10 us limit", clear);
    check("a job of the same length is seen within 3 us", onTime);
    check("a guess costs little CPU, right or wrong", cheap);
    check("no guess from one wait or from two that differ", same);
    bool woken = true;
    for (uint32_t job = 100; job <= 1000; job++) {                                              // woken 200 us late once, then a job that ends inside that time
        for (const uint32_t longer : {0u, 60u, 180u}) {
            FenceWaitHistory g, no;
            wait(g, job);
            wait(g, job, 200);
            woken = woken && wait(g, job + longer).busy <= wait(no, job + longer).busy + 45;
        }
    }
    check("a sleep that ends 200 us late costs the next waits no CPU", woken);
    FenceWaitHistory h;
    h.note({45, 50}); h.note({46, 51});
    check("short waits are not counted", !h.guess().to);
}

int main() {
    guesses();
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
