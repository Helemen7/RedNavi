// SPDX-License-Identifier: BSD-3-Clause
// Host unit test for Navi 33 idle GFXOFF refcount controller, SMU backoff recovery, and PPT validation.
#include "navi33_gfxoff.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace rn_navi33::power;

    // 1. Idle GFXOFF controller with hysteresis.
    GfxOffController gc{};
    gc.init(true, 100ull * 1000000ull);
    assert(gc.acquire() == GfxOffAction::None); // starts Disallowed
    gc.release(1000ull);
    assert(gc.tick(1000ull + 50ull * 1000000ull) == GfxOffAction::None); // before hysteresis
    assert(gc.tick(1000ull + 100ull * 1000000ull) == GfxOffAction::SendAllow);
    assert(gc.gfxoffAllowed && gc.allowCount == 1u);
    assert(gc.tick(1000ull + 200ull * 1000000ull) == GfxOffAction::None); // already allowed
    assert(gc.acquire() == GfxOffAction::SendDisallow);
    assert(!gc.gfxoffAllowed && gc.disallowCount == 1u);

    // 2. SMU exponential backoff recovery replaces permanent quarantine on transient timeout.
    SmuBackoff sb{};
    assert(sb.mayRetry(0));
    sb.recordTimeout(1000ull);
    assert(!sb.hardQuarantined);
    assert(!sb.mayRetry(1000ull + 1000ull * 1000000ull)); // 1s < 2s backoff
    assert(sb.mayRetry(1000ull + 2000ull * 1000000ull));  // >= 2s backoff
    sb.recordSuccess();
    assert(sb.consecutiveTimeouts == 0u && sb.recoveries == 1u);
    for (uint32_t i = 0; i < SmuBackoff::kHardQuarantineFailures; i++) {
        sb.recordTimeout(1000ull + static_cast<uint64_t>(i) * 1000000000ull);
    }
    assert(sb.hardQuarantined && !sb.mayRetry(1000000000000ull));

    // 3. PPT power limit validation against RX 7600 165 W baseline.
    uint32_t applied = 0;
    assert(!validatePptLimitW(0u, 165u));
    assert(!validatePptLimitW(40u, 165u));  // below 50% (82W)
    assert(!validatePptLimitW(250u, 165u)); // above 115% (189W)
    assert(validatePptLimitW(150u, 165u, &applied) && applied == 150u);
    assert(validatePptLimitW(185u, 165u, &applied) && applied == 185u);

    std::puts("navi33_gfxoff_test: ok");
    return 0;
}
