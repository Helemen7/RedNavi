// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Sound over DisplayPort. The HD Audio function of the card (kern_audio.cpp) plays a ring buffer; the display side (RedNaviProbe) puts it into the
// stream. What user space sees of it, and the arithmetic for both and for tests/host/audio_test.cpp.
#ifndef RN_AUDIO_H
#define RN_AUDIO_H

#include <stdint.h>

// Methods of RedNaviAudioClient. Scalars only.
enum {
    kRNAudioInfo = 0,        // out: version, ring bytes, sample rate, bytes per frame, monitor's audio (rn_audio::Sink: channels | rates << 8 | sizes << 16; 0: no DisplayPort monitor that takes sound), playing
    kRNAudioStart = 1,       // in: bits per sample (16, or 24 in 32)
    kRNAudioStop = 2,
    kRNAudioPosition = 3,    // out: byte offset in the ring the controller reads at, mach_absolute_time of it, playing, display side on
    kRNAudioVerb = 4,        // administrator, for finding faults. in: verb without the codec address; out: response
    kRNAudioController = 5,  // administrator. in: byte offset, width 1/2/4; out: value of a controller register
    kRNAudioDisplay = 6,     // administrator. in: which (see rn_audio_display_register); out: value
    kRNAudioDisplaySet = 7,  // administrator. in: which, value
    kRNAudioMethods
};
enum { kRNAudioVersion = 1, kRNAudioRing = 65536, kRNAudioRate = 48000 };

namespace rn_audio {

struct Sink { uint8_t channels, rates, sizes; };          // linear PCM: channel count, CEA rate bits (0: 32, 1: 44.1, 2: 48 kHz), size bits (0: 16, 1: 20, 2: 24)

// The linear PCM entry of an EDID's CTA-861 block with the most channels; channels 0 when the monitor takes no sound.
inline Sink sink(const uint8_t *e, uint32_t len) {
    Sink s {};
    for (uint32_t at = 128; at + 128 <= len; at += 128) {
        const uint8_t *b = e + at;
        if (b[0] != 0x02 || b[1] < 3) continue;
        const uint32_t end = b[2] >= 4 && b[2] <= 127 ? b[2] : 4;
        for (uint32_t p = 4; p < end;) {
            const uint32_t tag = b[p] >> 5, n = b[p] & 31u;
            if (p + 1 + n > end) break;
            if (tag == 1)
                for (uint32_t i = 0; i + 3 <= n; i += 3) {
                    const uint8_t *d = b + p + 1 + i;
                    const uint8_t ch = static_cast<uint8_t>((d[0] & 7u) + 1);
                    if (((d[0] >> 3) & 15u) == 1 && ch > s.channels) s = {ch, d[1], d[2]};
                }
            p += 1 + n;
        }
    }
    return s;
}

// HD Audio stream format of two channels at 48 kHz.
inline uint16_t streamFormat(uint32_t bits) { return bits == 16 ? 0x0011 : 0x0031; }
inline uint32_t frameBytes(uint32_t bits) { return bits == 16 ? 4 : 8; }

// AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0 (dce_aud_az_configure).
inline uint32_t descriptor(const Sink &s) {
    return s.channels ? static_cast<uint32_t>(s.channels - 1) | (static_cast<uint32_t>(s.rates) << 8) | (static_cast<uint32_t>(s.sizes) << 16) | (static_cast<uint32_t>(s.rates) << 24) : 0;
}

}

#ifdef KERNEL
// kern_probe.cpp. audio: the PCI function that plays; the display is that of the same card. The caller may hold its own lock, but not a lock of RedNaviProbe.
// on: the sound of endpoint 0 goes into the DisplayPort stream, now and after every mode change. The answer says whether it does; if not, nothing is remembered.
class IOPCIDevice;
bool rn_audio_display(IOPCIDevice *audio, bool on);
bool rn_audio_display_live(IOPCIDevice *audio);
rn_audio::Sink rn_audio_display_sink(IOPCIDevice *audio);       // no channels: no monitor on DisplayPort, or one that takes no sound
bool rn_audio_display_register(IOPCIDevice *audio, uint32_t which, uint32_t *value, bool write);
#endif

#endif
