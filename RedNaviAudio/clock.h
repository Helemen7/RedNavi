// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// When the ring buffer started over, from positions the controller reports: they move in bursts of some frames, CoreAudio wants an even clock.
#pragma once
#include <math.h>
#include <stdint.h>

struct RingClock {
    double sample, host;       // frame number of the last start of the ring, and its time in ticks
    double perFrame, nominal;  // ticks
    double period;             // frames in the ring
    unsigned seen;

    void start(double ticksPerFrame, double frames, uint64_t position, uint64_t now) {
        perFrame = nominal = ticksPerFrame;
        period = frames;
        sample = 0;
        host = static_cast<double>(now) - static_cast<double>(position) * ticksPerFrame;
        seen = 0;
    }
    void update(uint64_t position, uint64_t now) {
        const double begin = static_cast<double>(now) - static_cast<double>(position) * perFrame, turn = period * perFrame;
        const double turns = floor((begin - host) / turn + 0.5);
        if (turns < 1) return;                               // still in the same turn: a stamp that was handed out never changes
        const double expected = host + turns * turn, error = begin - expected;
        seen++;
        const double gain = seen < 8 ? 0.5 : 0.1;
        host = expected + error * gain;
        sample += turns * period;
        perFrame += error / (turns * period) * (seen < 8 ? 0.1 : 0.01);
        const double limit = nominal * 0.002;
        perFrame = fmin(nominal + limit, fmax(nominal - limit, perFrame));
    }
};
