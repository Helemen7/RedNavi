// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// DDC/CI (VESA), over which a monitor tells and takes its brightness: the messages, and their way as I2C over the AUX channel of DisplayPort. The caller supplies one AUX request
// (rn_display_ddc in kern_probe.cpp) and the clock, so that tests/host/monitor_test.cpp runs every retry against a pretended monitor that puts off, refuses or says nothing.
// The codes of the requests and replies are those of the DisplayPort standard, as listed in Linux's drm_dp.h. That a write which was put off is not sent again but asked about is as in its
// drm_dp_helper.c; no code is copied.
#ifndef RN_DDC_H
#define RN_DDC_H

#include <rn/core.h>

namespace rn_ddc {

constexpr uint8_t kAddress = 0x37;                          // of the monitor on the I2C bus
constexpr uint8_t kBrightness = 0x10;                       // the VESA code. No other one is used

struct Level { uint16_t now, max; };

// Of all bytes but the last, where it goes. It covers the address byte too, which is not part of the data: 6Eh in front of a message, 50h in front of an answer.
template <size_t N> uint8_t checksum(uint8_t address, const uint8_t (&m)[N]) {
    for (size_t i = 0; i + 1 < N; i++) address = static_cast<uint8_t>(address ^ m[i]);
    return address;
}

inline void setMessage(uint8_t (&m)[7], uint8_t code, uint16_t value) {
    const uint8_t bytes[7] = {0x51, 0x84, 0x03, code, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value & 0xffu), 0};
    memcpy(m, bytes, sizeof(m));
    m[6] = checksum(0x6e, m);
}

inline void getMessage(uint8_t (&m)[5], uint8_t code) {
    const uint8_t bytes[5] = {0x51, 0x82, 0x01, code, 0};
    memcpy(m, bytes, sizeof(m));
    m[4] = checksum(0x6e, m);
}

// The answer to getMessage(). Everything else is an error: the empty message of a monitor that is not ready, one about another code, and a maximum of 0.
inline rn::Result<Level> answer(const uint8_t (&r)[11], uint8_t code) {
    const Level l = {static_cast<uint16_t>(r[8] << 8 | r[9]), static_cast<uint16_t>(r[6] << 8 | r[7])};
    if (r[0] != 0x6e || r[1] != 0x88 || r[2] != 0x02 || r[3] || r[4] != code || checksum(0x50, r) != r[10] || !l.max) return rn::Err{kIOReturnBadArgument};
    return l;
}

// The code of an I2C request over AUX, in the upper half of its first byte. With kMot the I2C transaction stays open; a request without it and without data is the stop.
enum : uint8_t { kWrite = 0x00, kRead = 0x10, kWriteStatus = 0x20, kMot = 0x40 };
// The code of the reply. kNone is ours: nothing valid came back.
enum : uint8_t { kTaken = 0x00, kAuxRefused = 0x01, kAuxLater = 0x02, kI2cRefused = 0x04, kI2cLater = 0x08, kNone = 0x10 };
struct Reply { uint8_t code; size_t bytes; };               // bytes: how much data came with it

constexpr size_t kMost = 16;                                // data bytes in one AUX request
constexpr uint32_t kRestMs = 50;                            // DDC/CI: 40 ms from a question to its answer, 50 ms between messages
constexpr uint32_t kPutOffMs = 100;                         // for a request the monitor puts off
constexpr uint32_t kSetMs = 400, kGetMs = 900;              // for a whole exchange

// One exchange with the monitor. Its end is fixed when it is made and counts every retry and rest: after it nothing is tried again.
// Clock: nowNs() and sleep(ms). Request: rn::Result<Reply>(uint8_t code, rn::Span<uint8_t> data), one AUX request; the data of the reply takes the place of what was sent.
// Errors: kIOReturnNoDevice when the monitor refuses or there is no stream to ask over, kIOReturnTimeout, and kIOReturnBadArgument for an answer that makes no sense.
template <typename Clock, typename Request> class Exchange {
    Request &send;
    const uint64_t end;

    static uint64_t in(uint32_t ms) { return Clock::nowNs() + static_cast<uint64_t>(ms) * 1000000u; }

    // One request, sent again while it is put off or nothing comes back. The result is the number of bytes that went through.
    rn::Result<size_t> ask(uint8_t code, rn::Span<uint8_t> data) {
        const bool read = code & kRead;
        const uint64_t mine = in(kPutOffMs), last = mine < end ? mine : end;
        for (;;) {
            const auto came = send(code, data);
            if (!came) return rn::Err{came.error()};
            const Reply r = came.value();
            if (r.code & (kAuxRefused | kI2cRefused)) return rn::Err{kIOReturnNoDevice};
            if (r.code == kTaken) {
                if (data.empty()) return data.size();
                if (read && r.bytes) return r.bytes < data.size() ? r.bytes : data.size();
                if (!read && (!r.bytes || data[0] >= data.size())) return data.size();       // without a number all bytes are on the I2C bus, else as many as it says so far
            }
            if (Clock::nowNs() >= last) return rn::Err{kIOReturnTimeout};
            // A write that the I2C side put off or took in part is not sent again, or the monitor would get its bytes twice: it is asked how far it is.
            if (!read && !data.empty() && (r.code == kTaken || r.code == kI2cLater)) code = kWriteStatus | kMot;
            Clock::sleep(1);
        }
    }

    // A message in one request, or a byte at a time for a monitor that never takes a whole one. The stop follows in any case: it ends the message and frees the I2C bus.
    template <size_t N> rn::Result<void> write(const uint8_t (&message)[N], bool byBytes) {
        static_assert(N <= kMost, "more than one AUX request holds");
        const size_t step = byBytes ? 1 : N;
        rn::Result<void> sent;
        for (size_t at = 0; at < N && sent; at += step) {
            uint8_t part[N];                                // a copy, since the reply comes back in it
            memcpy(part, message + at, step);
            if (const auto r = ask(kWrite | kMot, {part, step}); !r) sent = rn::Err{r.error()};
        }
        const auto stopped = ask(kWrite, {});
        if (sent && !stopped) return rn::Err{stopped.error()};
        return sent;
    }

    template <size_t N> rn::Result<void> read(uint8_t (&into)[N]) {
        static_assert(N <= kMost, "more than one AUX request holds");
        rn::Result<void> got;
        for (rn::Span<uint8_t> left(into); got && !left.empty();) {
            if (const auto r = ask(kRead | kMot, left)) left = left.slice(r.value(), left.size() - r.value()).value();
            else got = rn::Err{r.error()};
        }
        (void)ask(kRead, {});                               // the stop. Its reply changes nothing: the checksum says whether the answer is whole
        return got;
    }

    rn::Result<Level> once(const uint8_t (&question)[5], uint8_t code, bool byBytes) {
        if (const auto asked = write(question, byBytes); !asked) return rn::Err{asked.error()};
        Clock::sleep(kRestMs);
        uint8_t r[11] = {};
        if (const auto got = read(r); !got) return rn::Err{got.error()};
        return answer(r, code);
    }

public:
    Exchange(Request &request, uint32_t ms) : send(request), end(in(ms)) {}

    // Success means that the monitor took the message, not that it follows it: get() tells.
    rn::Result<void> set(uint8_t code, uint16_t value) {
        uint8_t m[7];
        setMessage(m, code, value);
        for (bool byBytes = false;; byBytes = !byBytes) {
            const auto sent = write(m, byBytes);
            Clock::sleep(kRestMs);                          // also after the last try: the next exchange may begin at once
            if (sent || Clock::nowNs() >= end) return sent;
        }
    }

    rn::Result<Level> get(uint8_t code) {
        uint8_t m[5];
        getMessage(m, code);
        for (bool byBytes = false;; byBytes = !byBytes) {
            const auto level = once(m, code, byBytes);
            Clock::sleep(kRestMs);
            if (level || Clock::nowNs() >= end) return level;
        }
    }
};

}

#endif
