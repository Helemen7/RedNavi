// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Host test of RedNavi/rn_audio.h: the sound a monitor's EDID offers, and the register values.
#include <stdio.h>
#include <string.h>
#include "../../RedNavi/rn_audio.h"

static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)

int main() {
    uint8_t e[256] = {};
    e[126] = 1;
    CHECK(rn_audio::sink(e, 256).channels == 0);
    uint8_t *b = e + 128;
    const uint8_t cta[] = {0x02, 0x03, 0x0f, 0xc0, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x42, 0x10, 0x1f};
    memcpy(b, cta, sizeof(cta));
    const rn_audio::Sink s = rn_audio::sink(e, 256);
    CHECK(s.channels == 2 && s.rates == 7 && s.sizes == 7);
    CHECK(rn_audio::descriptor(s) == 0x07070701u);                             // what Linux programs for two channels up to 48 kHz
    CHECK(rn_audio::sink(e, 128).channels == 0);                               // only the base block was read
    b[4] = 0x3f;                                                               // a block that runs over the end
    CHECK(rn_audio::sink(e, 256).channels == 0);
    b[4] = 0x23; b[5] = 0x15;                                                  // AC-3 only
    CHECK(rn_audio::sink(e, 256).channels == 0);
    CHECK(rn_audio::descriptor(rn_audio::Sink {}) == 0);
    CHECK(rn_audio::streamFormat(16) == 0x11 && rn_audio::streamFormat(24) == 0x31);      // snd_hdac_calc_stream_format: 48 kHz, two channels
    CHECK(kRNAudioRing % rn_audio::frameBytes(16) == 0 && kRNAudioRing % rn_audio::frameBytes(24) == 0 && (kRNAudioRing / 2) % 128 == 0);
    printf(failures ? "audio_test: %d failures\n" : "audio_test: ok\n", failures);
    return failures != 0;
}
