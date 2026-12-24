// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/rn_progress.h and RedNavi/rn_splash_art.h. Run with `make test`; with a width, a height and a file name it writes the splash screen with the text in it as a
// PPM image, to look at it, and with a number after them as it is that many ticks of 50 ms after the first one.
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include "rn_progress.h"
#include "rn_splash_art.h"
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

static const volatile int32_t kNoFrames = 0;
static void art(const rn_progress_view &v, uint32_t from, uint32_t to) {
    rn_progress_owner o;
    rn_progress_claim(&v, &o, &kNoFrames);
    for (uint32_t t = from; t < to; t++) { rn_splash_title(&v, t, &o); rn_splash_bar(&v, t, &o); }
}

int main(int argc, char **argv) {
    if (argc == 4 || argc == 5) {
        const uint32_t w = static_cast<uint32_t>(atoi(argv[1])), h = static_cast<uint32_t>(atoi(argv[2]));
        std::vector<uint32_t> fb(static_cast<size_t>(w) * h);
        splash(fb, w, static_cast<int>(w), static_cast<int>(h));
        draw({fb.data(), w, w, h, h}, false);
        art({fb.data(), w, w, h, h}, 0, 1u + (argc == 5 ? static_cast<uint32_t>(atoi(argv[4])) : 0u));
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
        { const rn_progress_view v = {fb.data(), s[0], s[1], s[2], s[3]}; rn_progress_owner o; rn_progress_claim(&v, &o, &kNoFrames); }
        std::vector<uint32_t> text = fb;
        art({fb.data(), s[0], s[1], s[2], s[3]}, 0, 100);
        size_t over = 0;
        for (size_t i = 0; i < fb.size(); i++) over += text[i] != kNone && fb[i] != text[i];
        if (over) { printf("%ux%u: the title or the bar covers %zu pixels of the text\n", s[1], s[2], over); bad++; }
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
    // the surface is ours until macOS draws anywhere along the edges with the CPU, or shows a frame of the GPU; the text never touches the marks, and the marks look black
    for (const auto &s : sizes) {
        std::vector<uint32_t> fb(static_cast<size_t>(s[0]) * s[2], 0u);
        const rn_progress_view v = {fb.data(), s[0], s[1], s[2], s[3]};
        volatile int32_t frames = 0;
        rn_progress_owner o = {};
        if (rn_progress_ours(&v, &o)) { printf("%ux%u: ours before the claim\n", s[1], s[2]); bad++; }
        rn_progress_claim(&v, &o, &frames);
        // the driver maps the whole mode; in a shorter mapping only the place of the marks is checked
        if (s[3] == s[2]) for (uint32_t t = 0; t < 100; t++) { if (t % 10 == 0) draw(v, true); rn_splash_title(&v, t, &o); rn_splash_bar(&v, t, &o); }
        if (!rn_progress_ours(&v, &o)) { printf("%ux%u: the text covers a mark\n", s[1], s[2]); bad++; }
        for (uint32_t i = 0; i < kRNProgressMarks; i++) {
            if (o.at[i] % s[0] >= s[1] || o.at[i] / s[0] >= s[3] || o.at[i] / s[0] >= s[2]) { printf("%ux%u: mark %u is outside\n", s[1], s[2], i); bad++; continue; }
            for (uint32_t desktop : {0u, 0xFF000000u, 0xFFFFFFFFu, 0xFF1E1E1Eu}) {
                fb[o.at[i]] = desktop;
                if (rn_progress_ours(&v, &o)) { printf("%ux%u: mark %u drawn over with %08x and still ours\n", s[1], s[2], i, desktop); bad++; }
            }
            fb[o.at[i]] = kRNProgressMark;
        }
        frames = 1;
        if (rn_progress_ours(&v, &o)) { printf("ours after a frame of the GPU\n"); bad++; }
    }
    {   // the title and the bar: over black and the flat title only, nothing of the flat title or of a step before is left, and nothing is drawn once macOS shows frames
        std::vector<uint32_t> image(1920 * 1080), fb, black(image.size(), 0u);
        splash(image, 1920, 1920, 1080);
        const size_t under = 330u * 1920;                                      // the flat title is above this line, the author's name below it
        fb = image;
        art({fb.data(), 1920, 1920, 1080, 1080}, 0, 1);
        art({black.data(), 1920, 1920, 1080, 1080}, 0, 1);
        size_t left = 0, covered = 0;
        for (size_t i = 0; i < fb.size(); i++) (i < under ? left : covered) += i < under ? fb[i] != black[i] : image[i] != 0 && fb[i] != image[i];
        if (left || covered) { printf("%zu pixels of the flat title left, %zu of the rest of the splash covered\n", left, covered); bad++; }
        for (uint32_t t = 1; t < 200; t++) {
            art({fb.data(), 1920, 1920, 1080, 1080}, t, t + 1);
            size_t old = 0, lost = 0;
            for (size_t i = under; i < fb.size(); i++) lost += image[i] != 0 && fb[i] != image[i];
            for (size_t i = 0; i < 1920; i++) old += fb[136u * 1920 + i] != 0 && rn_splash_lift(t) == 0;       // above the title at rest
            if (old || lost) { printf("tick %u: %zu pixels of an older title, %zu of the splash covered\n", t, old, lost); bad++; break; }
        }
        // the desktop comes in the middle of it: from then on nothing is drawn
        std::vector<uint32_t> desktop(image.size(), 0u);
        const rn_progress_view v = {desktop.data(), 1920, 1920, 1080, 1080};
        rn_progress_owner o;
        rn_progress_claim(&v, &o, &kNoFrames);
        for (uint32_t t = 0; t < 30; t++) { rn_splash_title(&v, t, &o); rn_splash_bar(&v, t, &o); }
        desktop.assign(desktop.size(), 0xFF1E1E1Eu);
        for (uint32_t t = 30; t < 100; t++) { rn_splash_title(&v, t, &o); rn_splash_bar(&v, t, &o); }
        for (uint32_t p : desktop) if (p != 0xFF1E1E1Eu) { printf("drawn over the desktop\n"); bad++; break; }
    }
    printf(bad ? "progress_test: %d failure(s)\n" : "progress_test: ok\n", bad);
    return bad != 0;
}
