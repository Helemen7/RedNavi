// SPDX-License-Identifier: BSD-3-Clause
// The end-of-pipe machinery of the compute queue on Navi 33: the size of the
// buffer in the control register, and the bit that starts the fetcher that
// fills it. The values come from the register fields of the chip
// (gc_11_0_3_sh_mask.h) and from the way Linux uses them
// (gfx_v11_0_compute_mqd_init, amdgpu_amdkfd_gfx_v11.c).
#include <cstdio>

#include "navi33_irq_eop.h"

namespace eop = rn_navi33::irq_eop;

static int failures = 0;

static void check(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

int main() {
    // The buffer holds 2^(EOP_SIZE+1) dwords: 2048 bytes are 512 dwords, so
    // the field is 8, which is what Linux computes for the buffer it gives a
    // queue.
    check(eop::eopSize(2048) == 8, "2048 bytes are 512 dwords: the size field is 8");
    check(eop::eopSize(4096) == 9, "4096 bytes are 1024 dwords: the size field is 9");
    check(eop::eopSize(1024) == 7, "1024 bytes are 256 dwords: the size field is 7");

    // The control register keeps the other fields of its reset value.
    const uint32_t ctl = eop::eopControl(2048, 0x00000006);
    check(ctl == 0x00000008, "the control register carries the size of the buffer");
    check((ctl & ~eop::kEopSizeMask) == (0x00000006u & ~eop::kEopSizeMask),
          "the control register keeps the other fields of its reset value");

    // The fetcher starts with one bit; the read pointer stays where it is.
    check(eop::startFetcher(0x40000008u) == 0xC0000008u,
          "the fetcher starts with the bit 31, and the read pointer stays");
    check(!eop::fetcherStarted(0x40000008u),
          "the fetcher of a queue that was never started is not started");
    check(eop::fetcherStarted(eop::startFetcher(0x40000008u)),
          "the fetcher of a queue that was started is started");
    check((eop::startFetcher(0x40000008u) & eop::kRptrMask) == 8,
          "the read pointer of the queue is kept when the fetcher starts");

    // The write pointer says whether the buffer is empty, how many entries
    // the queue has written and how many it can still write.
    check(eop::bufferEmpty(0x01FF8008u), "the buffer of a queue that wrote nothing is empty");
    check(!eop::bufferEmpty(0x00000008u), "the buffer of a queue that wrote an entry is not empty");
    check(eop::entriesWritten(0x01FF8008u) == 8, "the write pointer counts the entries");
    check(eop::entriesFree(0x01FF8008u) == 0x1FFu, "the write pointer says how many entries are free");

    std::printf("%s\n", failures ? "FAILURES" : "all checks passed");
    return failures ? 1 : 0;
}
