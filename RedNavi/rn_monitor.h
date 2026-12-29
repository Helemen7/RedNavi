// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The brightness slider of macOS for a monitor on DisplayPort (docs/MONITOR_BRIGHTNESS.md). macOS sets the brightness of an external display through a HID device of the USB monitor
// class, and finds the device by a container ID: the display has it in its EDID, the device in the property kUSBContainerID. kern_monitor.cpp is such a device, and passes the value on
// over DDC/CI. The parts without the kernel are here, for tests/host/monitor_test.cpp.
#ifndef RN_MONITOR_H
#define RN_MONITOR_H

#include "rn_ddc.h"

namespace rn_monitor {

// A monitor control collection (USB Monitor Control Class) with the VESA brightness control as a feature and as an input report, without report IDs. The input report can be read, but
// none is ever sent: nothing here notices the buttons of the monitor.
constexpr uint8_t kReportDescriptor[] = {
    0x05, 0x80, 0x09, 0x01, 0xa1, 0x01,                     // usage page USB monitor, monitor control, collection (application)
    0x05, 0x82, 0x09, 0x10,                                 // VESA virtual controls, brightness
    0x15, 0x00, 0x25, 0x64, 0x75, 0x10, 0x95, 0x01,         // 0 to 100, 16 bits, one
    0xb1, 0x02,                                             // feature
    0x09, 0x10, 0x81, 0x02,                                 // input
    0xc0};
constexpr uint16_t kFull = 100;                             // the end of that scale

// From the slider's scale to the monitor's and back.
inline uint16_t toVcp(uint16_t level, uint16_t max) { return static_cast<uint16_t>(((level > kFull ? kFull : level) * static_cast<uint32_t>(max) + kFull / 2) / kFull); }
inline uint16_t toLevel(uint16_t vcp, uint16_t max) { return static_cast<uint16_t>(!max ? 0u : ((vcp > max ? max : vcp) * static_cast<uint32_t>(kFull) + max / 2u) / max); }

constexpr size_t kBlock = 128;                              // of an EDID: the base block, and every extension

// What macOS is told about the monitor. All of it is in the base block of the EDID; its serial number is left out, because ioreg output ends up in reports.
struct Display {
    uint16_t vendor, product;
    uint8_t container[16];                                  // a UUID: "RNAVI", its version (4) and variant, vendor, product. Two monitors of one model have the same
};

// As CFUUIDCreateString writes it.
inline void containerText(const Display &d, char (&out)[37]) {
    constexpr char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (size_t i = 0; i < sizeof(d.container); i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[d.container[i] >> 4];
        out[n++] = hex[d.container[i] & 15u];
    }
    out[n] = 0;
}

// The byte that makes the sum of `bytes` and itself 0.
inline uint8_t checksum(rn::Span<const uint8_t> bytes) {
    uint32_t sum = 0;
    for (const uint8_t b : bytes) sum += b;
    return static_cast<uint8_t>(0u - sum);
}

// Whether a DisplayID extension names a container (data block 29h) already.
inline bool hasContainer(rn::Span<const uint8_t> edid) {
    for (size_t at = kBlock; at + kBlock <= edid.size(); at += kBlock) {
        const auto b = edid.slice(at, kBlock).value();
        if (b[0] != 0x70) continue;
        const size_t end = b[2] < 121 ? 5u + b[2] : 126u;
        for (size_t p = 5; p + 3 <= end && (b[p] || b[p + 2]); p += 3u + b[p + 2]) if (b[p] == 0x29) return true;
    }
    return false;
}

// Writes the EDID with one more extension to `out`, which is one block longer: a DisplayID section with the container ID. kIOReturnBadArgument for an EDID that is damaged, was not read
// whole or has no room, and for one that names a container already: that monitor has a HID device of its own.
inline rn::Result<Display> addContainer(rn::Span<const uint8_t> edid, rn::Span<uint8_t> out) {
    const size_t len = edid.size();
    if (len < kBlock || len % kBlock || out.size() != len + kBlock) return rn::Err{kIOReturnBadArgument};
    if (edid[126] == 0xff || edid[126] + 1u != len / kBlock || checksum(edid.slice(0, 127).value()) != edid[127] || hasContainer(edid)) return rn::Err{kIOReturnBadArgument};
    const Display d = {static_cast<uint16_t>(edid[8] << 8 | edid[9]), static_cast<uint16_t>(edid[11] << 8 | edid[10]),
                       {'R', 'N', 'A', 'V', 'I', 0, 0x40, 0, 0x80, 0, 0, 0, edid[8], edid[9], edid[11], edid[10]}};
    // The container ID is a data block of DisplayID 2.0. macOS takes it in a section that says 1.2, as here: that is the form that ran on a card.
    uint8_t section[kBlock] = {0x70, 0x12, 121, 0, 0, 0x29, 0, sizeof(d.container)};
    memcpy(section + 8, d.container, sizeof(d.container));
    section[126] = checksum(rn::Span<const uint8_t>(section).slice(1, 125).value());
    section[127] = checksum(rn::Span<const uint8_t>(section).slice(0, 127).value());
    memcpy(out.data(), edid.data(), len);
    memcpy(out.data() + len, section, kBlock);
    out[126]++;
    out[127] = checksum(rn::Span<const uint8_t>(out).slice(0, 127).value());
    return d;
}

// The value macOS set last.
struct Want { uint16_t level; uint64_t sinceNs; };          // 0 to kFull, and when

// What ioreg shows (property monitor-brightness), so that a slider can be checked from afar.
struct Numbers {
    uint16_t asked;                                         // by macOS, 0 to kFull
    uint16_t sent, max;                                     // the last value the monitor took, and the end of its scale
    uint16_t says;                                          // what it answered when it was asked for its brightness, if it did
    bool answered;
    uint32_t messages, failed;
};

constexpr uint32_t kRestMs = 500;                           // without a new value: the slider rests
constexpr uint32_t kAgainMs = 300;                          // until a message that failed is sent again
constexpr uint32_t kKeepOnMs = 6000;                        // from the value to its last try. The monitor does not answer during a mode change

// Takes the monitor to the newest value. A moving slider sets more of them than the monitor can take, so those in between are left out. One thread uses it, and waits in it.
// Port: newest(), a Result<Want> that fails when the device stops; set(uint16_t) and get(), an exchange each; later(ms), which calls step(port, true) then and forgets an earlier
// call; nowNs(); publish(Numbers).
class Follower {
    Numbers n;
public:
    explicit Follower(rn_ddc::Level first = {}) : n{toLevel(first.now, first.max), first.now, first.max, first.now, true, 0, 0} {}
    const Numbers &numbers() const { return n; }

    // After a new value, and when the time of later() is up.
    template <typename Port> void step(Port &port, bool timeUp) {
        for (bool moved = false;; moved = true) {
            const auto want = port.newest();
            if (!want) return;
            n.asked = want.value().level;
            const uint16_t value = toVcp(n.asked, n.max);
            if (value == n.sent) {
                if (moved) return port.later(kRestMs);
                break;
            }
            if (!port.set(value)) {
                n.failed++;
                port.publish(n);
                if (port.nowNs() - want.value().sinceNs < static_cast<uint64_t>(kKeepOnMs) * 1000000u) port.later(kAgainMs);
                return;
            }
            n.sent = value;
            n.messages++;
        }
        if (!timeUp) return;
        const auto level = port.get();                      // the slider rests: does the monitor have what it took?
        n.answered = static_cast<bool>(level);
        if (level) n.says = level.value().now;
        port.publish(n);
    }
};

}

#ifdef KERNEL
class IOService;
// kern_monitor.cpp. Asks the monitor for its brightness, and starts the HID device under `probe` when it answers. An error of rn_ddc.h when it does not; kIOReturnUnsupported when the
// IOHIDDevice of the running system is not the one this kext was built for.
rn::Result<void> rn_monitor_start(IOService &probe, const rn_monitor::Display &display, const char *name);
// kern_probe.cpp. One AUX request (rn_ddc.h) to the monitor on the DisplayPort connector in use. kIOReturnNoDevice without a DisplayPort stream. Takes modeLock.
rn::Result<rn_ddc::Reply> rn_display_ddc(IOService &probe, uint8_t code, rn::Span<uint8_t> data);
#endif

#endif
