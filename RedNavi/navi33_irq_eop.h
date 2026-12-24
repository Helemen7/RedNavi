// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_IRQ_EOP_H
#define REDNAVI_NAVI33_IRQ_EOP_H

#include <stdint.h>

// The end-of-pipe machinery of the compute queue on Navi 33.
//
// The card raises the end-of-pipe interrupt of the compute pipe (the client
// of the command processor, source 181) when the queue has finished a job.
// Two things have to be in place for that: a buffer the queue writes its
// end-of-pipe entries to (the address in CP_HQD_EOP_BASE_ADDR, the size in
// CP_HQD_EOP_CONTROL), and the fetcher that writes them (started by setting
// INIT_FETCHER in CP_HQD_EOP_RPTR).
//
// Linux does both. It gives every queue a buffer of its own, 2048 bytes in
// the GTT domain (mes_v11_0_allocate_eop_buf), and it starts the fetcher
// when it loads the queue: "Start the EOP fetcher" in
// amdgpu_amdkfd_gfx_v11.c. Without the fetcher the write pointer of the
// buffer never moves, the pipe raises nothing, and the wait for a fence can
// only end on a poll.
//
// The values here are register fields, not driver policy: the driver writes
// them into the queue context and into the registers of the queue.
namespace rn_navi33::irq_eop {

constexpr uint32_t kEopBytes = 2048;            // the size of the buffer Linux gives a queue
constexpr uint32_t kEopSizeMask = 0x0000003Fu;   // CP_HQD_EOP_CONTROL.EOP_SIZE
constexpr uint32_t kInitFetcher = 0x80000000u;   // CP_HQD_EOP_RPTR.INIT_FETCHER
constexpr uint32_t kRptrMask = 0x00001FFFu;      // CP_HQD_EOP_RPTR.RPTR
constexpr uint32_t kEopEmpty = 0x00008000u;      // CP_HQD_EOP_WPTR.EOP_EMPTY
constexpr uint32_t kEopAvailShift = 16;         // CP_HQD_EOP_WPTR.EOP_AVAIL

// The size of the buffer in the field of the control register: the buffer
// holds 2^(EOP_SIZE+1) dwords, as Linux computes it
// (gfx_v11_0_compute_mqd_init: order_base_2(size / 4) - 1).
inline uint32_t eopSize(uint32_t bytes) {
    const uint32_t dwords = bytes / 4;
    uint32_t bits = 0;
    while ((1u << (bits + 1)) <= dwords) bits++;    // the highest bit of the size
    return bits ? bits - 1 : 0;
}

// The value of the control register for a buffer of that size. The reset
// value of the register carries the other fields.
inline uint32_t eopControl(uint32_t bytes, uint32_t resetValue) {
    return (resetValue & ~kEopSizeMask) | (eopSize(bytes) & kEopSizeMask);
}

// The value of the read pointer that starts the fetcher. The read pointer
// and the state of the fetcher stay where they are: only the bit that
// starts it is added.
inline uint32_t startFetcher(uint32_t rptr) {
    return rptr | kInitFetcher;
}

// Whether the fetcher of the queue is started.
inline bool fetcherStarted(uint32_t rptr) {
    return (rptr & kInitFetcher) != 0;
}

// The number of entries the queue has written, as the write pointer says.
inline uint32_t entriesWritten(uint32_t wptr) {
    return wptr & kRptrMask;
}

// Whether the buffer of the queue is empty.
inline bool bufferEmpty(uint32_t wptr) {
    return (wptr & kEopEmpty) != 0;
}

// The number of entries the buffer can still take, as the write pointer says.
inline uint32_t entriesFree(uint32_t wptr) {
    return (wptr >> kEopAvailShift) & kRptrMask;
}

} // namespace rn_navi33::irq_eop
#endif
