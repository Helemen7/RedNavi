// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Host test of RedNavi/rn_dp_stream.h, with the timings of an iiyama PL3486WQ and the registers read on an RX 7700 XT.
#include <initializer_list>
#include <stdio.h>
#include "../../RedNavi/rn_dp_stream.h"
#include "../../RedNavi/rn_dsc.h"

static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)

static rn_mode mode(uint32_t clk, uint16_t ha, uint16_t ht, uint16_t hfp, uint16_t hs, uint16_t va, uint16_t vt, uint16_t vfp, uint16_t vs, uint16_t hz) {
    rn_mode m {};
    m.pclk_khz = clk; m.hactive = ha; m.htotal = ht; m.hfp = hfp; m.hsync = hs; m.hbp = static_cast<uint16_t>(ht - ha - hfp - hs);
    m.vactive = va; m.vtotal = vt; m.vfp = vfp; m.vsync = vs; m.vbp = static_cast<uint16_t>(vt - va - vfp - vs); m.refresh_hz = hz;
    return m;
}

int main() {
    const rn_mode w60 = mode(334120, 3440, 3760, 48, 32, 1440, 1481, 3, 10, 60), w100 = mode(533170, 3440, 3600, 48, 32, 1440, 1481, 3, 10, 100),
                  w120 = mode(676810, 3440, 3760, 48, 32, 1440, 1500, 3, 10, 120), w240 = mode(1283050, 3440, 3600, 48, 32, 1440, 1485, 3, 10, 240),
                  q240 = mode(966810, 2560, 2720, 48, 32, 1440, 1481, 3, 5, 240);
    rn_dp::Try t[3];
    CHECK(rn_dp::tries(w60, 0x1e, t) == 3 && t[0].rate == 0x14 && t[0].bpc == 10 && t[0].onePixel && t[1].rate == 0x14 && t[1].bpc == 8 && !t[1].onePixel);
    CHECK(rn_dp::tries(w100, 0x1e, t) == 2 && t[0].rate == 0x14 && t[0].bpc == 8 && t[1].rate == 0x1e);
    CHECK(rn_dp::tries(w120, 0x1e, t) == 2 && t[0].rate == 0x14 && t[0].bpc == 8 && !t[0].onePixel && t[1].rate == 0x1e && t[1].bpc == 8);
    CHECK(rn_dp::tries(q240, 0x1e, t) == 1 && t[0].rate == 0x1e && t[0].bpc == 8);
    CHECK(rn_dp::tries(w240, 0x1e, t) == 2 && t[0].rate == 0x1e && t[0].bpc == 6 && !t[0].onePixel && t[1].bpc == 6);
    CHECK(rn_dp::tries(w240, 0x14, t) == 0);                                   // not on HBR2
    CHECK(!rn_dp::fits(w240, 0x1e, 8) && !rn_dp::fits(w120, 0x14, 10));        // ten bits at 120 Hz do not fit the firmware's link
    // A monitor of DisplayPort 1.1 (HBR, no HBR2) and a link of two lanes: never faster than the monitor, never more than the lanes carry.
    const rn_mode hd60 = mode(148500, 1920, 2200, 88, 44, 1080, 1125, 4, 5, 60);
    CHECK(rn_dp::maxRateOf(0x0a, false) == 0x0a && rn_dp::maxRateOf(0x06, false) == 0x06 && rn_dp::maxRateOf(0x14, false) == 0x14);
    CHECK(rn_dp::maxRateOf(0x1e, true) == 0x1e && rn_dp::maxRateOf(0x1e, false) == 0x14);
    CHECK(rn_dp::tries(hd60, 0x0a, t) == 2 && t[0].rate == 0x0a && t[0].bpc == 10 && t[1].rate == 0x0a && t[1].bpc == 8);
    CHECK(rn_dp::tries(w120, 0x0a, t) == 0);
    CHECK(rn_dp::tries(w120, 0x14, t, 2) == 0 && rn_dp::tries(w60, 0x14, t, 2) == 1 && t[0].bpc == 8);
    const uint8_t two[] = {0x77, 0x00}, four[] = {0x77, 0x77}, cr[] = {0x11, 0x11};
    CHECK(rn_dp::lanesHave(two, 2, 7) && !rn_dp::lanesHave(two, 4, 7) && rn_dp::lanesHave(four, 4, 7) && rn_dp::lanesHave(cr, 4, 1) && !rn_dp::lanesHave(cr, 4, 7));
    rn_mode bad = w240; bad.hbp++;
    CHECK(rn_dp::tries(bad, 0x1e, t) == 0);

    // The firmware's registers with its picture on (dp-fw-regs).
    rn_dp::Format f = rn_dp::format(w60, 10, true);
    CHECK(f.dtoPhase == 0x13ea4440 && f.rateDiv == (0xdb6 & 7) && f.pixelFormat == 0x02000000 && f.msa == 0x40000000 && f.vidTiming == 0x100 && f.fifoMode == 0);
    // Linux's at 1920x1080 at 60 Hz (the replay table).
    const rn_mode hd = mode(148500, 1920, 2200, 88, 44, 1080, 1125, 4, 5, 60);
    f = rn_dp::format(hd, 10, false);
    CHECK(f.rateDiv == (0xdb2 & 7) && f.pixelFormat == 0x42000000 && f.msa == 0x40000000 && f.vidTiming == 0x500 && f.fifoMode == 0x100 && f.fmtDepth == 0xd100 && f.dynExp == 1 && f.fmtControl == 0);
    f = rn_dp::format(w240, 6, false);
    CHECK(f.dtoPhase == 641525000 && f.dtoPhase < 0x2ab77490 && f.pixelFormat == 0x40000000 && f.msa == 0 && f.fmtDepth == 0xe100 && f.fmtControl == 0x2f00 && f.dynExp == 0);
    f = rn_dp::format(w120, 8, false);
    CHECK(f.pixelFormat == 0x41000000 && f.msa == 0x20000000 && f.fmtDepth == 0xc900 && f.dynExp == 0x11);

    // The start-up of the plane keeps its time, within the blank.
    rn_hdmi::PipeBaseline b {};
    b.mode = w60; b.vStartup = 13; b.vUpdate = 0x014003ac; b.vReady = 300;
    uint32_t pre = 0;
    rn_hdmi::PipeRegs r = rn_hdmi::computeRegs(b, w60);
    rn_dp::keepStartupTime(r, b, w60, 0x10080000, &pre);
    CHECK(r.vStartup == 13 && pre == 0x10080000);
    r = rn_hdmi::computeRegs(b, w240);
    CHECK(r.vStartup == 13);
    rn_dp::keepStartupTime(r, b, w240, 0x10080000, &pre);
    CHECK(r.vStartup == 44 && (pre >> 24) == 0x10 * 44 / 13 && (pre & 0xffffff) == 0x080000);
    CHECK((r.vtgControl >> 31) && (r.vtgControl & 0x7fff) == 2 && ((r.vtgControl >> 16) & 0x7fff) == 1482);      // 44 - (10 + 32), 1485 - 3
    r = rn_hdmi::computeRegs(b, w120);
    rn_dp::keepStartupTime(r, b, w120, 0x10080000, &pre);
    CHECK(r.vStartup == 27);                                                   // 13 lines of 11.25 us in lines of 5.56 us
    int changed = 0;
    const uint32_t dentist = rn_dispclk_register(0x2e192e2e, &w240, &changed);
    CHECK(changed && (dentist & 0x7f) == 0x0d);                                // 4300 / 3.25 = 1323 MHz
    CHECK(rn_dispclk_khz(dentist) / 1000 == 1323 && rn_dispclk_khz(0x2e192e2e) / 1000 == 373);
    // The clock asked of the SMU is the one the divider gives, never less, for every mode of the monitor.
    const rn_mode fast[] = {w100, w120, w240, q240};
    for (const rn_mode &m : fast) {
        const uint32_t v = rn_dispclk_register(0x2e192e2e, &m, &changed);
        CHECK(changed && rn_dispclk_khz(v) >= m.pclk_khz + m.pclk_khz / 100 && rn_dispclk_khz(v) < 1950000);
    }
    CHECK(rn_dispclk_khz(rn_dispclk_register(0x2e192e2e, &w120, &changed)) / 1000 == 716);
    CHECK(rn_dp::deepSleepMhz(w240) == 93 && rn_dp::deepSleepMhz(w60) == 25);
    // Linux on the same card at 3840x2160 at 144 Hz, 1263.7 MHz on one pipe (docs/logs/navi32/rx7700xt-gigabyte/dcn_pipe.txt): two pixels a cycle.
    f = rn_dp::format(mode(1263706, 3840, 4020, 48, 32, 2160, 2183, 2, 3, 144), 10, false);
    CHECK(f.rateDiv == (0x32 & 7) && f.pixelFormat == 0x42000000 && f.vidTiming == 0x500 && f.fifoMode == (0x11d & 0x100) && f.dtoPhase / 1000000 == 631);
    // DSC: before the 6 bit way at 240 Hz and nowhere else.
    CHECK(rn_dp::compressedFirst(t, rn_dp::tries(w240, 0x1e, t), 10) == 3 && t[0].dsc && t[0].rate == 0x1e && t[0].bpc == 10 && !t[0].onePixel);
    CHECK(!t[1].dsc && t[1].bpc == 6 && t[1].rate == 0x1e && !t[2].dsc && t[2].bpc == 6);
    CHECK(rn_dp::compressedFirst(t, rn_dp::tries(w120, 0x1e, t), 10) == 2 && !t[0].dsc && !t[1].dsc);
    CHECK(rn_dp::compressedFirst(t, rn_dp::tries(w60, 0x1e, t), 10) == 3 && !t[0].dsc && t[0].onePixel);
    CHECK(rn_dp::compressedFirst(t, 0, 10) == 0);
    CHECK(static_cast<uint64_t>(w240.pclk_khz) * 16 * 100 < 0x1eull * 864000 * 97 * 95 / 100);                     // 16 bits per pixel and FEC fit HBR3
    for (unsigned bpc = 8; bpc <= 10; bpc += 2) {
        const rn_dsc::Setup *d = rn_dsc::find(3440, 1440, bpc);
        CHECK(d && d->bpc == bpc && d->sliceWidth * 4 == 3440 && d->bytesPerPixel == 0x20000000);
        if (!d) continue;
        const uint8_t *q = d->pps;                                             // what the monitor is told is what the engine is given
        CHECK(q[0] == 0x12 && q[3] == ((bpc << 4) | 13) && q[4] == 0x31 && q[5] == 0 && (q[6] << 8 | q[7]) == 1440 && (q[8] << 8 | q[9]) == 3440);
        CHECK((q[10] << 8 | q[11]) == 120 && (q[12] << 8 | q[13]) == 860 && (q[14] << 8 | q[15]) == 860 * 2);
        CHECK(d->regs[8].offset == 0x3010 && d->regs[8].value == ((1440u << 16) | 3440u) && d->regs[9].offset == 0x3011 && d->regs[9].value == ((120u << 16) | 860u));
        CHECK(d->regs[3].offset == 0x300a && ((d->regs[3].value >> 4) & 3) == 3 && (d->regs[3].value >> 16) == 1440 / 120 - 1);
        for (unsigned i = 0; i < 29; i++) CHECK(d->regs[i].offset >= 0x3001 && d->regs[i].offset <= 0x3024 && (!i || d->regs[i].offset > d->regs[i - 1].offset));
        const uint32_t after = rn_dsc::dstAfterScaler(*d, 3440, 3600, 1283050);
        CHECK((after >> 16) == 0 && (after & 0x1fff) >= 255 && (after & 0x1fff) < 281);                             // just under a line of 2.8 us
    }
    CHECK(!rn_dsc::find(3440, 1440, 6) && !rn_dsc::find(2560, 1440, 10));
    // DPCD 60h..6Fh and 90h of the PL3486WQ.
    uint8_t sink[16] = {0x05, 0x21, 0x00, 0x04, 0x0b, 0x04, 0x09, 0x00, 0x80, 0x1f, 0x0e, 0x11, 0x08, 0x00, 0x21, 0x08};
    CHECK(rn_dsc::sinkOk(sink, 0xff, 10) && rn_dsc::sinkOk(sink, 0xff, 8) && !rn_dsc::sinkOk(sink, 0, 10));
    sink[4] = 0x03; CHECK(!rn_dsc::sinkOk(sink, 0xff, 10)); sink[4] = 0x0b;
    sink[1] = 0x11; CHECK(!rn_dsc::sinkOk(sink, 0xff, 10));
    {   // A deferred transfer is made again at most seven times, everything else ends at once.
        int asked = 0, paused = 0, answers = 0; uint32_t code = rn_dp::aux_defer;
        const auto go = [&](int good_after) { asked = paused = 0; answers = good_after; return rn_dp::untilAnswered([&](uint32_t *r) { asked++; *r = asked > answers ? 0 : code; return asked > answers; }, [&] { paused++; }); };
        CHECK(go(0) && asked == 1 && !paused);
        CHECK(go(1) && asked == 2 && paused == 1);
        CHECK(go(7) && asked == 8 && paused == 7);
        CHECK(!go(8) && asked == 8 && paused == 7);
        for (uint32_t other : {0u, 1u, 3u, 8u, 0xffu}) { code = other; CHECK(!go(1) && asked == 1 && !paused); }       // NACK, I2C codes, no answer
    }
    printf(failures ? "dp_stream_test: %d failure(s)\n" : "dp_stream_test: ok\n", failures);
    return failures != 0;
}
