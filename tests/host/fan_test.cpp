// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Host test of RedNavi/rn_fan.h: the offsets against Linux, the text form of a curve, what is refused, and that a table never names anything but the fan.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include "rn_fan.h"

using namespace rn_fan;

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failed++; } } while (0)

int main() {
    // offsetof in Linux 6.17's own headers
    CHECK(offsetof(table, pwm) == 32 && offsetof(table, minPwm) == 44 && offsetof(table, zeroRpm) == 52 && offsetof(table, mode) == 54 && offsetof(table, spare) == 56);
    CHECK(offsetof(limits, pwm) == 22 && offsetof(limits, minPwm) == 24 && offsetof(limits, zeroRpm) == 32);
    CHECK(kLimitsMinAt == 3760 && kLimitsMaxAt == 3848 && kLimitsMaxAt - kLimitsMinAt == sizeof(limits) && kLimitsMaxAt + sizeof(limits) <= kPptableBytes);

    CHECK(known(13, 0, 10) && known(13, 0, 0) && !known(13, 0, 7) && !known(14, 0, 0) && !known(0, 0, 0));

    limits lo = {}, hi = {};
    lo.temp = 25; lo.pwm = 15; hi.temp = 100; hi.pwm = 100; hi.features = kFeatureCurve | kFeatureZeroRpm;
    CHECK(!limitsWrong(lo, hi));
    { limits x = hi; x.features = 0; CHECK(limitsWrong(lo, x)); }
    { limits x = hi; x.pwm = 255; CHECK(limitsWrong(lo, x)); }
    { limits x = hi; x.temp = 20; CHECK(limitsWrong(lo, x)); }
    { limits zero = {}; CHECK(limitsWrong(zero, zero)); }

    curve c;
    CHECK(parse("50:20 65:28 75:38 85:55 95:100", c) && c.zeroRpm == -1 && c.temp[0] == 50 && c.pwm[4] == 100 && !curveWrong(c, lo, hi));
    CHECK(parse("50:20 65:28 75:38 85:55 95:100 zero=0", c) && c.zeroRpm == 0 && !curveWrong(c, lo, hi));
    for (const char *bad : {"", "read", "50:20", "50:20 65:28 75:38 85:55", "50:20 65:28 75:38 85:55 95:100 ", "50:20 65:28 75:38 85:55 95:100 99:100", "50:20  65:28 75:38 85:55 95:100",
                            "50:20 65:28 75:38 85:55 95:1000", "50:20 65:28 75:38 85:55 95:256", "-50:20 65:28 75:38 85:55 95:100", "50:20 65:28 75:38 85:55 95:100 zero=2",
                            "50:20 65:28 75:38 85:55 95:100 zero=", "50:20 65:28 75:38 85:55 95:100 zero=01", "50;20 65:28 75:38 85:55 95:100"}) CHECK(!parse(bad, c));
    const std::string good = "50:20 65:28 75:38 85:55 95:100 zero=1";
    for (size_t n = 0; n < good.size(); n++) if (n != good.size() - 7) CHECK(!parse(good.substr(0, n).c_str(), c) || curveWrong(c, lo, hi));      // cut short anywhere (but at its last point): refused

    const auto refused = [&](const char *s) { return !parse(s, c) || curveWrong(c, lo, hi) != nullptr; };
    CHECK(refused("20:20 65:28 75:38 85:55 95:100"));      // under the card's lowest temperature
    CHECK(refused("50:10 65:28 75:38 85:55 95:100"));      // under its lowest speed
    CHECK(refused("50:20 50:28 75:38 85:55 95:100"));
    CHECK(refused("50:30 65:28 75:38 85:55 95:100"));
    CHECK(refused("50:20 65:28 75:38 85:55 95:60"));       // too slow at the end
    CHECK(refused("50:20 65:28 75:38 85:55 101:100"));
    { limits x = hi; x.features = kFeatureCurve; CHECK(parse("50:20 65:28 75:38 85:55 95:100 zero=0", c) && curveWrong(c, lo, x)); }

    // The boot-arg form
    const auto boots = [](const char *s, std::string &out) { char b[kBootTextBytes] = {}; strncpy(b, s, sizeof(b) - 1); const bool ok = bootText(b); out = b; return ok; };
    std::string text;
    CHECK(boots("50:25,65:35,75:45,85:60,95:100,zero=0", text) && text == "50:25 65:35 75:45 85:60 95:100 zero=0" && parse(text.c_str(), c) && c.zeroRpm == 0 && !curveWrong(c, lo, hi));
    CHECK(boots("50:25,65:35,75:45,85:60,95:100", text) && boots("100:100,100:100,100:100,100:100,100:100,zero=0", text) && text.size() == 46);
    for (const char *bad : {"", "1", "\x01", "read", "factory", ",", "50:25", "50:25,65:35,75:45,85:60", "50:25,65:35,75:45,85:60,95:100,", "50:25 65:35,75:45,85:60,95:100", "50:25,,65:35,75:45,85:60,95:100",
                            "50:25,65:35,75:45,85:60,95:100,zero=0,99:100,99:100,99:100,99:100,99:100,99:100"}) CHECK(!boots(bad, text));

    // Only the fan is named, and everything else is what the card had.
    table boot;
    for (size_t i = 0; i < sizeof(boot); i++) reinterpret_cast<uint8_t *>(&boot)[i] = static_cast<uint8_t>(i * 7 + 3);
    boot.zeroRpm = 1;
    parse("50:20 65:28 75:38 85:55 95:100 zero=0", c);
    table t = with(boot, c);
    CHECK(t.features == (kFeatureCurve | kFeatureZeroRpm) && t.mode == kManual && t.zeroRpm == 0);
    table back = t;
    back.features = boot.features; back.mode = boot.mode; back.zeroRpm = boot.zeroRpm;
    memcpy(back.temp, boot.temp, kPoints); memcpy(back.pwm, boot.pwm, kPoints);
    CHECK(!memcmp(&back, &boot, sizeof(boot)));
    c.zeroRpm = -1;
    CHECK(with(boot, c).features == kFeatureCurve && with(boot, c).zeroRpm == boot.zeroRpm);
    CHECK(factory(boot, false).features == kFeatureCurve && factory(boot, true).features == (kFeatureCurve | kFeatureZeroRpm) && factory(boot, true).mode == kAuto && factory(boot, true).zeroRpm == 1);

    CHECK(taken(t, t));
    { table g = t; g.features = 0; CHECK(taken(t, g)); }                    // the card clears the mask
    { table g = t; g.mode = kAuto; CHECK(!taken(t, g)); }
    { table g = t; g.pwm[3]--; CHECK(!taken(t, g)); }
    { table g = t; g.zeroRpm = 1; CHECK(!taken(t, g)); }
    { table f = factory(boot, false), g = boot; g.mode = kAuto; g.zeroRpm = 0; CHECK(taken(f, g)); }

    if (!failed) printf("fan_test ok\n");
    return failed != 0;
}
