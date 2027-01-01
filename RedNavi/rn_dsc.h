// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Display Stream Compression on DCN 3.2 for one pipe and one DSC engine: whether the monitor can decode it, and what the plane has to know. The registers of
// the engine and the picture parameter sets are in rn_dsc_tables.h. For the kext and tests/host/dp_stream_test.cpp.
#ifndef RN_DSC_H
#define RN_DSC_H

#include <stdint.h>
#include "rn_dsc_tables.h"

namespace rn_dsc {

inline const Setup *find(unsigned width, unsigned height, unsigned bpc) {
    for (const Setup &s : kSetups) if (s.width == width && s.height == height && s.bpc == bpc) return &s;
    return nullptr;
}

// DPCD 60h..6Fh and 90h of the monitor: DSC 1.2, four slices a line, 13 bits of line buffer, block prediction, RGB, the depth, FEC.
inline bool sinkOk(const uint8_t c[16], uint8_t fec, unsigned bpc) {
    const unsigned line = c[5] & 15u;                            // 0: 9 bits ... 7: 16 bits, 8: 8 bits
    return (c[0] & 1u) && (c[1] & 15u) == 1 && (c[1] >> 4) >= 2 && (c[4] & 8u) && line >= 4 && line <= 7 && (c[6] & 1u) && (c[9] & 1u) &&
           (c[10] & (bpc == 10 ? 4u : 2u)) && (fec & 1u);
}

// HUBPREQ_DST_AFTER_SCALER: how long before the picture a pixel leaves the plane (dml32_CalculatePrefetchSchedule), whole lines in
// 18:16 and the rest in cycles of the 100 MHz reference clock. 110 pixels are the pipe itself, as Linux has them at 594 MHz.
inline uint32_t dstAfterScaler(const Setup &s, uint32_t hactive, uint32_t htotal, uint32_t pclkKhz) {
    if (!hactive || !htotal || !pclkKhz) return 0;
    const uint32_t px = s.delay + (htotal - hactive) * ((s.delay + hactive - 1) / hactive) + 110;
    return ((px / htotal) << 16) | static_cast<uint32_t>(static_cast<uint64_t>(px % htotal) * 100000 / pclkKhz);
}

}

#endif
