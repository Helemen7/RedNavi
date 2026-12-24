// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#ifndef RN_PROGRESS_H
#define RN_PROGRESS_H

// The steps of the start inside the splash screen (boot-arg rednavi_progress=1): the last steps between the title and LOADING, dots after LOADING that move every half second,
// and the counters in the lower right corner, opposite the line on the left. For a boot that stops on the splash with no SSH on a machine whose NVRAM does not keep the trace after
// a power cycle (seen on an RX 7700 XT machine, 2026-12-23): a photo of the screen then names the step, and a counter that stands still tells a machine that hangs from one that
// only never gets to the desktop.
//
// Positions are those of assets/splash_1920x1080.png, which fillScanout puts in the middle of the mode; the character cells (6x9 dots) have the size of the image's own text.
#include <stdint.h>

#define kRNProgressSteps 14u          // lines of steps, fewer in a mode too low for them
#define kRNProgressCols  60u

// The surface: `pitch`, `width` and `height` in pixels; `rows` is what is mapped, nothing is written past it.
struct rn_progress_view { volatile uint32_t *fb; uint32_t pitch, width, height, rows; };

// Whose surface it is. A GPU frame is counted in `frames`. But without the accelerator, or before it starts (rednavi_accel2_delay), WindowServer draws the desktop with the CPU into
// this same surface, and nothing tells the driver. So eight pixels along the edges get a value that looks black and that nobody else draws: once one of them has changed, macOS has
// drawn here and the surface is no longer the splash screen's.
#define kRNProgressMarks 8u
#define kRNProgressMark  0x00010203u
struct rn_progress_owner { const volatile int32_t *frames; uint32_t at[kRNProgressMarks]; };      // `at`: pixels from the start of the surface, so a mode change does not move them

static inline void rn_progress_claim(const struct rn_progress_view *v, struct rn_progress_owner *o, const volatile int32_t *frames) {
    const uint32_t right = v->width - 1u, bottom = (v->rows < v->height ? v->rows : v->height) - 1u;
    const uint32_t x[kRNProgressMarks] = {0u, right / 2u, right, 0u, right, 0u, right / 2u, right}, y[kRNProgressMarks] = {0u, 0u, 0u, bottom / 2u, bottom / 2u, bottom, bottom, bottom};
    o->frames = frames;
    for (uint32_t i = 0; i < kRNProgressMarks; i++) { o->at[i] = y[i] * v->pitch + x[i]; v->fb[o->at[i]] = kRNProgressMark; }
}

static inline bool rn_progress_ours(const struct rn_progress_view *v, const struct rn_progress_owner *o) {
    if (!o->frames || *o->frames) return false;
    for (uint32_t i = 0; i < kRNProgressMarks; i++) if ((v->fb[o->at[i]] & 0x00FFFFFFu) != kRNProgressMark) return false;
    return true;
}

// 5x7 glyphs, one byte a row, bit 4 is the left dot. Lower case is drawn as upper case, anything unknown as a box.
static inline const uint8_t *rn_glyph(char c) {
    static const uint8_t letters[26][7] = {
        {14, 17, 17, 31, 17, 17, 17}, {30, 17, 17, 30, 17, 17, 30}, {14, 17, 16, 16, 16, 17, 14}, {30, 17, 17, 17, 17, 17, 30}, {31, 16, 16, 30, 16, 16, 31},
        {31, 16, 16, 30, 16, 16, 16}, {14, 17, 16, 23, 17, 17, 15}, {17, 17, 17, 31, 17, 17, 17}, {14, 4, 4, 4, 4, 4, 14},      {7, 2, 2, 2, 2, 18, 12},
        {17, 18, 20, 24, 20, 18, 17}, {16, 16, 16, 16, 16, 16, 31}, {17, 27, 21, 21, 17, 17, 17}, {17, 25, 21, 19, 17, 17, 17}, {14, 17, 17, 17, 17, 17, 14},
        {30, 17, 17, 30, 16, 16, 16}, {14, 17, 17, 17, 21, 18, 13}, {30, 17, 17, 30, 20, 18, 17}, {15, 16, 16, 14, 1, 1, 30},   {31, 4, 4, 4, 4, 4, 4},
        {17, 17, 17, 17, 17, 17, 14}, {17, 17, 17, 17, 17, 10, 4},  {17, 17, 17, 21, 21, 27, 17}, {17, 17, 10, 4, 10, 17, 17},  {17, 17, 10, 4, 4, 4, 4},
        {31, 1, 2, 4, 8, 16, 31}};
    static const uint8_t digits[10][7] = {
        {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},  {14, 17, 1, 2, 4, 8, 31},     {31, 2, 4, 2, 1, 17, 14},     {2, 6, 10, 18, 31, 2, 2},
        {31, 16, 30, 1, 1, 17, 14},   {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},     {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 2, 12}};
    static const uint8_t space[7] = {0, 0, 0, 0, 0, 0, 0}, dot[7] = {0, 0, 0, 0, 0, 12, 12}, colon[7] = {0, 12, 12, 0, 12, 12, 0}, dash[7] = {0, 0, 0, 31, 0, 0, 0},
                         under[7] = {0, 0, 0, 0, 0, 0, 31}, slash[7] = {0, 1, 2, 4, 8, 16, 0}, open[7] = {2, 4, 8, 8, 8, 4, 2}, close[7] = {8, 4, 2, 2, 2, 4, 8},
                         comma[7] = {0, 0, 0, 0, 12, 4, 8}, equal[7] = {0, 0, 31, 0, 31, 0, 0}, quote[7] = {4, 4, 8, 0, 0, 0, 0}, box[7] = {31, 17, 17, 17, 17, 17, 31},
                         bar[7] = {4, 4, 4, 4, 4, 4, 4}, hash[7] = {10, 10, 31, 10, 31, 10, 10}, back[7] = {0, 16, 8, 4, 2, 1, 0},
                         left[7] = {14, 8, 8, 8, 8, 8, 14}, right[7] = {14, 2, 2, 2, 2, 2, 14}, arrow[7] = {8, 4, 2, 1, 2, 4, 8};
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= '0' && c <= '9') return digits[c - '0'];
    switch (c) {
        case ' ': case '\0': return space;
        case '.': return dot;
        case ':': return colon;
        case '-': return dash;
        case '_': return under;
        case '/': return slash;
        case '(': return open;
        case ')': return close;
        case ',': return comma;
        case '=': return equal;
        case '\'': return quote;
        case '|': return bar;
        case '#': return hash;
        case '\\': return back;
        case '[': return left;
        case ']': return right;
        case '>': return arrow;
        default: return box;
    }
}

// `cols` characters of text with the top left corner at x, y, the background of all of them included, so that a shorter text removes the longer one before it.
static inline void rn_progress_text(const struct rn_progress_view *v, int32_t x, int32_t y, uint32_t cols, uint32_t scale, const char *text, uint32_t ink) {
    const int32_t w = static_cast<int32_t>(v->width), h = static_cast<int32_t>(v->rows < v->height ? v->rows : v->height);
    bool ended = false;
    for (uint32_t col = 0; col < cols; col++) {
        if (!ended && !text[col]) ended = true;
        const uint8_t *g = rn_glyph(ended ? ' ' : text[col]);
        for (uint32_t dy = 0; dy < 9u * scale; dy++) {
            const int32_t py = y + static_cast<int32_t>(dy);
            if (py < 0 || py >= h) continue;
            for (uint32_t dx = 0; dx < 6u * scale; dx++) {
                const int32_t px = x + static_cast<int32_t>(col * 6u * scale + dx);
                if (px < 0 || px >= w) continue;
                const uint32_t gx = dx / scale, gy = dy / scale;
                v->fb[static_cast<uint32_t>(py) * v->pitch + static_cast<uint32_t>(px)] = gy < 7u && gx < 5u && (g[gy] >> (4u - gx) & 1u) ? ink : 0u;     // the splash is black there
            }
        }
    }
}

// The two lines of counters: against the right margin of the image, or of the screen when the image is wider.
static inline int32_t rn_progress_status_y(const struct rn_progress_view *v) {
    const int32_t y = (static_cast<int32_t>(v->height) - 1080) / 2 + 994, low = static_cast<int32_t>(v->height) - 24 - 28 - 18;
    return y < low ? y : low;
}

// How many steps fit above LOADING and above the counters.
static inline uint32_t rn_progress_steps(const struct rn_progress_view *v) {
    const int32_t top = (static_cast<int32_t>(v->height) - 1080) / 2 + 460, room = (rn_progress_status_y(v) - top) / 28;
    return room < 1 ? 1u : room < static_cast<int32_t>(kRNProgressSteps) ? static_cast<uint32_t>(room) : kRNProgressSteps;
}

// Step `line` of `count`; the last one is white, the ones before it fade, but stay readable on a photo.
static inline void rn_progress_step(const struct rn_progress_view *v, uint32_t line, uint32_t count, const char *text) {
    const uint32_t age = count - 1u - line, grey = age == 0u ? 0xF2u : age < 8u ? 0xA0u - age * 6u : 0x70u;
    rn_progress_text(v, (static_cast<int32_t>(v->width) - 1920) / 2 + 768, (static_cast<int32_t>(v->height) - 1080) / 2 + 460 + static_cast<int32_t>(line) * 28, kRNProgressCols, 2u,
                     text, grey * 0x010101u);
}

static inline void rn_progress_status(const struct rn_progress_view *v, uint32_t beat, const char *upper, const char *lower) {
    static const char *const dots[4] = {"", ".", "..", "..."};
    const int32_t ox = (static_cast<int32_t>(v->width) - 1920) / 2, oy = (static_cast<int32_t>(v->height) - 1080) / 2;
    rn_progress_text(v, ox + 1032, oy + 912, 3u, 3u, dots[beat & 3u], 0x9A9A9Au);
    int32_t right = ox + 1880;
    if (right > static_cast<int32_t>(v->width) - 24) right = static_cast<int32_t>(v->width) - 24;
    const char *const text[2] = {upper, lower};
    for (uint32_t i = 0; i < 2u; i++) {
        char line[kRNProgressCols + 1u];
        uint32_t n = 0;
        while (n < kRNProgressCols && text[i][n]) n++;
        for (uint32_t c = 0; c < kRNProgressCols; c++) line[c] = c < kRNProgressCols - n ? ' ' : text[i][c - (kRNProgressCols - n)];
        line[kRNProgressCols] = 0;
        rn_progress_text(v, right - static_cast<int32_t>(kRNProgressCols * 12u) + 2, rn_progress_status_y(v) + static_cast<int32_t>(i) * 28, kRNProgressCols, 2u, line, 0x9A9A9Au);
    }
}

#endif
