// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Host test of RedNavi/rn_ddc.h: the messages of DDC/CI, and the exchange against a pretended monitor with the faults a real one can have. And of RedNavi/rn_monitor.h: the container ID
// in the EDID, the scale of the slider, and the way from the slider to the monitor.
#include <stdio.h>
#include <string.h>
#include <vector>
#include "rn_monitor.h"

static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)

static constexpr uint64_t kMs = 1000000;
struct Clock {
    static uint64_t ns;
    static uint64_t nowNs() { return ns; }
    static void sleep(uint32_t ms) { ns += ms * kMs; }
};
uint64_t Clock::ns = 7 * kMs;

// What the AUX channel shows of a monitor. A write goes onto its I2C bus in one or more steps, and the stop makes a message of what is there.
struct Monitor {
    // Its faults
    unsigned auxLater = 0;                                  // the DisplayPort side puts every request off this many times, and forgets it
    unsigned i2cLater = 0;                                  // the I2C side puts every write and read off this many times, and keeps the bytes of the write
    size_t takes = 16, gives = 16;                          // bytes of a write or a read that go through at a time
    bool stuck = false;                                     // it never gets past the first `takes` bytes of a write
    unsigned empty = 0;                                     // empty messages instead of its first answers
    unsigned wrong = 0;                                     // wrong answers instead of the next ones, each with another byte wrong
    bool boasts = false;                                    // it says that more bytes came than there was room for
    unsigned blank = 0;                                     // it takes every read this many times without giving a byte
    bool refuses = false, silent = false, gone = false;
    // What it has
    uint16_t now = 30, max = 100;
    // What it saw
    unsigned requests = 0, sets = 0, questions = 0, stops = 0, twice = 0, tooSoon = 0, garbage = 0;

    unsigned auxLeft = 0, i2cLeft = 0, blankLeft = 0;
    bool fresh = true;                                      // the next request has not been put off yet
    std::vector<uint8_t> pending, bus, reply;
    size_t done = 0, given = 0;
    uint64_t readyAt = 0, answerAt = 0;

    rn::Result<rn_ddc::Reply> operator()(uint8_t code, rn::Span<uint8_t> data) {
        using namespace rn_ddc;
        requests++;
        Clock::ns += kMs / 2;
        if (gone) return rn::Err{kIOReturnNoDevice};
        if (silent) return Reply {kNone, 0};
        if (fresh) { auxLeft = auxLater; fresh = false; }
        if (auxLeft) { auxLeft--; return Reply {kAuxLater, 0}; }
        fresh = true;
        if (refuses) { if (data.empty()) stops++; return Reply {kI2cRefused, 0}; }
        if (data.size() > kMost) garbage++;
        if (code == (kWrite | kMot) && !data.empty()) {
            if (!pending.empty()) { twice++; bus.insert(bus.end(), pending.begin(), pending.end()); }
            pending.assign(data.begin(), data.end());
            done = 0;
            i2cLeft = i2cLater;
            return step(data);
        }
        if (code == (kWriteStatus | kMot) && data.size() == pending.size() && !data.empty()) return step(data);
        if (code == (kRead | kMot) && !data.empty()) return read(data);
        if ((code == kWrite || code == kRead) && data.empty()) {
            stops++;
            bus.insert(bus.end(), pending.begin(), pending.begin() + static_cast<long>(done));       // the rest of a write is lost
            pending.clear();
            if (!bus.empty()) message();
            bus.clear();
            if (code == kRead) { given = 0; readyAt = Clock::ns + 50 * kMs; }
            return Reply {kTaken, 0};
        }
        garbage++;
        return Reply {kI2cRefused, 0};
    }

    rn_ddc::Reply step(rn::Span<uint8_t> data) {
        if (i2cLeft) { i2cLeft--; return {rn_ddc::kI2cLater, 0}; }
        const size_t left = pending.size() - done;
        if (!stuck || !done) done += left < takes ? left : takes;
        if (done < pending.size()) { data[0] = static_cast<uint8_t>(done); return {rn_ddc::kTaken, 1}; }
        bus.insert(bus.end(), pending.begin(), pending.end());
        pending.clear();
        done = 0;
        return {rn_ddc::kTaken, 0};
    }

    rn_ddc::Reply read(rn::Span<uint8_t> data) {
        if (Clock::ns < answerAt) tooSoon++;
        if (!given && i2cLeft) { i2cLeft--; return {rn_ddc::kI2cLater, 0}; }
        if (blankLeft) { blankLeft--; return {rn_ddc::kTaken, 0}; }
        blankLeft = blank;
        size_t n = 0;
        for (; n < data.size() && n < gives; n++) data[n] = given < reply.size() ? reply[given++] : 0xff;
        return {rn_ddc::kTaken, boasts ? 31 : n};
    }

    void message() {
        const bool set = bus.size() == 7 && bus[0] == 0x51 && bus[1] == 0x84 && bus[2] == 0x03, get = bus.size() == 5 && bus[0] == 0x51 && bus[1] == 0x82 && bus[2] == 0x01;
        uint8_t sum = 0x6e;
        for (uint8_t b : bus) sum = static_cast<uint8_t>(sum ^ b);
        if ((!set && !get) || sum) { garbage++; return; }
        if (Clock::ns < readyAt) { tooSoon++; return; }
        readyAt = Clock::ns + 50 * kMs;
        if (set) {
            sets++;
            if (bus[3] == rn_ddc::kBrightness) now = static_cast<uint16_t>(bus[4] << 8 | bus[5]);
            return;
        }
        questions++;
        answerAt = Clock::ns + 40 * kMs;
        i2cLeft = i2cLater;
        blankLeft = blank;
        given = 0;
        reply = {0x6e, 0x80, 0xbe};
        if (empty) { empty--; return; }
        reply = {0x6e, 0x88, 0x02, 0x00, bus[3], 0x00, static_cast<uint8_t>(max >> 8), static_cast<uint8_t>(max), static_cast<uint8_t>(now >> 8), static_cast<uint8_t>(now)};
        sum = 0x50;
        for (uint8_t b : reply) sum = static_cast<uint8_t>(sum ^ b);
        reply.push_back(sum);
        if (wrong) { wrong--; reply[wrong % reply.size()] ^= 0x10; }
    }
};

static uint64_t took;                                       // the time of the last exchange
static rn::Result<rn_ddc::Level> get(Monitor &m, uint32_t ms = rn_ddc::kGetMs) {
    const uint64_t from = Clock::ns;
    const auto r = rn_ddc::Exchange<Clock, Monitor>(m, ms).get(rn_ddc::kBrightness);
    took = (Clock::ns - from) / kMs;
    return r;
}
static rn::Result<void> set(Monitor &m, uint16_t value, uint32_t ms = rn_ddc::kSetMs) {
    const uint64_t from = Clock::ns;
    const auto r = rn_ddc::Exchange<Clock, Monitor>(m, ms).set(rn_ddc::kBrightness, value);
    took = (Clock::ns - from) / kMs;
    return r;
}

static void messages() {
    uint8_t s[7], g[5];
    rn_ddc::setMessage(s, 0x10, 50);
    const uint8_t wantSet[] = {0x51, 0x84, 0x03, 0x10, 0x00, 0x32, 0x9a};           // ddcutil's setvcp 10 50
    CHECK(!memcmp(s, wantSet, 7));
    rn_ddc::setMessage(s, 0x10, 0x1234);
    CHECK(s[4] == 0x12 && s[5] == 0x34);
    rn_ddc::getMessage(g, 0x10);
    const uint8_t wantGet[] = {0x51, 0x82, 0x01, 0x10, 0xac};
    CHECK(!memcmp(g, wantGet, 5));
    const uint8_t good[11] = {0x6e, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x64, 0x00, 0x32, 0xf2};
    const auto l = rn_ddc::answer(good, 0x10);
    CHECK(l && l.value().now == 50 && l.value().max == 100);
    CHECK(!rn_ddc::answer(good, 0x12));
    for (unsigned i = 0; i < 11; i++) for (unsigned bit = 0; bit < 8; bit++) {
        uint8_t bad[11];
        memcpy(bad, good, sizeof(bad));
        bad[i] = static_cast<uint8_t>(bad[i] ^ 1u << bit);
        CHECK(!rn_ddc::answer(bad, 0x10));
    }
    const uint8_t unknown[11] = {0x6e, 0x88, 0x02, 0x01, 0x10, 0x00, 0x00, 0x64, 0x00, 0x32, 0xf3};       // the monitor does not know the code; the checksum is right
    CHECK(!rn_ddc::answer(unknown, 0x10));
    const uint8_t nothing[11] = {0x6e, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa4};       // a maximum of 0; the checksum is right
    CHECK(!rn_ddc::answer(nothing, 0x10));
}

// Every fault a monitor can have and still be used: the value arrives, once, and no message comes too soon.
static void works(const Monitor &kind, const char *what) {
    Monitor m = kind;
    const int before = failures;
    const auto first = get(m);
    CHECK(first && first.value().now == 30 && first.value().max == 100);
    const unsigned questions = m.questions;
    CHECK(set(m, 55) && m.now == 55 && m.sets == 1);
    CHECK(set(m, 0x0102) && m.now == 0x0102 && m.sets == 2);
    m.max = 0x0300;
    const auto last = get(m);
    CHECK(last && last.value().now == 0x0102 && last.value().max == 0x0300);
    CHECK(questions >= 1 && !m.twice && !m.tooSoon && m.bus.empty() && m.pending.empty());
    CHECK(kind.stuck || !m.garbage);
    if (failures != before) printf("  with a monitor that %s\n", what);
}

// The ones that cannot be used: an error, within the time and a little (the requests and rests of the last try), and the bus free again.
static void ends(const Monitor &kind, IOReturn why, const char *what) {
    const int before = failures;
    for (const uint32_t ms : {0u, 30u, rn_ddc::kSetMs, rn_ddc::kGetMs}) {
        Monitor m = kind;
        const auto level = get(m, ms);
        CHECK(!level && level.error() == why && took >= ms && took <= ms + 130);
        CHECK(m.stops || kind.silent || kind.gone || kind.auxLater);
        m = kind;
        const auto sent = set(m, 40, ms);
        CHECK((!sent && sent.error() == why) || kind.blank || kind.empty || kind.wrong);        // these take a message well and only answer badly
        CHECK(took <= ms + 130 && m.requests <= took);                               // a rest between two tries, or it would be asked twice in each millisecond
        CHECK(!m.twice && !m.tooSoon);
    }
    if (failures != before) printf("  with a monitor that %s\n", what);
}

// An EDID with `ext` extensions: a CTA block, then DisplayID ones with a timing block each.
static std::vector<uint8_t> edid(unsigned ext) {
    std::vector<uint8_t> e(128 * (ext + 1));
    const uint8_t head[] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0x26, 0xcd, 0x4d, 0x76, 1, 2, 3, 4};
    memcpy(e.data(), head, sizeof(head));
    e[126] = static_cast<uint8_t>(ext);
    e[127] = rn_monitor::checksum({e.data(), 127});
    for (unsigned i = 1; i <= ext; i++) {
        const uint8_t cta[] = {0x02, 0x03, 0x04}, id[] = {0x70, 0x12, 121, 0, 0, 0x03, 0, 20};
        memcpy(e.data() + 128 * i, i == 1 ? cta : id, i == 1 ? sizeof(cta) : sizeof(id));
    }
    return e;
}

static rn::Result<rn_monitor::Display> add(const std::vector<uint8_t> &e, std::vector<uint8_t> &out, size_t room = 128) {
    out.assign(e.size() + room, 0xee);
    return rn_monitor::addContainer({e.data(), e.size()}, {out.data(), out.size()});
}

static void container() {
    const auto sum = [](const uint8_t *p, size_t n) { uint8_t s = 0; while (n--) s = static_cast<uint8_t>(s + *p++); return s; };
    std::vector<uint8_t> out, again;
    for (unsigned ext = 0; ext < 4; ext++) {
        const auto e = edid(ext);
        const size_t len = e.size();
        const auto d = add(e, out);
        CHECK(d && d.value().vendor == 0x26cd && d.value().product == 0x764d);
        if (!d) continue;
        CHECK(out[126] == ext + 1 && !sum(out.data(), 128) && !memcmp(out.data(), e.data(), 126) && !memcmp(out.data() + 128, e.data() + 128, len - 128));
        const uint8_t *const x = out.data() + len;
        CHECK(x[0] == 0x70 && x[2] == 121 && x[5] == 0x29 && !x[6] && x[7] == 16 && !memcmp(x + 8, d.value().container, 16) && !sum(x + 1, 126) && !sum(x, 128));
        for (unsigned i = 24; i < 126; i++) CHECK(!x[i]);
        CHECK(!add(out, again));                            // only once
        CHECK(!add(e, again, 127) && !add(e, again, 0) && !add(e, again, 256));
        for (const size_t at : {size_t{8}, size_t{126}, size_t{127}}) {
            auto bad = e;
            bad[at]++;
            CHECK(!add(bad, again));
            if (at == 126) { bad[127]--; CHECK(!add(bad, again)); }                  // the checksum is right, but a block is missing
        }
        auto odd = e;
        odd.pop_back();
        CHECK(!add(odd, again));
        odd.resize(len + 5);
        CHECK(!add(odd, again));
        char text[37];
        rn_monitor::containerText(d.value(), text);
        CHECK(!strcmp(text, "524E4156-4900-4000-8000-000026CD764D"));
        if (ext) {                                          // 29h in a CTA block is sound: three formats
            auto sound = e;
            sound[133] = 0x29;
            CHECK(add(sound, again));
        }
        if (ext < 2) continue;
        auto own = e;                                       // behind the timing block of the last extension
        own[128 * ext + 28] = 0x29;
        own[128 * ext + 30] = 16;
        CHECK(!add(own, again));
        own[128 * ext + 2] = 23;                            // the same bytes behind the end of the section mean nothing
        CHECK(add(own, again));
    }
    std::vector<uint8_t> none;
    CHECK(!add(none, out));
    auto full = edid(255);
    CHECK(!add(full, out));
    CHECK(add(edid(254), out) && out[126] == 255);
    // Lengths in a DisplayID section that lead anywhere: no byte is read behind the block (address sanitizer).
    for (unsigned size = 0; size < 256; size++) for (unsigned step = 0; step < 256; step++) {
        auto e = edid(2);
        e[258] = static_cast<uint8_t>(size);
        for (unsigned i = 261; i < 384; i++) e[i] = static_cast<uint8_t>(step);
        const bool names = rn_monitor::hasContainer({e.data(), e.size()});
        CHECK(names == (step == 0x29 && size >= 3));
    }
}

static void scale() {
    using namespace rn_monitor;
    for (unsigned max = 1; max <= 0xffff; max += max < 300 ? 1 : 997) {
        const auto top = static_cast<uint16_t>(max);
        CHECK(toVcp(0, top) == 0 && toVcp(kFull, top) == top && toLevel(0, top) == 0 && toLevel(top, top) == kFull);
        for (uint16_t v = 0; v <= kFull; v++) {
            const uint16_t d = toVcp(v, top);
            CHECK(d <= max && (!v || d >= toVcp(static_cast<uint16_t>(v - 1), top)));
            if (max >= kFull) CHECK(toLevel(d, top) == v);
        }
    }
    CHECK(toVcp(1000, 100) == 100 && toLevel(1000, 100) == 100 && toLevel(5, 0) == 0);
}

// The port of a Follower with a script instead of a monitor.
struct Script {
    uint16_t level = 30;
    uint64_t since = 0;
    bool stops = false, answers = true;
    unsigned fails = 0;                                     // this many messages do not get through
    std::vector<uint16_t> coming;                           // set by macOS while a message is on its way
    std::vector<uint16_t> took;
    uint32_t armed = 0;
    unsigned tries = 0, looks = 0, published = 0;

    void slide(uint16_t v) { level = v; since = Clock::ns; }
    rn::Result<rn_monitor::Want> newest() { if (stops) return rn::Err{kIOReturnNoDevice}; return rn_monitor::Want {level, since}; }
    rn::Result<void> set(uint16_t v) {
        tries++;
        Clock::sleep(52);
        if (!coming.empty()) { slide(coming.front()); coming.erase(coming.begin()); }
        if (fails) { fails--; return rn::Err{kIOReturnTimeout}; }
        took.push_back(v);
        return {};
    }
    rn::Result<rn_ddc::Level> get() { looks++; if (!answers) return rn::Err{kIOReturnTimeout}; return rn_ddc::Level {took.empty() ? uint16_t{30} : took.back(), 100}; }
    void later(uint32_t ms) { armed = ms; }
    uint64_t nowNs() { return Clock::ns; }
    void publish(const rn_monitor::Numbers &) { published++; }
    // The timer: until nothing is armed any more.
    void run(rn_monitor::Follower &f) { while (armed) { Clock::sleep(armed); armed = 0; f.step(*this, true); } }
};

static void follower() {
    using rn_monitor::Follower;
    const rn_ddc::Level first = {30, 100};
    {   // Every value in between is left out, and the monitor is asked once, after the last one.
        Script p;
        Follower f(first);
        CHECK(f.numbers().asked == 30 && f.numbers().sent == 30 && f.numbers().says == 30 && f.numbers().answered);
        f.step(p, false);
        CHECK(!p.tries && !p.armed);                        // the monitor has it
        p.slide(31);
        p.coming = {35, 50};
        f.step(p, false);
        CHECK((p.took == std::vector<uint16_t> {31, 35, 50}) && p.armed == rn_monitor::kRestMs && !p.looks && !p.published);
        p.slide(60);
        f.step(p, false);
        CHECK(p.took.back() == 60 && !p.looks);
        p.run(f);
        const auto &n = f.numbers();
        CHECK(p.looks == 1 && p.published == 1 && n.asked == 60 && n.sent == 60 && n.says == 60 && n.answered && n.messages == 4 && !n.failed);
        p.answers = false;
        p.slide(61);
        f.step(p, false);
        p.run(f);
        CHECK(p.looks == 2 && p.published == 2 && !n.answered && n.sent == 61);
    }
    {   // Messages that do not get through are sent again, each time with the newest value.
        Script p;
        Follower f(first);
        p.fails = 5;
        p.slide(70);
        f.step(p, false);
        CHECK(p.tries == 1 && p.armed == rn_monitor::kAgainMs && p.published == 1 && f.numbers().failed == 1 && f.numbers().sent == 30);
        p.coming = {71};
        p.run(f);
        CHECK((p.took == std::vector<uint16_t> {71}) && p.tries == 6 && p.looks == 1 && f.numbers().failed == 5 && f.numbers().messages == 1);
    }
    {   // ... but not for ever, and a new value begins anew.
        Script p;
        Follower f(first);
        p.fails = 1000;
        const uint64_t from = Clock::ns;
        p.slide(80);
        f.step(p, false);
        p.run(f);
        const uint64_t ms = (Clock::ns - from) / kMs;
        CHECK(ms >= rn_monitor::kKeepOnMs && ms <= rn_monitor::kKeepOnMs + 500 && p.tries > 10 && p.took.empty() && !p.looks);
        p.fails = 0;
        p.slide(80);
        f.step(p, false);
        p.run(f);
        CHECK((p.took == std::vector<uint16_t> {80}) && p.looks == 1);
    }
    {   // The device stops: nothing more is sent, asked or armed.
        Script p;
        Follower f(first);
        p.slide(90);
        p.stops = true;
        f.step(p, false);
        f.step(p, true);
        CHECK(!p.tries && !p.looks && !p.armed && !p.published);
    }
}

// The slider goes from 10 to 90 and back to 25 in two seconds, and the picture mode changes on the way: no stream for `awayMs`. All of it with the pretended monitor.
struct Chain {
    Monitor m;
    uint64_t from = Clock::ns, awayFrom = 0, awayTo = 0, alarm = 0;
    unsigned published = 0;
    uint16_t slider() const {
        const uint64_t ms = (Clock::ns - from) / kMs;
        return static_cast<uint16_t>(ms < 1000 ? 10 + ms * 80 / 1000 : ms < 2000 ? 90 - (ms - 1000) * 65 / 1000 : 25);
    }
    rn::Result<rn_ddc::Reply> operator()(uint8_t code, rn::Span<uint8_t> data) { m.gone = Clock::ns >= awayFrom && Clock::ns < awayTo; return m(code, data); }
    rn::Result<rn_monitor::Want> newest() { return rn_monitor::Want {slider(), Clock::ns < from + 2000 * kMs ? Clock::ns : from + 2000 * kMs}; }
    rn::Result<void> set(uint16_t v) { return rn_ddc::Exchange<Clock, Chain>(*this, rn_ddc::kSetMs).set(rn_ddc::kBrightness, v); }
    rn::Result<rn_ddc::Level> get() { return rn_ddc::Exchange<Clock, Chain>(*this, rn_ddc::kGetMs).get(rn_ddc::kBrightness); }
    void later(uint32_t ms) { alarm = Clock::ns + ms * kMs; }
    uint64_t nowNs() { return Clock::ns; }
    void publish(const rn_monitor::Numbers &) { published++; }
};

static void together(uint32_t awayMs, bool arrives) {
    Chain c;
    c.awayFrom = c.from + 700 * kMs;
    c.awayTo = c.awayFrom + awayMs * kMs;
    rn_monitor::Follower f({30, 100});
    uint16_t seen = 30;
    for (const uint64_t end = c.from + 20000 * kMs; Clock::ns < end; Clock::sleep(1)) {
        if (c.slider() != seen) { seen = c.slider(); f.step(c, false); }
        else if (c.alarm && Clock::ns >= c.alarm) { c.alarm = 0; f.step(c, true); }
    }
    const auto &n = f.numbers();
    CHECK(!c.alarm && !c.m.tooSoon && !c.m.twice && !c.m.garbage && c.m.sets == n.messages && n.messages < 45);
    CHECK((awayMs == 0) == (n.failed == 0));
    if (arrives) CHECK(c.m.now == 25 && n.asked == 25 && n.sent == 25 && n.answered && n.says == 25);
    else CHECK(n.sent != 25 && n.asked == 25);
}

int main() {
    messages();
    container();
    scale();
    follower();
    together(0, true);
    together(3000, true);
    together(15000, false);

    const auto kind = [](auto change) { Monitor m; change(m); return m; };
    works(Monitor(), "does everything right");
    works(kind([](Monitor &m) { m.auxLater = 7; }), "puts every AUX request off seven times");
    works(kind([](Monitor &m) { m.i2cLater = 7; }), "puts every I2C request off seven times");
    works(kind([](Monitor &m) { m.auxLater = 3; m.i2cLater = 3; m.takes = 2; m.gives = 2; }), "does all of it slowly");
    works(kind([](Monitor &m) { m.takes = 1; }), "takes a byte at a time and counts them");
    works(kind([](Monitor &m) { m.takes = 3; m.stuck = true; }), "never takes a whole message");
    works(kind([](Monitor &m) { m.gives = 1; }), "gives a byte at a time");
    works(kind([](Monitor &m) { m.gives = 4; }), "gives four bytes at a time");
    works(kind([](Monitor &m) { m.blank = 3; m.gives = 4; }), "takes every read three times without giving a byte");
    works(kind([](Monitor &m) { m.empty = 3; }), "is not ready for the first three answers");
    works(kind([](Monitor &m) { m.wrong = 4; }), "answers wrong four times");
    works(kind([](Monitor &m) { m.boasts = true; }), "says that more came than there was room for");

    ends(kind([](Monitor &m) { m.refuses = true; }), kIOReturnNoDevice, "refuses DDC/CI");
    ends(kind([](Monitor &m) { m.gone = true; }), kIOReturnNoDevice, "is gone");
    ends(kind([](Monitor &m) { m.silent = true; }), kIOReturnTimeout, "says nothing");
    ends(kind([](Monitor &m) { m.auxLater = 1000000; }), kIOReturnTimeout, "puts AUX requests off for ever");
    ends(kind([](Monitor &m) { m.i2cLater = 1000000; }), kIOReturnTimeout, "puts I2C requests off for ever");
    ends(kind([](Monitor &m) { m.blank = 1000000; }), kIOReturnTimeout, "never gives a byte");
    ends(kind([](Monitor &m) { m.empty = 1000000; }), kIOReturnBadArgument, "is never ready");
    ends(kind([](Monitor &m) { m.wrong = 1000000; }), kIOReturnBadArgument, "never answers right");

    // One exchange with a monitor that does everything right takes two rests, and a message one.
    Monitor m;
    CHECK(get(m) && took >= 100 && took <= 110 && m.requests == 4 && m.stops == 2);
    CHECK(set(m, 1) && took >= 50 && took <= 55 && m.requests == 6 && m.stops == 3);

    printf(failures ? "monitor_test: %d failures\n" : "monitor_test: ok\n", failures);
    return failures != 0;
}
