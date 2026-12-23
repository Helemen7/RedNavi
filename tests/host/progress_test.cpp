// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/rn_progress.h. Run with `make test`; with a width, a height and a file name it writes the splash screen with the text in it as a PPM image, to look at it.
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include "rn_progress.h"
#include "splash_1920x1080.h"

static const uint32_t kNone = 0xAAAAAAAAu;

// The splash in the middle of the mode, as fillScanout does it.
static void splash(std::vector<uint32_t> &fb, uint32_t pitch, int w, int h) {
    const int x0 = (w - 1920) / 2, y0 = (h - 1080) / 2;
    size_t at = 0;
    for (uint32_t r = 0; r < kSplash1920x1080Runs; r++)
        for (uint32_t n = kSplash1920x1080Length[r]; n; n--, at++) {
            const int x = x0 + static_cast<int>(at % 1920), y = y0 + static_cast<int>(at / 1920);
            if (x >= 0 && y >= 0 && x < w && y < h) fb[static_cast<size_t>(y) * pitch + static_cast<size_t>(x)] = kSplash1920x1080Colour[r];
        }
}

static void draw(const rn_progress_view &v, bool full) {
    static const char *const sample[] = {"  9.1  start: enter", "  9.1  start: discovery", "  9.2  start: vbios", "  9.3  start: psp chain", " 10.0  start: psp ring", " 10.1  start: smu fw",
                                         " 10.4  start: gc fw", " 11.0  start: hdmi", " 11.2  start: dmcub", " 11.8  attempt 1: running after 566 ms", " 11.9  start: smu probe",
                                         " 12.3  sdma: gc init", " 12.9  sdma: compute test", " 13.4  vcn: firmware"};
    char longest[kRNProgressCols + 41];
    for (unsigned i = 0; i < sizeof(longest) - 1; i++) longest[i] = static_cast<char>('A' + i % 26);
    longest[sizeof(longest) - 1] = 0;
    const uint32_t n = rn_progress_steps(&v);
    for (uint32_t i = 0; i < n; i++) rn_progress_step(&v, i, n, full ? longest : sample[i]);
    rn_progress_status(&v, 23, full ? longest : "accel2 start: enter", full ? longest : "13.6  alive 23  clients 0  calls 4");
}

int main(int argc, char **argv) {
    if (argc == 4) {
        const uint32_t w = static_cast<uint32_t>(atoi(argv[1])), h = static_cast<uint32_t>(atoi(argv[2]));
        std::vector<uint32_t> fb(static_cast<size_t>(w) * h);
        splash(fb, w, static_cast<int>(w), static_cast<int>(h));
        draw({fb.data(), w, w, h, h}, false);
        FILE *f = fopen(argv[3], "wb");
        if (!f) return 1;
        fprintf(f, "P6 %u %u 255\n", w, h);
        for (uint32_t p : fb) { fputc(static_cast<int>(p >> 16 & 255), f); fputc(static_cast<int>(p >> 8 & 255), f); fputc(static_cast<int>(p & 255), f); }
        return fclose(f) != 0;
    }
    int bad = 0;
    // pitch, width, height, mapped rows: a padded surface, the image's own size, smaller modes that cut the image, a mapping shorter than the mode
    const uint32_t sizes[][4] = {{3456, 3440, 1440, 1440}, {1920, 1920, 1080, 1080}, {1728, 1680, 1050, 1050}, {1280, 1280, 720, 720}, {1024, 800, 600, 600}, {3840, 3840, 2160, 1200}};
    for (const auto &s : sizes) {
        std::vector<uint32_t> fb(static_cast<size_t>(s[0]) * (s[2] + 64), kNone);
        draw({fb.data(), s[0], s[1], s[2], s[3]}, true);
        size_t inside = 0, outside = 0;
        for (size_t i = 0; i < fb.size(); i++)
            if (fb[i] != kNone) (i / s[0] >= s[3] || i % s[0] >= s[1] ? outside : inside)++;
        if (outside || !inside) { printf("%ux%u: %zu pixels outside, %zu inside\n", s[1], s[2], outside, inside); bad++; }
    }
    {   // the longest text covers nothing of the image but black
        std::vector<uint32_t> image(1920 * 1080), fb;
        splash(image, 1920, 1920, 1080);
        fb.assign(image.size(), kNone);
        draw({fb.data(), 1920, 1920, 1080, 1080}, true);
        size_t covered = 0;
        for (size_t i = 0; i < fb.size(); i++) covered += fb[i] != kNone && image[i] != 0;
        if (covered) { printf("the text covers %zu pixels of the splash\n", covered); bad++; }
        // a shorter text removes the longer one
        const rn_progress_view v = {fb.data(), 1920, 1920, 1080, 1080};
        rn_progress_step(&v, 0, 1, "");
        for (uint32_t x = 768; x < 768 + kRNProgressCols * 12; x++) if (fb[466u * 1920 + x] != 0) { printf("old text left\n"); bad++; break; }
    }
    printf(bad ? "progress_test: %d failure(s)\n" : "progress_test: ok\n", bad);
    return bad != 0;
}
