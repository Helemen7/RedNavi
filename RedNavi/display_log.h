// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// What the driver keeps about its screens for a person to read later: which waits ran out, by name, and what happened when.
// Fixed memory and no locking: the caller serializes. Names are string literals, kept by pointer.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif
#include <string.h>

namespace rn_display_log {
// Moves `at` past an entry of n characters snprintf just wrote there. One that did not fit is taken off again, so a text never ends inside a number.
inline bool kept_whole(char *out, size_t size, size_t &at, int n) {
    if (n < 0 || static_cast<size_t>(n) >= size - at) { out[at] = 0; return false; }
    at += static_cast<size_t>(n);
    return true;
}

struct Misses {
    static constexpr uint32_t names = 32;
    struct Miss { const char *what; uint32_t count, ms, value; } list[names];
    uint32_t used, unnamed;                                   // unnamed: misses that found the list full
    void add(const char *what, uint32_t ms, uint32_t value) {
        uint32_t i = 0;
        while (i < used && strcmp(list[i].what, what)) i++;
        if (i == names) { unnamed++; return; }
        if (i == used) list[used++] = {what, 0, 0, 0};
        list[i].count++;
        list[i].ms = ms;
        list[i].value = value;
    }
    void text(char *out, size_t size) const {
        size_t at = 0;
        out[0] = 0;
        for (uint32_t i = 0; i < used; i++) {
            const Miss &m = list[i];
            if (!kept_whole(out, size, at, snprintf(out + at, size - at, "%ux %s, last at %u ms: %08x; ", m.count, m.what, m.ms, m.value))) return;
        }
        if (unnamed) kept_whole(out, size, at, snprintf(out + at, size - at, "%ux others; ", unnamed));
    }
};

// The last `kept` moments, oldest first.
struct Timeline {
    static constexpr uint32_t kept = 64;
    struct Moment { const char *what; uint32_t ms, value; } list[kept];
    uint32_t count;
    void add(const char *what, uint32_t ms, uint32_t value) { list[count++ % kept] = {what, ms, value}; }
    void text(char *out, size_t size) const {
        size_t at = 0;
        out[0] = 0;
        for (uint32_t i = count > kept ? count - kept : 0; i < count; i++) {
            const Moment &m = list[i % kept];
            if (!kept_whole(out, size, at, snprintf(out + at, size - at, "%u %s %x; ", m.ms, m.what, m.value))) return;
        }
    }
};
} // namespace rn_display_log
