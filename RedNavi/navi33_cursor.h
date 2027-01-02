// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 HiDPI hardware cursor geometry, register packing, and
// multi-pipe offset contract (supports 64x64, 128x128, and 256x256 ARGB8888).
// Offsets and bitfields match Linux v6.12 dcn_3_2_1_offset.h, dcn_3_2_1_sh_mask.h,
// and dcn10/dcn32 hubp cursor helpers (DMU segment 2).
#ifndef REDNAVI_NAVI33_CURSOR_H
#define REDNAVI_NAVI33_CURSOR_H

#include <stdint.h>

namespace rn_navi33 {
namespace cursor {

constexpr uint32_t kMaxPipes = 4u;
constexpr uint32_t kMaxDimension = 256u;
constexpr uint64_t kVramBytes = 256ull * 256ull * 4ull; // 256 KiB (0x40000)

// DMU segment 2 dword offsets per pipe (0..3).
constexpr uint32_t kCursorControl[kMaxPipes] = {0x0678u, 0x0754u, 0x0830u, 0x090cu};
constexpr uint32_t kCursorSettings[kMaxPipes] = {0x065bu, 0x0737u, 0x0813u, 0x08efu};
constexpr uint32_t kCnvcControl[kMaxPipes] = {0x0cf1u, 0x0e5cu, 0x0fc7u, 0x1132u};

// Sub-offsets relative to kCursorControl[pipe].
constexpr uint32_t kOffControl = 0u;
constexpr uint32_t kOffAddrLow = 1u;
constexpr uint32_t kOffAddrHigh = 2u;
constexpr uint32_t kOffSize = 3u;
constexpr uint32_t kOffPosition = 4u;
constexpr uint32_t kOffHotSpot = 5u;
constexpr uint32_t kOffDstOffset = 7u;

struct Geometry {
    bool valid {false};
    uint32_t width {0};
    uint32_t height {0};
    uint32_t pitchPixels {64};    // 64, 128, or 256
    uint32_t pitchCode {0};       // CURSOR_PITCH: 0=64, 1=128, 2=256
    uint32_t linesPerChunk {3};   // CURSOR_LINES_PER_CHUNK: 3=8 lines (<=64), 2=4 lines (128), 1=2 lines (256)
    uint32_t surfaceBytes {0};
};

// Choose the smallest valid DCN 3.2.1 cursor pitch (64, 128, or 256 px) and
// corresponding CURSOR_LINES_PER_CHUNK (per Linux hubp1_cursor_set_attributes).
inline Geometry selectGeometry(uint32_t w, uint32_t h) {
    Geometry g {};
    if (w == 0u || h == 0u || w > kMaxDimension || h > kMaxDimension) return g;
    g.valid = true;
    g.width = w;
    g.height = h;
    if (w <= 64u && h <= 64u) {
        g.pitchPixels = 64u;
        g.pitchCode = 0u;
        g.linesPerChunk = 3u; // 8 lines per chunk
    } else if (w <= 128u && h <= 128u) {
        g.pitchPixels = 128u;
        g.pitchCode = 1u;
        g.linesPerChunk = 2u; // 4 lines per chunk
    } else {
        g.pitchPixels = 256u;
        g.pitchCode = 2u;
        g.linesPerChunk = 1u; // 2 lines per chunk
    }
    g.surfaceBytes = g.pitchPixels * g.pitchPixels * 4u;
    return g;
}

// Encode CURSOR0_n_CURSOR_CONTROL preserving unrelated bits.
inline uint32_t packControl(uint32_t current, const Geometry &g) {
    uint32_t ctl = current & ~(0x00000700u | 0x00030000u | 0x1f000000u);
    ctl |= (2u << 8)                         // CURSOR_MODE: 32-bit color, pre-multiplied alpha
        | ((g.pitchCode & 3u) << 16)         // CURSOR_PITCH
        | ((g.linesPerChunk & 0x1fu) << 24); // CURSOR_LINES_PER_CHUNK
    return ctl;
}

// Encode CURSOR0_n_CURSOR_SIZE: (pitch << 16) | pitch (surface is zero-padded to square pitch).
inline uint32_t packSize(const Geometry &g) {
    return ((g.pitchPixels & 0xffffu) << 16) | (g.pitchPixels & 0xffffu);
}

struct Position {
    bool visible {false};
    uint32_t posX {0};
    uint32_t posY {0};
    uint32_t hotX {0};
    uint32_t hotY {0};
    uint32_t dstXOffset {0};
};

// Compute hardware cursor position, top/left hotspot clipping, and reference-clock DST_X_OFFSET.
inline Position computePosition(int32_t x, int32_t y, uint32_t cursorW, uint32_t cursorH,
                                uint32_t activeW, uint32_t activeH, uint32_t pclkKhz,
                                bool requestedVisible, bool haveImage) {
    Position p {};
    if (!requestedVisible || !haveImage || !cursorW || !cursorH || !activeW || !activeH) return p;
    if (x >= static_cast<int32_t>(activeW) || x + static_cast<int32_t>(cursorW) <= 0 ||
        y >= static_cast<int32_t>(activeH) || y + static_cast<int32_t>(cursorH) <= 0)
        return p;
    p.visible = true;
    p.posX = x < 0 ? 0u : static_cast<uint32_t>(x);
    p.posY = y < 0 ? 0u : static_cast<uint32_t>(y);
    p.hotX = x < 0 ? static_cast<uint32_t>(-x) : 0u;
    p.hotY = y < 0 ? static_cast<uint32_t>(-y) : 0u;
    p.dstXOffset = pclkKhz ? static_cast<uint32_t>(static_cast<uint64_t>(p.posX) * 50000ull / pclkKhz) : 0u;
    return p;
}

// The cursor registers of the HUBP and of the DPP are taken over at VUPDATE. One between two writes of an update gives the DPP a cursor that the HUBP does not fetch, or the other way round.
// Linux holds CUR_VUPDATE_LOCK_SET during an update (mpc1_cursor_lock) and waits for VUPDATE to pass when it is less than 70 us away (delay_cursor_until_vupdate, dcn10_hwseq.c).
constexpr uint32_t kVupdateLockSet0 = 0x03abu;   // DMU segment 3
constexpr uint32_t kKeepOutUs = 70u;

// Microseconds to wait before an update. line: OTG_VERT_COUNT; the other registers as read from the OTG.
inline uint32_t vupdateWaitUs(uint32_t line, uint32_t vBlankStartEnd, uint32_t vStartup, uint32_t vUpdate, uint32_t vTotal, uint32_t hTotal, uint32_t pclkKhz) {
    const uint32_t blankEnd = (vBlankStartEnd >> 16) & 0x7fffu, startup = vStartup & 0x3ffu;
    if (!pclkKhz || !hTotal || !vTotal || line >= vTotal || startup > blankEnd + vTotal) return 0u;
    const uint32_t start = (blankEnd + 1u + vTotal - startup) % vTotal;                                    // dcn10_calc_vupdate_position: with a short blank it is at the end of the frame before
    const uint32_t width = ((vUpdate & 0xffffu) + ((vUpdate >> 16) & 0x3ffu)) / hTotal + 1u;
    const uint32_t into = (line + vTotal - start) % vTotal;                                                // lines since it last started
    const uint64_t left = into <= width ? 0u : vTotal - into;                                              // lines until it starts
    if (left * hTotal * 1000u / pclkKhz > kKeepOutUs) return 0u;
    const uint64_t lines = into <= width ? width - into + 1u : left + width + 1u;
    return static_cast<uint32_t>(lines * hTotal * 1000u / pclkKhz) + 1u;
}

} // namespace cursor
} // namespace rn_navi33

#endif
