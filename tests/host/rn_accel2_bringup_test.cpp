// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for RedNaviAccel2 display bring-up scheduling (rn_accel2_bringup.h).

#include "rn_accel2_bringup.h"

#include <cstdio>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

int main() {
    // 1. Framebuffer attaches BEFORE RedNaviAccel2::start() (Navi 33 rematch order).
    {
        rn_accel2::BringUpState st {};
        st.noteHeadRegistered(0);
        check(!st.trySchedule(false), "must not schedule before accelerator start()");
        st.markStarted();
        check(st.trySchedule(false), "must schedule immediately once started with head 0");
        check(!st.trySchedule(false), "must not double-schedule while pending");
        const uint32_t pending = st.beginRun();
        check(pending == 1u, "head 0 must be pending on first run");
        check(!st.finishRun(pending, false), "no follow-up pass once head 0 completes");
        check(!st.needsWork(false), "no remaining work after head 0 completes");
    }

    // 2. RedNaviAccel2::start() runs BEFORE createDisplayPipe() / rnFindFramebuffer().
    {
        rn_accel2::BringUpState st {};
        st.markStarted();
        check(!st.trySchedule(false), "display card waits until a framebuffer is discovered");
        st.noteHeadRegistered(0);
        check(st.trySchedule(false), "schedules as soon as head 0 is registered");
        const uint32_t pending = st.beginRun();
        check(pending == 1u, "head 0 pending");
        // Head 1 arrives concurrently while head 0 bring-up is in flight.
        st.noteHeadRegistered(1);
        check(!st.trySchedule(false), "must not schedule concurrently while running");
        const bool more = st.finishRun(pending, false);
        check(more, "finishRun must re-arm when head 1 arrived during head 0 bring-up");
        const uint32_t pending2 = st.beginRun();
        check(pending2 == (1u << 1), "second pass only powers on head 1");
        check(!st.finishRun(pending2, false), "idle once head 1 completes");
    }

    // 3. Second head arrives AFTER initial bring-up already finished.
    {
        rn_accel2::BringUpState st {};
        st.markStarted();
        st.noteHeadRegistered(0);
        check(st.trySchedule(false), "initial schedule");
        const uint32_t p0 = st.beginRun();
        check(!st.finishRun(p0, false), "initial finish");
        st.noteHeadRegistered(1);
        check(st.trySchedule(false), "late head 1 must still trigger bring-up");
        const uint32_t p1 = st.beginRun();
        check(p1 == (1u << 1), "late pass brings up head 1 only");
        check(!st.finishRun(p1, false), "done after late head 1");
    }

    // 4. Headless card runs base bring-up once without any framebuffer.
    {
        rn_accel2::BringUpState st {};
        st.markStarted();
        check(st.trySchedule(true), "headless card schedules base bring-up");
        const uint32_t pending = st.beginRun();
        check(pending == 0u, "headless card has no heads to power on");
        check(!st.finishRun(0u, true), "headless card completes after one pass");
        check(!st.trySchedule(true), "headless card does not re-run");
    }

    if (failures) {
        std::printf("rn_accel2_bringup_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("rn_accel2_bringup_test: ok\n");
    return 0;
}
