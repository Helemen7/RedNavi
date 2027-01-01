// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

#pragma once
#include <stdint.h>

// The pauses between two looks at a fence, in microseconds: step 0 is the first one. 0 when the short ones are used up; the caller then sleeps 1 ms at a time.
// IODelay keeps the CPU busy below 10 us and puts the thread to sleep from there on (XNU, ml_delay_should_spin), so only the 2 and 5 us steps cost their full time in CPU:
//   16 x 2 us (up to 32 us), 8 x 5 us (72 us), 12 x 12 us (216 us), 40 x 15 us (816 us), 50 x 25 us (2066 us).
// Short jobs stay in the busy part: an empty dispatch takes about 58 us from commit to completion on an RX 7600. No step may lie just below 10 us, where it would be busy.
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
