// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

// The table of one connection's mappings (RedNavi/va_maps.h): the lowest free slot, no overlap, and nothing in use from `top` on.
#include "va_maps.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static std::vector<VaMaps::Map> store;
static VaMaps fresh() { store.assign(VaMaps::kMax, {}); VaMaps m; m.map = store.data(); return m; }

int main() {
    uint32_t slot = 0;
    VaMaps m = fresh();
    for (uint32_t i = 0; i < 4; i++) { CHECK(m.place(i * 16, 16, &slot) && slot == i); m.set(slot, i * 16, 16, i + 1); }
    CHECK(m.top == 4);
    CHECK(!m.place(8, 16, &slot) && !m.place(0, 64, &slot) && !m.place(63, 1, &slot));      // overlaps
    m.clear(1);                                           // a hole: top stays, the hole is taken first
    CHECK(m.top == 4 && m.place(16, 16, &slot) && slot == 1);
    m.clear(3);                                           // the last one: top goes down
    CHECK(m.top == 3);
    m.clear(2);                                           // and past the hole
    CHECK(m.top == 1);
    m.clear(0);
    CHECK(m.top == 0 && m.place(0, 64, &slot) && slot == 0);

    // Full table, and a walk upwards that removes while it goes, as freeAll and BO_FREE do.
    for (uint32_t i = 0; i < VaMaps::kMax; i++) m.set(i, i * 16ull, 16, 1 + i % 2);
    CHECK(m.place(VaMaps::kMax * 16ull, 16, &slot) && slot == VaMaps::kMax);
    m.clear(100);
    CHECK(m.place(1600, 16, &slot) && slot == 100);
    uint32_t removed = 0;
    for (uint32_t i = 0; i < m.top; i++) if (m[i].used && m[i].handle == 2) { m.clear(i); removed++; }
    CHECK(removed == VaMaps::kMax / 2 && m.top == VaMaps::kMax - 1);
    for (uint32_t i = 0; i < m.top; i++) if (m[i].used) m.clear(i);
    CHECK(m.top == 0);
    for (const VaMaps::Map &e : store) CHECK(!e.used);

    // Random use against a sorted map of the ranges.
    m = fresh();
    std::map<uint64_t, uint64_t> ranges;                  // va -> size
    std::mt19937 rng(1);
    for (int step = 0; step < 200000; step++) {
        if (rng() % 100 < 52) {
            const uint64_t va = rng() % 20000, size = 1 + rng() % 64;
            auto next = ranges.lower_bound(va);
            bool clash = next != ranges.end() && next->first < va + size;
            if (next != ranges.begin()) { auto prev = std::prev(next); clash = clash || prev->first + prev->second > va; }
            CHECK(m.place(va, size, &slot) == !clash);
            if (clash) continue;
            uint32_t lowest = 0;
            while (store[lowest].used) lowest++;
            CHECK(slot == lowest);
            m.set(slot, va, size, 1);
            ranges[va] = size;
        } else if (m.top) {
            const uint32_t i = rng() % m.top;
            if (!m[i].used) continue;
            CHECK(ranges.erase(m[i].va) == 1);
            m.clear(i);
        }
        CHECK(!m.top || m[m.top - 1].used);
        if (step % 1000) continue;
        size_t used = 0;
        for (uint32_t i = 0; i < VaMaps::kMax; i++) if (store[i].used) { used++; CHECK(i < m.top); }
        CHECK(used == ranges.size());
    }
    printf("va_maps_test: ok\n");
}
