// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors

#ifndef RN_SPLASH_ART_H
#define RN_SPLASH_ART_H

// The moving parts of the splash screen that shows the steps of the start (boot-arg rednavi_progress=1), made of the characters of rn_progress.h: the title as 3D letters that
// step up and down, in the place of the flat title of the image, and an arrow that runs through a bar below LOADING.
// `tick` counts every 50 ms from 0. Before every row the owner of the surface is checked, so that nothing is left on the desktop when macOS starts to draw in the middle of it.
#include "rn_progress.h"

#define kRNSplashTickMs    50u
#define kRNSplashTitleRows 23
#define kRNSplashTitleCols 188
#define kRNSplashBarCols   40u

// One row of characters of 6x9 pixels, each with its own colour, on black. Written line by line from left to right, which suits the write-combined mapping.
static inline void rn_splash_row(const struct rn_progress_view *v, int32_t x, int32_t y, uint32_t cols, const char *text, const uint32_t *ink) {
    const int32_t w = static_cast<int32_t>(v->width), h = static_cast<int32_t>(v->rows < v->height ? v->rows : v->height);
    for (int32_t dy = 0; dy < 9; dy++) {
        if (y + dy < 0 || y + dy >= h) continue;
        volatile uint32_t *line = v->fb + static_cast<uint32_t>(y + dy) * v->pitch;
        for (uint32_t c = 0; c < cols; c++) {
            const uint32_t bits = dy < 7 ? rn_glyph(text[c])[dy] : 0u;
            for (int32_t dx = 0; dx < 6; dx++) {
                const int32_t px = x + static_cast<int32_t>(c) * 6 + dx;
                if (px >= 0 && px < w) line[px] = dx < 5 && (bits >> (4 - dx) & 1u) ? ink[c] : 0u;
            }
        }
    }
}

// How far the title is up, in pixels: a rest, a step up, a rest, a step down, 2.25 s in all.
static inline int32_t rn_splash_lift(uint32_t tick) {
    static const uint8_t up[4] = {3, 9, 12, 15}, down[4] = {12, 9, 3, 0};
    const uint32_t t = tick % 45u;
    return t < 19u ? 0 : t < 23u ? up[t - 19u] : t < 40u ? 15 : t < 44u ? down[t - 40u] : 0;
}

// The title: # / \ | are the white faces of the letters, = their red fronts, : their dark red sides.
static const char *const kRNSplashTitle[kRNSplashTitleRows] = {
    "                             //##############/    /################/  #############/      #######|     ####\\       ########\\      :\\####\\    \\#####\\  \\\\#####\\\\",
    "                           //################/  /#################/: /###############     ########|    #####       #########\\     ::\\\\####\\  :\\#####\\ ::\\######\\",
    "                          /#####/=====/#####/: /#####/============::/######/===/######    #########|   \\####\\      \\####\\####\\    ::::\\#####\\::\\#####\\::::\\######\\",
    "                        /######::===/#####/:::/#####/:============::######/=====######|   ##########|  \\#####      \\#####:\\####\\  ::::::\\####\\::\\#####\\:::::\\######\\",
    "                      /#####/::::=/######/::/######/::============:/######:=====#######  |#####|#####| :#####\\     \\#####\\:\\####\\ ::::::::\\####\\:\\#####\\:::::\\#######\\",
    "                    /###################:::/###############=======/######/:====/######|  |#####||##### :######     :#####\\::\\####\\ ::::::::\\#####\\:#####\\::::::#########",
    "                  ###################/::::/###############/======/#######::====#######|  |#####|:|#####:\\#####\\    :###############  ::::::::\\####\\\\#####\\:::::::\\########",
    "                ##################//::::/########========:::     #######/::   /#######|  |#####|::#####\\\\#####\\    :\\###############\\ :::::::::\\##########\\:::::::\\########\\",
    "              /######/#/#########::::::/######/:==========:     /#######:::   /#######:  |#####|::|#####\\######     \\################\\  ::::::::\\##########\\::::::::\\########\\",
    "            /#######/:/#######/==:::::/######/::==========:    /#######/::   /#######/:  ######|:::|###########\\    \\##################\\ :::::::::\\#########\\:::::::::\\########\\",
    "          /#######/::/#######/:==:::/#######/:::==========:    ########:::  /#######/::  ######|::::|###########    \\#######\\===\\#######\\  ::::::::\\\\########\\:::::::::\\#########\\",
    "        /#######/::::########::==::/######################/   /#######/####/#######/::   ######| ::::|##########\\   :########\\==:\\#######\\  :::::::::\\#########::::::::::\\########\\\\",
    "      //######/:::::########/::==:/#######################:  /####################/:::   ######| :::::|#########\\   :########\\==::\\########\\  :::::::::\\########\\::::::::::\\########\\\\",
    "    //#######/:::::########/:::=/########################/: /###################/:::::  |######|  :::::##########   :\\########==::::########\\  :::::::::\\########\\ :::::::::\\\\########\\",
    "   /########::::::/#######/::::/########################/:: ###################/::::::  |######|   :::::#########\\   \\########\\=:::::\\#######\\  ::::::::::########\\ ::::::::::\\#########\\",
    " /#######/:::::::/########::::/########################/:::/#################/::::::::  |#######   :::::\\#########   :#########=::::::\\#######\\   ::::::::::\\######\\  ::::::::::\\#########\\",
    "=========:::::::==========:::===========================:::===================:::::::    =======    :::::=========   :========= ::::::==========   :::::::::========   ::::::::::===========",
    "=========:::::::==========:::===========================:::===================::::::     =======     ::::=========   :=========  :::::==========     :::::::========     ::::::::===========",
    "=========:::::::==========::: ==========================:::===================:::::      =======     ::::=========   :=========   ::::==========      ::::::========      :::::::===========",
    "=========::::::  =========::  ==========================:: ===================::::       =======      :::=========   :=========    :::==========       :::::========        :::::===========",
    "=========::::    =========::  ==========================:  ===================:::        =======       ::=========    =========     ::==========         :::========         ::::===========",
    "=========:::     =========:   ==========================   ===================:          =======        :=========    =========      :==========          ::========           ::===========",
    "=========:       =========    ==========================   ===================           =======        :=========    =========       ==========            ========            :===========",
};

// Drawn when it moves, and at tick 0, where it covers the flat title. In a mode without room for it the flat title stays.
static inline void rn_splash_title(const struct rn_progress_view *v, uint32_t tick, const struct rn_progress_owner *o) {
    if (tick && rn_splash_lift(tick) == rn_splash_lift(tick - 1u)) return;
    const int32_t x = (static_cast<int32_t>(v->width) - kRNSplashTitleCols * 6) / 2,
                  rest = (static_cast<int32_t>(v->height) - 1080) / 2 + 147, y = rest - rn_splash_lift(tick);
    if (x <= 0 || rest - 24 <= 0) return;                                         // 24: the step and the empty row above
    char text[kRNSplashTitleCols];
    uint32_t ink[kRNSplashTitleCols];
    for (int32_t r = -1; r <= kRNSplashTitleRows; r++) {                        // an empty row above and one below remove the title from where it was before the step
        const char *from = r >= 0 && r < kRNSplashTitleRows ? kRNSplashTitle[r] : "";
        for (int32_t c = 0; c < kRNSplashTitleCols; c++) {
            text[c] = *from ? *from++ : ' ';
            ink[c] = text[c] == '=' ? 0xE02828u : text[c] == ':' ? 0x8A1818u : 0xF2F2F2u;
        }
        if (!rn_progress_ours(v, o)) return;
        rn_splash_row(v, x, y + r * 9, kRNSplashTitleCols, text, ink);
    }
}

// The bar says that the machine is alive, not how far the start is: the number of steps differs between boots. Not drawn in a mode without room for it above the counters.
static inline void rn_splash_bar(const struct rn_progress_view *v, uint32_t tick, const struct rn_progress_owner *o) {
    const int32_t x = (static_cast<int32_t>(v->width) - static_cast<int32_t>(kRNSplashBarCols + 2u) * 12) / 2 + 1, y = (static_cast<int32_t>(v->height) - 1080) / 2 + 958;
    if (x <= 0 || y <= 0 || y + 18 > rn_progress_status_y(v) || !rn_progress_ours(v, o)) return;
    const uint32_t head = tick % (kRNSplashBarCols + 8u);                       // the tail of eight leaves the bar before the arrow comes back
    for (uint32_t c = 0; c < kRNSplashBarCols + 2u; c++) {
        const bool end = c == 0u || c == kRNSplashBarCols + 1u;
        const uint32_t behind = head - (c - 1u);                               // cells behind the arrow, huge before it
        const char text[2] = {c == 0u ? '[' : end ? ']' : behind == 0u ? '>' : behind <= 8u ? '=' : '-', 0};
        rn_progress_text(v, x + static_cast<int32_t>(c) * 12, y, 1u, 2u, text, end ? 0xC8C8C8u : behind <= 8u ? 0xFF4040u : 0x505050u);
    }
}

#endif
