// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The nine display registers a second head depends on, read once on request (property dual-read-ask). Linux reads the same ones on
// the RX 7800 XT with one and with two displays. From macOS only COMPBUF and DET0 had been read before.
#pragma once
#include <stdint.h>

namespace rn_dual {
struct ReadReg { const char *name; uint32_t dword; };        // from DMU base 2
constexpr uint32_t read_count = 9;
// The two registers known to answer on macOS come first.
constexpr ReadReg read_regs[read_count] = {
    {"COMPBUF", 0x4ba}, {"DET0", 0x4bb}, {"DET1", 0x4bc}, {"DET2", 0x4bd}, {"DET3", 0x4be},
    {"DOMAIN0_PG_STATUS", 0x81}, {"DOMAIN1_PG_STATUS", 0x83}, {"DOMAIN2_PG_STATUS", 0x85}, {"DOMAIN3_PG_STATUS", 0x87},
};
// Returns how many registers answered. Stops at the first 0xffffffff. `before` runs ahead of each read, to leave a trace of the one that hangs.
template <class Before, class Read>
inline uint32_t read_once(uint32_t (&out)[read_count], Before before, Read read) {
    for (uint32_t i = 0; i < read_count; ++i) {
        before(read_regs[i]);
        out[i] = read(read_regs[i].dword);
        if (out[i] == 0xffffffffu) return i;
    }
    return read_count;
}

// The watermarks in use: DRAM_STATE_CNTL (0x4fc) to FRAC_URG_BW_FLIP_D (0x521), read after the nine above. Every HDMI mode set reads
// 0x4fc and 0x503 of this block, so it answers. Named in tests/fixtures/watermarks_747e.tsv.
constexpr uint32_t watermark_first = 0x4fc, watermark_count = 38;

// Can a second head run on what the firmware left? It gets the segments DET1 already asks for. DET0, the buffer of the primary, is never written.
// Judges the readback of read_once() and touches nothing. "Enough for the primary's mode" is no proof that both fit in the memory bandwidth.
enum Admit : uint32_t { admit_ok, admit_dead_read, admit_hubp0_not_on, admit_hubp1_not_on, admit_primary_unsettled, admit_compbuf_unsettled,
                        admit_det1_too_small, admit_det1_unsettled, admit_no_room };
constexpr uint32_t total_segments = 20;                                     // of 64 KB, the most Linux used
constexpr uint32_t det_requested(uint32_t v) { return v & 0x1fu; }
constexpr uint32_t det_current(uint32_t v) { return (v >> 8) & 0x1fu; }
// Linux and macOS both read 0x10000000 from a powered plane. Bit 28 keeps the 0 of a dead block from passing as "on".
constexpr bool plane_on(uint32_t v) { return (v & 0xd0000000u) == 0x10000000u; }
inline Admit admit_second(const uint32_t (&r)[read_count]) {
    enum { compbuf, det0, det1, det2, det3, domain0, domain1 };
    for (uint32_t v : r) if (v == 0xffffffffu) return admit_dead_read;
    if (!plane_on(r[domain0])) return admit_hubp0_not_on;
    if (!plane_on(r[domain1])) return admit_hubp1_not_on;
    const uint32_t primary = det_current(r[det0]);
    if (!primary || det_requested(r[det0]) != primary) return admit_primary_unsettled;
    if (r[compbuf] >> 31 || det_requested(r[compbuf]) != det_current(r[compbuf])) return admit_compbuf_unsettled;
    if (det_requested(r[det1]) < primary) return admit_det1_too_small;
    if (det_current(r[det1]) && det_current(r[det1]) != det_requested(r[det1])) return admit_det1_unsettled;
    // A request of an idle pipe can take effect later, so the larger of both fields counts.
    uint32_t sum = det_current(r[compbuf]);
    for (uint32_t i = det0; i <= det3; ++i) sum += det_requested(r[i]) > det_current(r[i]) ? det_requested(r[i]) : det_current(r[i]);
    return sum <= total_segments ? admit_ok : admit_no_room;
}
} // namespace rn_dual
