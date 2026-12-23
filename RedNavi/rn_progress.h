// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#ifndef RN_PROGRESS_H
#define RN_PROGRESS_H

// Text on the splash screen (boot-arg rednavi_progress=1): the last steps of the start and a line that changes every half second. For a boot that stops on the splash with no SSH
// on a machine whose NVRAM does not keep the trace after a power cycle (seen on an RX 7700 XT machine, 2026-12-23): a photo of the screen then names the step, and a line that
// stands still tells a machine that hangs from one that only never gets to the desktop.
#include <stdint.h>

#define kRNProgressLines 16u
#define kRNProgressCols  72u
#define kRNProgressScale 3u          // a character cell is 6x9 dots of 3x3 pixels
#define kRNProgressX     24u
#define kRNProgressY     24u
#define kRNProgressRows  (kRNProgressY + kRNProgressLines * 9u * kRNProgressScale)     // rows of the surface the text can touch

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
                         comma[7] = {0, 0, 0, 0, 12, 4, 8}, equal[7] = {0, 0, 31, 0, 31, 0, 0}, quote[7] = {4, 4, 8, 0, 0, 0, 0}, box[7] = {31, 17, 17, 17, 17, 17, 31};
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
        default: return box;
    }
}

// One line of text into an XRGB8888 surface, the whole line's background included, so that a shorter text removes the longer one before it.
// `pitch` and `width` are in pixels; `rows` is what is mapped, nothing is written past it.
static inline void rn_progress_line(volatile uint32_t *fb, uint32_t pitch, uint32_t width, uint32_t rows, uint32_t line, const char *text, uint32_t ink, uint32_t ground) {
    bool ended = false;
    for (uint32_t col = 0; col < kRNProgressCols; col++) {
        if (!ended && !text[col]) ended = true;
        const uint8_t *g = rn_glyph(ended ? ' ' : text[col]);
        const uint32_t x0 = kRNProgressX + col * 6u * kRNProgressScale, y0 = kRNProgressY + line * 9u * kRNProgressScale;
        for (uint32_t y = 0; y < 9u * kRNProgressScale; y++) {
            const uint32_t gy = y / kRNProgressScale;
            if (y0 + y >= rows) return;
            for (uint32_t x = 0; x < 6u * kRNProgressScale; x++) {
                const uint32_t gx = x / kRNProgressScale;
                if (x0 + x >= width) break;
                fb[(y0 + y) * pitch + x0 + x] = gy < 7u && gx < 5u && (g[gy] >> (4u - gx) & 1u) ? ink : ground;
            }
        }
    }
}

#endif
