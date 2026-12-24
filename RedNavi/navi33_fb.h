// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The framebuffer of a Navi 33. Pure data and rules, no kernel: the probe uses it to
// publish what the framebuffer kext matches on, the framebuffer kext reads the mode list with it, and the
// host test checks the rules.

#ifndef RN_NAVI33_FB_H
#define RN_NAVI33_FB_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "edid.h"

namespace rn_navi33 {
namespace fb {

// One mode of the mode list, as the framebuffer kext reads it: the size of the picture, its refresh rate in
// hertz, and the index of the mode in the list of the probe (that index is what a mode change asks for).
struct Mode {
    uint32_t w;
    uint32_t h;
    uint32_t refresh;
    uint32_t probeIndex;
};
static_assert(sizeof(Mode) == 16, "the mode list is read as sixteen bytes per mode");

// The timing of one mode of the probe's "fb-timing" property (struct rn_mode of edid.h, the mode on the wire),
// in the units the detailed timing of IOFramebuffer's getTimingInfoForDisplayMode uses.
struct DetailedTiming {
    uint64_t pixelClockHz;
    uint32_t hActive, hBlanking, hSyncOffset, hSyncWidth;
    uint32_t vActive, vBlanking, vSyncOffset, vSyncWidth;
    bool hSyncPositive, vSyncPositive;
};

// Exact 16.16 fixed-point refresh rate in Hz for IODisplayModeInformation::refreshRate.
inline uint32_t refreshFixed1616(const rn_mode &m) {
    const uint64_t total = static_cast<uint64_t>(m.htotal) * m.vtotal;
    if (!m.pclk_khz || !total) return static_cast<uint32_t>(m.refresh_hz) << 16;
    const uint64_t num = (static_cast<uint64_t>(m.pclk_khz) * 1000ull) << 16;
    return static_cast<uint32_t>((num + total / 2) / total);
}

inline bool detailedTimingFromMode(const rn_mode &m, uint32_t w, uint32_t h, DetailedTiming *out) {
    if (!out) return false;
    if (m.hactive != w || m.vactive != h) return false;
    if (m.pclk_khz == 0) return false;
    if (m.htotal <= m.hactive || m.vtotal <= m.vactive) return false;
    const uint32_t hBlanking = static_cast<uint32_t>(m.htotal) - m.hactive;
    const uint32_t vBlanking = static_cast<uint32_t>(m.vtotal) - m.vactive;
    if (static_cast<uint32_t>(m.hfp) + m.hsync > hBlanking) return false;
    if (static_cast<uint32_t>(m.vfp) + m.vsync > vBlanking) return false;
    out->pixelClockHz = static_cast<uint64_t>(m.pclk_khz) * 1000;
    out->hActive = m.hactive;
    out->hBlanking = hBlanking;
    out->hSyncOffset = m.hfp;
    out->hSyncWidth = m.hsync;
    out->vActive = m.vactive;
    out->vBlanking = vBlanking;
    out->vSyncOffset = m.vfp;
    out->vSyncWidth = m.vsync;
    out->hSyncPositive = m.hsync_pos != 0;
    out->vSyncPositive = m.vsync_pos != 0;
    return true;
}

// raw/len: the bytes of the probe's property "fb-timing" (struct rn_mode of edid.h, the mode on the wire).
// False when len != sizeof(rn_mode), when the timing is not for a w x h picture, or when it is not usable:
// zero pixel clock, a total not larger than its active size, or front porch + sync longer than the blanking.
inline bool detailedTiming(const void *raw, size_t len, uint32_t w, uint32_t h, DetailedTiming *out) {
    if (!raw || !out || len != sizeof(rn_mode)) return false;
    rn_mode m;
    memcpy(&m, raw, sizeof(m));
    return detailedTimingFromMode(m, w, h, out);
}

// raw/len: array of struct rn_mode ("fb-mode-timings"), indexed 1-to-1 with "fb-modes".
inline bool detailedTimingAt(const void *raw, size_t len, uint32_t index, uint32_t w, uint32_t h, DetailedTiming *out) {
    if (!raw || !out) return false;
    const size_t count = len / sizeof(rn_mode);
    if (index >= count) return false;
    rn_mode m;
    memcpy(&m, static_cast<const uint8_t *>(raw) + static_cast<size_t>(index) * sizeof(rn_mode), sizeof(m));
    return detailedTimingFromMode(m, w, h, out);
}

// Both 8-bit and 10-bit scanouts use four bytes per pixel. A padded GOP
// surface can have a larger stride than the driver's allocation alignment.
inline uint32_t queryPitch(const Mode &mode, bool current, uint32_t width, uint32_t height,
                           uint32_t pitch, uint32_t allocatedPitch) {
    return current && mode.w == width && mode.h == height && pitch % 4 == 0 && pitch / 4 >= width
        ? pitch : allocatedPitch;
}

// Why the framebuffer of the card is or is not published.
enum PublishReason : uint32_t {
    kPublishOk = 0,          // it is published
    kPublishNotNavi33 = 1,   // this is not the card the project is about
    kPublishNotAsked = 2,    // the operator did not ask for it (boot-arg rednavi_navi33_fb=1)
    kPublishNoSlot = 3,      // the framebuffer slot of the card is not ours: the framebuffer of the system would be there as well
    kPublishNoGeometry = 4,  // the geometry of the scanout is not known yet
    kPublishProbeNotReady = 5, // probe start() still holds PCI arbitration lock / bring-up not finished
};

// Whether the framebuffer of this card may be published, and why not when it may not.
inline PublishReason decide(bool navi33Card, bool asked, bool slotTaken, bool geometryKnown, bool probeReady = true) {
    if (!navi33Card) return kPublishNotNavi33;
    if (!asked) return kPublishNotAsked;
    if (!probeReady) return kPublishProbeNotReady;
    if (!slotTaken) return kPublishNoSlot;
    if (!geometryKnown) return kPublishNoGeometry;
    return kPublishOk;
}

} // namespace fb
} // namespace rn_navi33

#endif
