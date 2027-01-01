// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Host test of RedNavi/rn_fan.h: the offsets against Linux, the text form of a curve, what is refused, and that a table never names anything but the fan.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "rn_fan.h"

using namespace rn_fan;

static int failed;

// A pretended card. `sends` and `reads` say what each message does in turn, the last one for all that follow: 0 it works, a negative errno it fails before the card has the table,
// kLate the card has the table and the answer is an error (the clock limits), kLateSilent the same without an answer, kIgnores the message is answered and nothing changes.
enum : int { kLate = -1000, kLateSilent = -1001, kIgnores = -1002 };
struct card {
    table has;
    std::vector<int> sends, reads;
    std::vector<table> got;
    size_t readCount = 0;
    static int at(const std::vector<int> &v, size_t i) { return v.empty() ? 0 : v[i < v.size() ? i : v.size() - 1]; }
    int send(const table &t) {
        const int what = at(sends, got.size());
        got.push_back(t);
        if (what == kIgnores) return 0;
        if (what && what != kLate && what != kLateSilent) return what;
        has.mode = t.mode;
        if (t.features & kFeatureZeroRpm) has.zeroRpm = t.zeroRpm;
        memcpy(has.temp, t.temp, kPoints); memcpy(has.pwm, t.pwm, kPoints);
        return what == kLate ? -EIO : what == kLateSilent ? -ETIMEDOUT : 0;
    }
    int read(table &t) {
        const int what = at(reads, readCount++);
        if (!what) t = has;
        return what;
    }
};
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

    // A fan that stays slow until the card is hot: refused for that reason, and by the curve between the points, not only at them
    const auto slow = [&](const char *s) { if (!parse(s, c)) return false; const char *why = curveWrong(c, lo, hi); return why && strstr(why, "30 % at 75 C") != nullptr; };
    CHECK(slow("96:15 97:15 98:15 99:15 100:80 zero=1") && slow("50:15 65:15 75:15 85:15 100:80"));
    CHECK(slow("50:20 65:25 75:29 85:55 95:100") && slow("50:20 65:25 75:30 85:49 95:100"));
    CHECK(slow("50:20 70:28 90:45 95:80 100:100"));        // 40 % at 85 C, with no point there
    CHECK(slow("50:20 65:25 80:32 85:55 95:100"));         // 29.67 % at 75 C is not 30 %
    CHECK(slow("76:60 80:70 85:80 90:90 95:100"));         // nothing is known below the first point
    CHECK(!refused("50:20 65:25 75:30 85:50 95:100") && !refused("50:20 70:30 90:60 95:80 100:100") && !refused("25:15 30:30 60:50 70:60 90:80"));
    CHECK(parse("50:20 70:30 90:60 95:80 100:100", c));
    CHECK(speedAt(c, 49, 15) == 15 && speedAt(c, 50, 15) == 20 && speedAt(c, 75, 15) == 37 && speedAt(c, 85, 15) == 52 && speedAt(c, 100, 15) == 100 && speedAt(c, 110, 15) == 100);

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

    // What the driver remembers when messages fail
    table rules = {};
    rules.mode = kAuto; rules.zeroRpm = 1;
    parse("50:25 65:35 75:45 85:60 95:100 zero=0", c);
    const auto run = [&](card &k, left &l, bool curve) {
        const auto send = [&k](const table &x) { return k.send(x); };
        const auto read = [&k](table &x) { return k.read(x); };
        return curve ? give(rules, c, l, send, read) : restore(rules, l, send, read);
    };
    const auto fresh = [&](std::vector<int> sends, std::vector<int> reads) { card k; k.has = rules; k.sends = sends; k.reads = reads; return k; };
    const auto isFactory = [](const card &k) { return k.has.mode == kAuto && k.has.zeroRpm == 1; };
    {   // all goes well: the curve stays and is remembered, and the factory rules come back with the zero speed setting
        card k = fresh({}, {}); left l;
        CHECK(run(k, l, true) == 0 && k.has.mode == kManual && k.has.zeroRpm == 0 && l.curve && l.zeroRpm && k.got.size() == 1);
        CHECK(run(k, l, false) == 0 && isFactory(k) && !l.curve && !l.zeroRpm && k.got.size() == 2);
    }
    {   // the card has the curve, but the clock limits after it fail: factory rules, also when they need a second try
        card k = fresh({kLate, 0}, {}); left l;
        CHECK(run(k, l, true) == -EIO && isFactory(k) && !l.curve && !l.zeroRpm);
        k = fresh({kLate, -EIO, 0}, {}); l = left();
        CHECK(run(k, l, true) == -EIO && isFactory(k) && !l.curve && k.got.size() == 3);
        k = fresh({kLate}, {}); l = left();                 // the clock limits fail every time, but the card shows its factory rules
        CHECK(run(k, l, true) == -EIO && isFactory(k) && !l.curve && k.got.size() == 2);
    }
    {   // the card has the curve and takes nothing after it: remembered, and the next try brings the factory rules back
        card k = fresh({kLate, -EIO}, {}); left l;
        CHECK(run(k, l, true) == -EIO && !isFactory(k) && l.curve && l.zeroRpm && k.got.size() == 4);
        k.sends = {0};
        CHECK(run(k, l, false) == 0 && isFactory(k) && !l.curve);
    }
    {   // the SMU stops answering after the card took the curve: no more messages now, one try at the end
        card k = fresh({kLateSilent}, {}); left l;
        CHECK(run(k, l, true) == -ETIMEDOUT && l.curve && l.zeroRpm && k.got.size() == 1 && k.readCount == 0);
        CHECK(run(k, l, false) == -ETIMEDOUT && l.curve && l.zeroRpm && k.got.size() == 2);
    }
    {   // the curve cannot be read back: factory rules are sent, but without a read-back they do not count
        card k = fresh({}, {-EIO}); left l;
        CHECK(run(k, l, true) == -EIO && isFactory(k) && l.curve && l.zeroRpm);
        k.reads = {0};
        CHECK(run(k, l, false) == 0 && !l.curve && !l.zeroRpm);
    }
    {   // the factory command with a curve in the card, answered but not done: the curve is not forgotten
        card k = fresh({0, kIgnores}, {}); left l;
        CHECK(run(k, l, true) == 0 && run(k, l, false) == kNotTaken && k.has.mode == kManual && l.curve && l.zeroRpm);
    }
    {   // a card that ignores the curve still has its factory rules
        card k = fresh({kIgnores}, {}); left l;
        CHECK(run(k, l, true) == kNotTaken && isFactory(k) && !l.curve);
    }
    {   // a second curve that does not name the zero speed: the first one's setting is still taken back
        card k = fresh({}, {}); left l;
        CHECK(run(k, l, true) == 0);
        c.zeroRpm = -1;
        CHECK(run(k, l, true) == 0 && k.has.zeroRpm == 0 && l.zeroRpm && run(k, l, false) == 0 && isFactory(k));
    }

    if (!failed) printf("fan_test ok\n");
    return failed != 0;
}
