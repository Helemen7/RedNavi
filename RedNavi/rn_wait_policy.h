// SPDX-License-Identifier: BSD-3-Clause
// Hybrid microsecond-then-millisecond wait policy for GPU fence waits.
// Pure header with no IOKit/kernel dependencies so host tests can verify
// every phase transition and timeout boundary directly.
#pragma once

#include <stdint.h>

namespace rn_wait {

enum class Action : uint8_t {
    DoneTimeout,    // elapsedNs >= timeoutNs
    SpinUs,         // short IODelay(durationUs) burst
    SleepUs,        // sub-millisecond sleep (IOLockSleepDeadline)
    SleepMs1,       // 1 ms sleep (IOLockSleepDeadline or IOSleep(1))
};

struct Step {
    Action action;
    uint32_t durationUs;
};

constexpr uint64_t kSpinCutoffNs   = 800000ull;   // 0..800 us: short busy-wait bursts
constexpr uint64_t kSubMsCutoffNs  = 8000000ull;  // 800 us..8 ms: sub-ms sleep steps
constexpr uint32_t kSpinStepUs     = 10u;         // 10 us IODelay step
constexpr uint32_t kSubMsStepUs    = 100u;        // 100 us sub-ms sleep step
constexpr uint32_t kFallbackStepUs = 1000u;       // 1 ms sleep step

inline Step nextStep(uint64_t elapsedNs, uint64_t timeoutNs, bool fastWait) {
    if (elapsedNs >= timeoutNs) return {Action::DoneTimeout, 0u};
    const uint64_t remNs = timeoutNs - elapsedNs;
    if (!fastWait) return {Action::SleepMs1, kFallbackStepUs};
    if (elapsedNs < kSpinCutoffNs) {
        const uint64_t remUs = (remNs + 999ull) / 1000ull;
        const uint32_t step = remUs < kSpinStepUs ? static_cast<uint32_t>(remUs) : kSpinStepUs;
        return {Action::SpinUs, step ? step : 1u};
    }
    if (elapsedNs < kSubMsCutoffNs) {
        const uint64_t remUs = (remNs + 999ull) / 1000ull;
        const uint32_t step = remUs < kSubMsStepUs ? static_cast<uint32_t>(remUs) : kSubMsStepUs;
        return {Action::SleepUs, step ? step : 1u};
    }
    return {Action::SleepMs1, kFallbackStepUs};
}

} // namespace rn_wait
