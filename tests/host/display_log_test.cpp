// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
#undef NDEBUG
#include "display_log.h"
#include <cassert>
#include <cstring>
#include <string>

int main() {
    static rn_display_log::Misses m;
    char t[4096];
    m.text(t, sizeof(t));
    assert(!*t);
    const char other[] = "FIFO";                                               // the same name from another address
    m.add("FIFO", 10, 0x1e);
    m.add("OTG", 11, 1);
    m.add(other, 12, 0x1f);
    m.text(t, sizeof(t));
    assert(std::string(t) == "2x FIFO, last at 12 ms: 0000001f; 1x OTG, last at 11 ms: 00000001; ");
    static char names[40][8];
    for (int i = 0; i < 40; i++) { snprintf(names[i], sizeof(names[i]), "n%d", i); m.add(names[i], 1, 0); }
    assert(m.used == rn_display_log::Misses::names && m.unnamed == 10);
    m.add("OTG", 13, 2);                                                        // a name that is there still counts
    assert(m.list[1].count == 2 && m.unnamed == 10);

    static rn_display_log::Timeline l;
    l.text(t, sizeof(t));
    assert(!*t);
    for (uint32_t i = 0; i < 100; i++) l.add("step", i, i);
    l.text(t, sizeof(t));
    assert(std::string(t).rfind("36 step 24; 37 step 25; ", 0) == 0 && std::string(t).find("99 step 63; ") != std::string::npos);
    for (size_t size = 1; size < 60; size++) {                                  // any size: ended, inside, whole entries
        memset(t, 'x', sizeof(t));
        l.text(t, size);
        const size_t n = strlen(t);
        assert(n < size && t[size] == 'x' && (n == 0 || t[n - 2] == ';'));
    }
    l.count = 0xffffffffu;                                                      // the counter wraps after four billion moments: still inside the list
    l.add("last", 1, 1); l.add("first", 2, 2);
    l.text(t, sizeof(t));
    assert(std::string(t).find("2 first 2; ") != std::string::npos);
    puts("display_log_test: ok");
}
