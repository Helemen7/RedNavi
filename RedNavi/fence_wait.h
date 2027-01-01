// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

#pragma once
#include <stdint.h>

// The pauses between two looks at a fence, in microseconds: step 0 is the first one. 0 when the short ones are used up; the caller then sleeps 1 ms at a time.
// IODelay keeps the CPU busy below 10 us and puts the thread to sleep from there on (XNU, ml_delay_should_spin), so only the 2 and 5 us steps cost their full time in CPU:
//   16 x 2 us (up to 32 us), 8 x 5 us (72 us), 12 x 12 us (216 us), 40 x 15 us (816 us), 50 x 25 us (2066 us).
// Short jobs stay in the busy part: an empty dispatch takes about 50 us from commit to completion on an RX 7600. No step may lie just below 10 us, where it would be busy.
// The end matters: jobs of 1 to 2 ms are common, and at 992 us they slept a whole millisecond or more. Geekbench 7 on the RX 7800 XT: 101000 with 992 us, 110700 with 2042 us.
// The host test is tests/host/fence_wait_test.cpp.
static constexpr uint32_t kFenceWaitSteps = 126;
static inline uint32_t rn_fence_wait_us(uint32_t step) {
    if (step < 16) return 2;
    if (step < 24) return 5;
    if (step < 36) return 12;
    if (step < 76) return 15;
    return step < kFenceWaitSteps ? 25 : 0;
}

// When the job of a longer wait ended, in us from the first look: after `from`, the last look that found it running, and by `to`, the one that found it done.
struct FenceWaitEnd {
    uint32_t from {0}, to {0};
    bool near(const FenceWaitEnd &o) const { return from <= o.to + 6 && o.from <= to + 6; }
};

// The last two longer waits of a connection. A program that waits for one job after the other often waits for the same time again; a sleep of 12 us, about 14.5 in fact, would then
// miss the end of the job by the same amount every time. Waits that end in the busy part do not count.
struct FenceWaitHistory {
    FenceWaitEnd last, before;
    // A thread that is woken late leaves an end known only to within that time. Such an end would agree with nearly any other and have the next wait look all through it: not noted.
    void note(const FenceWaitEnd &e) { if (e.to > 72 && e.to - e.from <= 32) { before = last; last = e; } }
    FenceWaitEnd guess() const { return before.to && last.near(before) ? last : FenceWaitEnd(); }     // to == 0: the two do not agree
};

// One wait. With a guess the sleeps end 4 us before it and the fence is looked at every 3 us from there until 10 us after it. That costs up to 25 us of CPU, 35 when the guess is
// wrong, and 45 the first time, when it comes from two sleeps. These pauses are extra, the steps go on afterwards where they were.
struct FenceWait {
    uint64_t startNs {0};
    uint32_t steps {0}, looked {0};
    FenceWaitEnd guess;
    // The next pause in us after a look `elapsed` us into the wait; 0 when the short steps are used up.
    uint32_t pause(uint32_t elapsed) {
        looked = elapsed;
        const uint32_t us = rn_fence_wait_us(steps);
        if (guess.to && us >= 12) {
            const uint32_t from = guess.from > 4 ? guess.from - 4 : 0;
            if (elapsed >= from && elapsed < guess.to + 10) return 3;
            if (elapsed < from && elapsed + us + 3 > from) return from - elapsed >= 15 ? from - elapsed - 3 : 5;     // the sleep ends about 3 us late
        }
        if (us) steps++;
        return us;
    }
    FenceWaitEnd end(uint32_t elapsed) const { return {looked, elapsed}; }
};
