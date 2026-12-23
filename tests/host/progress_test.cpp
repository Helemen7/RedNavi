// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/rn_progress.h. Run with `make test`; with an argument it prints the text it is given, to look at the font.
#include <stdio.h>
#include <vector>
#include "rn_progress.h"

int main(int argc, char **argv) {
    int bad = 0;
    // Nothing outside the rows given and the width, for a padded surface, a narrow one and a text longer than a line.
    const uint32_t sizes[][3] = {{3456, 3440, kRNProgressRows}, {1920, 1920, kRNProgressRows}, {640, 600, 100}};
    for (const auto &s : sizes) {
        std::vector<uint32_t> fb(static_cast<size_t>(s[0]) * (s[2] + 64), 0xAAAAAAAAu);
        char text[kRNProgressCols + 41];
        for (unsigned i = 0; i < sizeof(text) - 1; i++) text[i] = static_cast<char>('A' + i % 26);
        text[sizeof(text) - 1] = 0;
        for (uint32_t l = 0; l < kRNProgressLines; l++) rn_progress_line(fb.data(), s[0], s[1], s[2], l, text, 1, 0);
        for (size_t i = 0; i < fb.size(); i++)
            if (fb[i] != 0xAAAAAAAAu && (i / s[0] >= s[2] || i % s[0] >= s[1])) { bad++; break; }
        if (fb[static_cast<size_t>(kRNProgressY) * s[0] + kRNProgressX + kRNProgressScale] != 1) bad++;      // the top of the first A
        // a shorter text removes the longer one
        rn_progress_line(fb.data(), s[0], s[1], s[2], 0, "", 1, 0);
        for (uint32_t x = kRNProgressX; x < kRNProgressX + 100; x++) if (fb[static_cast<size_t>(kRNProgressY) * s[0] + x] != 0) { bad++; break; }
    }
    if (argc > 1)
        for (int y = 0; y < 7; y++, putchar('\n'))
            for (const char *c = argv[1]; *c; c++) for (int x = 0; x < 6; x++) putchar(x < 5 && (rn_glyph(*c)[y] >> (4 - x) & 1) ? '#' : ' ');
    printf(bad ? "progress_test: %d failure(s)\n" : "progress_test: ok\n", bad);
    return bad != 0;
}
