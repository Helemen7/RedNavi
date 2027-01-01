// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 RedNavi contributors

#pragma once
#include <stdint.h>

// What is mapped in one connection's address space. A mapping keeps its slot until it is removed; new ones take the lowest free slot. Every slot from `top` on is free, so
// a walk ends there: over all 65536 slots it took 30 to 44 us however few were in use, in every VA_MAP and BO_FREE (timed in a program with the same table).
// No locking: the caller holds the connection's lock. The host test is tests/host/va_maps_test.cpp.
struct VaMaps {
    struct Map { uint64_t va; uint64_t size; uint32_t handle; bool used; };
    static constexpr uint32_t kMax = 65536;
    Map *map {nullptr};                                   // kMax entries, zeroed, the caller's memory
    uint32_t top {0};

    Map &operator[](uint32_t i) { return map[i]; }
    const Map &operator[](uint32_t i) const { return map[i]; }

    // The slot for a new mapping, kMax when all are taken; false when the range overlaps a mapping.
    bool place(uint64_t va, uint64_t size, uint32_t *slot) const {
        *slot = kMax;
        for (uint32_t i = 0; i < top; i++) {
            if (!map[i].used) { if (*slot == kMax) *slot = i; continue; }
            if (va < map[i].va + map[i].size && map[i].va < va + size) return false;
        }
        if (*slot == kMax) *slot = top;                   // kMax when the table is full
        return true;
    }
    void set(uint32_t slot, uint64_t va, uint64_t size, uint32_t handle) {
        map[slot] = {va, size, handle, true};
        if (slot >= top) top = slot + 1;
    }
    void clear(uint32_t slot) {
        map[slot].used = false;
        while (top && !map[top - 1].used) top--;
    }
};
