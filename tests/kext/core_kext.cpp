// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// Compiled with the flags of the kexts and linked into none: core.h and wait.h of compat/include/rn have to build against the kernel headers, not only on the host.
#include <libkern/c++/OSString.h>
#include <rn/core.h>
#include <rn/wait.h>

struct CoreState { uint32_t n; };

uint32_t rn_core_kext_check(rn::Locked<CoreState> &state);
uint32_t rn_core_kext_check(rn::Locked<CoreState> &state) {
    if (const auto ready = state.init(); !ready) return 0;
    auto text = rn::Ref<OSString>::adopt(OSString::withCString("core"));
    auto made = rn::Buffer<uint32_t>::make(4);
    if (!text || !made) return 0;
    auto guard = state.lock();
    rn::Defer count([&] { guard->n++; });
    const auto part = made.value().span().slice(1, 2);
    return part ? part.value()[0] + text->getLength() : 0;
}

rn::Result<uint32_t> rn_wait_kext_check(const uint32_t &word);
rn::Result<uint32_t> rn_wait_kext_check(const uint32_t &word) {
    return rn::waitBits<rn::SleepClock>(1, [&] { return word; }, 1, 1);
}
