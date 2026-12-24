// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The rules of the framebuffer of a Navi 33. The framebuffer is published only when
// the operator asked for it, the framebuffer slot of the card is ours and the geometry of the scanout is
// known; the mode list is four 32-bit words per mode and both kexts read it that way.

#include "navi33_fb.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdint>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

int main() {
    using rn_navi33::fb::Mode;

    check(sizeof(Mode) == 16, "a mode is sixteen bytes");
    check(offsetof(Mode, w) == 0, "the width comes first");
    check(offsetof(Mode, h) == 4, "the height comes second");
    check(offsetof(Mode, refresh) == 8, "the refresh rate comes third");
    check(offsetof(Mode, probeIndex) == 12, "the index of the probe comes last");

    check(rn_navi33::fb::decide(true, true, true, true) == rn_navi33::fb::kPublishOk,
          "everything in place publishes");
    check(rn_navi33::fb::decide(false, true, true, true) == rn_navi33::fb::kPublishNotNavi33,
          "another card does not publish");
    check(rn_navi33::fb::decide(true, false, true, true) == rn_navi33::fb::kPublishNotAsked,
          "without the switch nothing is published");
    check(rn_navi33::fb::decide(true, true, false, true) == rn_navi33::fb::kPublishNoSlot,
          "without the slot nothing is published");
    check(rn_navi33::fb::decide(true, true, true, false) == rn_navi33::fb::kPublishNoGeometry,
          "without the geometry nothing is published");
    check(rn_navi33::fb::decide(true, true, true, true, false) == rn_navi33::fb::kPublishProbeNotReady,
          "while probe start holds PCI arbitration lock nothing is published");
    check(rn_navi33::fb::decide(true, true, true, true, true) == rn_navi33::fb::kPublishOk,
          "once probe start completes publishing proceeds");

    // The detailed timing of the mode on the wire, from the "fb-timing" bytes of the RX 7600 (CEA 1080p60).
    static const uint8_t wireTiming[32] = {
        0x10, 0x44, 0x02, 0x00, 0x80, 0x07, 0x58, 0x00,
        0x2c, 0x00, 0x94, 0x00, 0x98, 0x08, 0x38, 0x04,
        0x04, 0x00, 0x05, 0x00, 0x24, 0x00, 0x65, 0x04,
        0x01, 0x01, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x00,
    };
    check(sizeof(rn_mode) == 32, "the wire timing is thirty-two bytes");
    rn_navi33::fb::DetailedTiming t {};
    check(rn_navi33::fb::detailedTiming(wireTiming, sizeof(wireTiming), 1920, 1080, &t),
          "the timing of the wire is usable");
    check(t.pixelClockHz == 148496000, "the pixel clock is 148.496 MHz");
    check(t.hActive == 1920 && t.hBlanking == 280 && t.hSyncOffset == 88 && t.hSyncWidth == 44,
          "the horizontal timing");
    check(t.vActive == 1080 && t.vBlanking == 45 && t.vSyncOffset == 4 && t.vSyncWidth == 5,
          "the vertical timing");
    check(t.hSyncPositive && t.vSyncPositive, "both syncs are positive");

    rn_mode timings[2];
    memcpy(&timings[0], wireTiming, sizeof(rn_mode));
    timings[0].pclk_khz = 148500;
    timings[1] = timings[0];
    timings[1].pclk_khz = 148352;
    check(rn_navi33::fb::refreshFixed1616(timings[0]) == (60u << 16), "exact 60 Hz");
    check(rn_navi33::fb::refreshFixed1616(timings[1]) == 3928241u, "59.94 Hz keeps its fractional refresh");
    check(rn_navi33::fb::detailedTimingAt(timings, sizeof(timings), 1, 1920, 1080, &t) &&
          t.pixelClockHz == 148352000u, "the requested mode gets its own pixel clock");
    check(!rn_navi33::fb::detailedTimingAt(timings, sizeof(timings) - 1, 1, 1920, 1080, &t),
          "a truncated alternate mode is refused");

    check(!rn_navi33::fb::detailedTiming(wireTiming, 31, 1920, 1080, &t), "a short blob is refused");
    check(!rn_navi33::fb::detailedTiming(wireTiming, sizeof(wireTiming), 1280, 720, &t),
          "a timing of another picture is refused");

    rn_mode m;
    memcpy(&m, wireTiming, sizeof(m));
    m.pclk_khz = 0;
    check(!rn_navi33::fb::detailedTiming(&m, sizeof(m), 1920, 1080, &t), "a zero pixel clock is refused");

    memcpy(&m, wireTiming, sizeof(m));
    m.htotal = m.hactive;
    check(!rn_navi33::fb::detailedTiming(&m, sizeof(m), 1920, 1080, &t),
          "a total not larger than the active size is refused");

    memcpy(&m, wireTiming, sizeof(m));
    m.hfp = static_cast<uint16_t>(m.htotal - m.hactive);
    check(!rn_navi33::fb::detailedTiming(&m, sizeof(m), 1920, 1080, &t),
          "a front porch and sync past the blanking is refused");

    // Padded GOP stride is preserved only for the matching active mode and valid 4-byte alignment.
    const Mode activeMode {1920, 1080, 60, 0};
    check(rn_navi33::fb::queryPitch(activeMode, true, 1920, 1080, 8192, 7680) == 8192,
          "current mode keeps padded GOP pitch");
    check(rn_navi33::fb::queryPitch(activeMode, false, 1920, 1080, 8192, 7680) == 7680,
          "non-current mode uses allocated pitch");
    check(rn_navi33::fb::queryPitch({1280, 720, 60, 1}, true, 1920, 1080, 8192, 5120) == 5120,
          "mismatched mode geometry uses allocated pitch");
    check(rn_navi33::fb::queryPitch(activeMode, true, 1920, 1080, 7676, 7680) == 7680,
          "pitch narrower than width falls back to allocated pitch");
    check(rn_navi33::fb::queryPitch(activeMode, true, 1920, 1080, 8193, 7680) == 7680,
          "unaligned pitch falls back to allocated pitch");

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("navi33_fb_test: ok\n");
    return 0;
}
