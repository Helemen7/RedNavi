// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// Host tests for RedNavi/rn_stage.h and the functions of kern_probe.cpp around it (cut out by dual_train_extract.py), on a model of the two HUBPs. Run with `make test`.
#undef NDEBUG
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include "rn_scanout_layout.h"
#include "rn_stage.h"

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnNotReady, kIOReturnUnsupported, kIOReturnNoResources, kIOReturnBadArgument, kIOReturnNotFound, kIOReturnIOError };
static constexpr uint64_t kRNVramMcBase = 0x8000000000ull;
static constexpr uint32_t kRNHwIdDmu = 0, kRNHubpStep = 0xdc, B2 = 0x34c0;
struct IOLock { bool held; };
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
struct StageLock { IOLock *l; explicit StageLock(IOLock *lock) : l(lock) { IOLockLock(l); } ~StageLock() { IOLockUnlock(l); } };
static void OSIncrementAtomic(volatile int *v) { *v = *v + 1; }
static uint64_t clockNs;
static uint64_t rn_now_ns() { return clockNs; }
static void IODelay(uint32_t us) { clockNs += us * 1000ull; }
template <class... A> static void IOLog(A...) {}
struct RedNaviProbe;
static RedNaviProbe *g;
static void IOSleep(int);

struct RedNaviProbe {
    IOLock lock {false}, *modeLock = &lock, *progressLock = nullptr;
    volatile int progressFlips = 0;
    static constexpr uint32_t kSurfHeadCap = 32; uint32_t surfHeadIds[kSurfHeadCap] {}, surfHeadNext = 0; uint8_t surfHeadVals[kSurfHeadCap] {};
    void recordSurfHead(uint32_t, uint32_t); bool lookupSurfHead(uint32_t, uint32_t *); bool isKnownSurfHead(uint32_t, uint32_t) const;
    bool inheritPipe = false, dcn321FlipEnabled = false; uint32_t inheritFlipCount = 0;
    bool fbReady = true, liveSwitch = false, stagedQuarantine = false;
    rn_stage::Pool stage;
    struct { uint32_t refresh_hz; } selMode {60}, head2Mode {60};
    uint32_t pitch = 1920, height = 1080;
    std::map<uint32_t, uint32_t> r;                                  // by dword
    bool stuck[2] = {false, false};                                  // this HUBP takes no flip
    int stops = 0;

    uint32_t rd(uint32_t byte) const { const auto i = r.find(byte / 4); return i == r.end() ? 0 : i->second; }
    void wr(uint32_t byte, uint32_t v) {
        const uint32_t d = byte / 4 - B2, h = d >= 0x6e6;
        assert(lock.held && (d == 0x60a || d == 0x60b || d == 0x61b || d == 0x6e6 || d == 0x6e7 || d == 0x6f7));
        r[byte / 4] = v;
        if (d == 0x60a || d == 0x6e6) r[B2 + 0x61b + h * 0xdc] |= 1u << 8;       // the low half latches the pair: a flip is pending
    }
    void vblank(uint32_t h) {
        const uint32_t b = B2 + h * 0xdc;
        if (stuck[h] || !(r[b + 0x61b] & (1u << 8))) return;
        r[b + 0x624] = r[b + 0x60a]; r[b + 0x625] = r[b + 0x60b]; r[b + 0x61b] &= ~(1u << 8);
    }
    bool ipBase(uint32_t, uint32_t *b, int) const { *b = B2; return true; }
    uint64_t scanoutStride() const { return rn_scanout_stride(pitch, height); }
    uint64_t scanoutOff(uint32_t s) const { return rn_scanout_offset(s, scanoutStride()); }
    uint32_t scanoutPool() const { return rn_scanout_pool(scanoutStride()); }
    void setProperty(const char *, bool) {}
    void setProperty(const char *, uint32_t, unsigned) {}
    void publishStagedStats() {}
    void dualStop() { assert(lock.held); stops++; stage.heads[1] = {}; }
    void start(uint32_t h, uint32_t surface) {                       // as a mode set leaves a head
        const uint32_t b = B2 + h * 0xdc; const uint64_t mc = kRNVramMcBase + scanoutOff(surface);
        r[b + 0x60a] = r[b + 0x624] = static_cast<uint32_t>(mc); r[b + 0x60b] = r[b + 0x625] = static_cast<uint32_t>(mc >> 32); r[b + 0x61b] = 0;
        stage.heads[h] = {true, surface, surface, 0, 0, 0};
    }
    bool dark {false};
    bool headDark(uint32_t head) const { return head && dark; }
    int present(uint32_t, bool, uint32_t = 0);
    int scannedSurface(uint32_t = 0);
    bool flipLatched(uint32_t, uint32_t = 0);
    IOReturn leaseStaged(uint32_t, uint32_t, uint32_t *);
    IOReturn commitStaged(uint32_t, uint32_t);
    IOReturn presentStaged(uint32_t, uint32_t = 0);
};
#include "stage_body.inc"

static uint32_t sleeps;
static void IOSleep(int ms) { assert(!g->lock.held); clockNs += static_cast<uint64_t>(ms) * 1000000; if (++sleeps % 16 == 0) { g->vblank(0); g->vblank(1); } }

// One desktop: a ring of three IOSurfaces. A frame is drawn by one to three command buffers, each with its own lease and commit; the transaction comes anywhere after the first lease.
struct Screen { uint32_t head, first; uint32_t at = 0, left = 0, gen = 0, shown_id = 0, shown_gen = 0; bool drawing = false, told = false, leased = false; uint32_t surface = 0; };

static void desktops(uint32_t seed, uint32_t heads, bool second_still) {
    RedNaviProbe p; g = &p;
    std::mt19937 rng(seed);
    const auto dice = [&](uint32_t n) { return rng() % n; };
    p.start(0, 0);
    if (heads == 2) p.start(1, 3);
    Screen s[2] = {{0, 100}, {1, 200}};
    struct { uint32_t id, gen; } content[6] = {};
    uint32_t refused = 0;
    const auto step = [&](Screen &d) {
        const uint32_t id = d.first + d.at;
        const auto tell = [&] { const IOReturn rc = p.presentStaged(id, d.head); assert(rc == kIOReturnSuccess); d.told = true; d.shown_id = id; };
        if (!d.drawing) { d.at = (d.at + 1) % 3; d.drawing = true; d.told = d.leased = false; d.left = 1 + dice(3); d.gen++; return; }
        if (!d.leased && d.left) {
            uint32_t sf = 99;
            if (p.leaseStaged(id, d.head, &sf) != kIOReturnSuccess) { refused++; d.left = 0; return; }
            assert(sf / 3 == d.head);
            for (uint32_t h = 0; h < heads; h++) assert(p.scannedSurface(h) != static_cast<int>(sf) && p.stage.heads[h].front != sf);      // never one that is or will be on a screen
            content[sf] = {id, d.gen * 4 + 3 - d.left}; d.surface = sf; d.leased = true;
        } else if (d.leased && !d.told && dice(3) == 0) tell();
        else if (d.leased) {
            const IOReturn rc = p.commitStaged(d.surface, id);
            assert(rc == kIOReturnSuccess || rc == kIOReturnNotFound);
            d.shown_gen = d.gen * 4 + 3 - d.left; d.leased = false; d.left--;
        } else if (!d.told) tell();
        else d.drawing = false;
    };
    const auto settled = [&](Screen &d) {
        while (d.drawing) step(d);
        for (int i = 0; i < 3; i++) p.vblank(d.head);
        const int sf = p.scannedSurface(d.head);
        assert(sf >= 0 && content[sf].id == d.shown_id && content[sf].gen == d.shown_gen && "a screen that stands still shows its last frame");
    };
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < 60; i++) {
            const uint32_t h = heads == 2 ? (second_still ? dice(12) == 0 : dice(2)) : 0;
            step(s[h]);
            if (dice(4) == 0) p.vblank(dice(2));
        }
        if (heads == 2) {                                            // the second stands still while the first goes on, then both rest
            while (s[1].drawing) step(s[1]);
            const uint32_t id = s[1].shown_id, gen = s[1].shown_gen;
            for (int i = 0; i < 80; i++) { step(s[0]); if (dice(3) == 0) p.vblank(dice(2)); }
            assert(s[1].shown_id == id && s[1].shown_gen == gen); settled(s[1]);
        }
        settled(s[0]);
    }
    assert(!refused);
}

int main() {
    using namespace rn_stage;
    for (uint32_t seed = 1; seed <= 300; seed++) { desktops(seed, 1, false); desktops(seed, 2, false); desktops(seed, 2, true); }

    {   // Each head gets its own three surfaces. A head that is off, or whose three do not fit: none at all.
        RedNaviProbe p; g = &p; p.start(0, 0); uint32_t sf = 9;
        for (uint32_t id = 1; id < 20; id++) { assert(p.leaseStaged(id, 0, &sf) == kIOReturnSuccess && (sf == 1 || sf == 2)); }
        assert(p.presentStaged(5, 1) == kIOReturnNotReady && p.present(1, false, 1) == -EINVAL && p.present(6, false) == -EINVAL && p.leaseStaged(5, 1, &sf) == kIOReturnNoResources);
        assert(p.commitStaged(6, 19) == kIOReturnBadArgument && p.commitStaged(0, 19) == kIOReturnNotFound);
        p.start(1, 3);
        for (uint32_t id = 30; id < 50; id++) assert(p.leaseStaged(id, 1, &sf) == kIOReturnSuccess && (sf == 4 || sf == 5));
        assert(p.leaseStaged(50, 2, &sf) != kIOReturnSuccess);
        p.pitch = 2560; p.height = 1440; const uint32_t pool = p.scanoutPool();
        assert(pool >= 3 && pool < 6 && p.leaseStaged(1, 0, &sf) == kIOReturnSuccess && p.leaseStaged(1, 1, &sf) == kIOReturnUnsupported);
        p.pitch = 3840; p.height = 2160; assert(p.leaseStaged(1, 0, &sf) == kIOReturnUnsupported);
    }
    {   // Waiting for B when the rest of A comes: B is still shown when it is finished.
        RedNaviProbe p; g = &p; p.start(0, 0); uint32_t a = 9, b = 9;
        assert(!p.leaseStaged(1, 0, &a) && !p.commitStaged(a, 1) && !p.presentStaged(1)); p.vblank(0);
        assert(!p.leaseStaged(1, 0, &a) && !p.leaseStaged(2, 0, &b) && a != b);
        assert(!p.presentStaged(2) && !p.commitStaged(a, 1) && !p.commitStaged(b, 2)); p.vblank(0);
        assert(p.scannedSurface() == static_cast<int>(b));
    }
    {   // The one new frame of the second head survives any number of new IOSurfaces of the first.
        RedNaviProbe p; g = &p; p.start(0, 0); p.start(1, 3); uint32_t mine = 9, sf = 9;
        assert(!p.presentStaged(50, 1) && !p.presentStaged(1, 0) && !p.presentStaged(2, 0) && !p.presentStaged(3, 0));
        assert(!p.leaseStaged(50, 1, &mine) && !p.commitStaged(mine, 50));      // shown before, so it goes straight on
        assert(!p.leaseStaged(50, 1, &mine)); p.stage.heads[1].front_id = 0;
        for (uint32_t i = 0; i < 30; i++) { assert(!p.leaseStaged(1 + i % 3, 0, &sf) && sf != mine); if (i % 3 == 0) p.vblank(0); }
        assert(!p.commitStaged(mine, 50) && !p.presentStaged(50, 1)); p.vblank(1);
        assert(p.scannedSurface(1) == static_cast<int>(mine));
    }
    {   // The second head takes no flip: it goes, the first keeps its frames. The first takes none: everything back to surface 0.
        RedNaviProbe p; g = &p; p.start(0, 0); p.start(1, 3); p.stuck[1] = true; uint32_t sf = 9;
        for (uint32_t i = 0; i < 40 && p.stage.heads[1].on; i++) { assert(!p.leaseStaged(60 + i % 3, 1, &sf) && !p.commitStaged(sf, 60 + i % 3)); p.presentStaged(60 + i % 3, 1); }
        assert(p.stops == 1 && !p.stage.heads[1].on && !p.stagedQuarantine && !p.lock.held);
        assert(!p.leaseStaged(1, 0, &sf) && sf < 3 && !p.commitStaged(sf, 1) && !p.presentStaged(1)); p.vblank(0); assert(p.scannedSurface() == static_cast<int>(sf));
        p.start(1, 3); p.stuck[0] = true; p.stops = 0;
        for (uint32_t i = 0; i < 40 && !p.stagedQuarantine; i++) { if (!p.leaseStaged(1 + i % 3, 0, &sf)) p.commitStaged(sf, 1 + i % 3); p.presentStaged(1 + i % 3); }
        assert(p.stagedQuarantine && p.stops == 1 && p.stage.heads[0].front == 0 && p.leaseStaged(1, 0, &sf) == kIOReturnUnsupported);
    }
    {   // The rules one by one. No head's surface can be read here (-1), so the one before the front is kept out too.
        Pool p; const int unknown[2] = {-1, -1}, at2[2] = {2, -1}; int flips = 0;
        const auto flip = [&](uint32_t h, uint32_t s) { flipped(p.heads[h], s); flips++; return true; };
        assert(lease(p, 1, 0, unknown) == 1 && commit(p, 1, 1, flip) == done && !flips);          // nobody asked for it yet
        assert(show(p, 0, 1, flip) == done && flips == 1 && p.heads[0].front == 1 && p.heads[0].prev == 0 && p.heads[0].front_id == 1 && !p.staged[1].id);
        assert(lease(p, 2, 0, unknown) == 2 && lease(p, 3, 0, unknown) == 2);                      // 0 may still be scanned
        assert(show(p, 0, 9, flip) == done && !p.heads[0].pending && p.heads[0].front_id == 9 && p.stats[tx_nothing] == 1 && flips == 1);
        assert(lease(p, 9, 0, unknown) == 2 && commit(p, 2, 9, flip) == done && p.stats[commit_rest] == 1 && p.heads[0].front == 2 && !p.staged[2].id);
        flipped(p.heads[0], 2); assert(p.heads[0].prev == 1);                                    // the same surface again changes nothing
        assert(lease(p, 4, 0, at2) == 0 && lease(p, 5, 0, at2) == 1 && lease(p, 6, 0, at2) == 0 && lease(p, 7, 0, at2) == 1);      // the oldest goes
        assert(show(p, 0, 7, flip) == done && p.heads[0].pending == 7 && p.stats[tx_pending] == 1 && commit(p, 1, 7, flip) == done && !p.heads[0].pending && p.stats[commit_pending] == 1 && p.heads[0].front == 1);
        const int at1[2] = {1, -1};
        assert(lease(p, 8, 0, at1) == 2); p.heads[0].front = 2;                                  // its surface came on the screen some other way: it gets another and gives this one up
        const int at02[2] = {2, -1};
        assert(lease(p, 8, 0, at02) == 1 && !p.staged[2].id);
    }
    {   // Nothing free: the oldest frame of that head goes, never one of the other's, however old.
        Pool p; p.heads[1] = {true, 3, 3, 0, 0, 0}; const int scanned[2] = {0, 3};
        p.staged[1] = {99, 1, 1}; p.staged[2] = {98, 1, 2}; p.staged[4] = {12, 1, 4}; p.staged[5] = {13, 1, 3}; p.clock = 4;
        assert(lease(p, 1, 1, scanned) == 5 && p.staged[1].id == 99 && p.staged[2].id == 98 && p.staged[4].id == 12);
        // An IOSurface that moved to the other head leaves nothing behind; one leased for the wrong head is still found, and nobody draws over it while it is shown.
        assert(lease(p, 1, 0, scanned) == 1 && !p.staged[5].id);
        const auto flip = [&](uint32_t h, uint32_t s) { flipped(p.heads[h], s); return true; };
        assert(commit(p, 1, 1, flip) == done && show(p, 1, 1, flip) == done && p.heads[1].front == 1);
        const int now[2] = {0, 1};
        for (uint32_t id = 20; id < 30; id++) assert(lease(p, id, 0, now) == 2);
    }
    {   // The wait is for the head's own flip: none runs out while both take theirs.
        RedNaviProbe p; g = &p; p.start(0, 0); p.start(1, 3); uint32_t sf = 9;
        for (uint32_t i = 0; i < 40; i++) for (uint32_t h = 0; h < 2; h++) {
            const uint32_t id = 10 * (h + 1) + i % 3;
            assert(!p.leaseStaged(id, h, &sf) && !p.commitStaged(sf, id) && !p.presentStaged(id, h)); p.vblank(h);
            uint32_t head = 9; assert(p.isKnownSurfHead(id, h) && p.lookupSurfHead(id, &head) && head == h);
        }
        assert(!p.stage.stats[tx_timeout] && p.stage.stats[tx_flipped] == 80 && p.stage.heads[0].flips == 40 && p.stage.heads[1].flips == 40);
    }
    {   // A flip that never latches holds its own screen up for a refresh and a quarter of that screen: 21 ms at 60 Hz, 9 at 144.
        RedNaviProbe p; g = &p; p.head2Mode.refresh_hz = 144; p.start(0, 0); p.start(1, 3); p.stuck[0] = p.stuck[1] = true;
        for (uint32_t h = 0; h < 2; h++) {
            uint32_t sf = 9; const uint32_t id = 10 * (h + 1);
            assert(!p.leaseStaged(id, h, &sf) && !p.commitStaged(sf, id) && !p.presentStaged(id, h));
            const uint64_t before = clockNs, budget = 1250000000ull / (h ? 144 : 60);
            assert(!p.presentStaged(id, h) && clockNs - before >= budget && clockNs - before < budget + 1000000);
        }
    }
    {   // Between two refresh rates the second pipe is off: frames go on, nobody waits, and no register of it is touched. The newest one is where the plane starts again.
        RedNaviProbe p; g = &p; p.start(0, 0); p.start(1, 3); p.dark = true; const auto before = p.r; const uint32_t slept = sleeps; uint32_t sf = 9;
        for (uint32_t id : {50u, 51u, 52u, 50u}) {
            assert(!p.leaseStaged(id, 1, &sf) && sf != p.stage.heads[1].front && !p.commitStaged(sf, id) && !p.presentStaged(id, 1) && p.stage.heads[1].front == sf && p.r == before);
            IOLockLock(p.modeLock); assert(p.scannedSurface(1) == -1 && p.scannedSurface(0) == 0); IOLockUnlock(p.modeLock);
        }
        assert(sleeps == slept && p.stage.heads[1].on && !p.stops);
        assert(!p.leaseStaged(1, 0, &sf) && !p.commitStaged(sf, 1) && !p.presentStaged(1, 0) && p.r != before);        // HDMI is not held up
    }
    {   // The test image may go into the upper surfaces only when nothing of the first head is there.
        Pool p; assert(high_free(p, 0) && high_free(p, -1) && !high_free(p, 3));
        p.heads[0].prev = 4; assert(high_free(p, 1) && !high_free(p, -1));
        p.heads[0].prev = 0; p.staged[5].id = 7; assert(!high_free(p, 0)); drop(p); assert(high_free(p, 0));
        p.heads[0].front = 3; assert(!high_free(p, 0));
        p.staged[4] = {8, 1, 1}; p.staged[1] = {9, 1, 2}; p.heads[0].front = 0; p.heads[1].on = true; sweep(p); assert(p.staged[4].id == 8);      // both run: nothing is taken
        p.heads[1].on = false; p.heads[0].pending = 8; sweep(p); assert(p.staged[4].id == 8);        // the first head waits for this one
        p.heads[0].pending = 0; assert(high_dark(p, 0) && !high_dark(p, 3) && !high_free(p, 0)); sweep(p); assert(!p.staged[4].id && p.staged[1].id == 9 && high_free(p, 0)); drop(p);
        assert(home(0) == 0 && home(1) == 3);
    }
    {   // The second desktop comes and goes while both draw: the old one's frames go nowhere, HDMI's do.
        Pool p; p.heads[0].front = 4; assert(!head_on(p, 4) && !p.heads[1].on);
        p.heads[0].front = p.heads[0].prev = 0;
        assert(head_on(p, 0) && p.heads[1].on && p.heads[1].front == 3 && p.heads[1].prev == 3);
        p.heads[1] = {}; const int at0[2] = {0, -1};
        assert(lease(p, 50, 1, at0) == -1 && lease(p, 1, 0, at0) == 1);
    }
    {   // One IOSurface on both screens: both show it, and neither goes back to an older one.
        RedNaviProbe p; g = &p; p.start(0, 0); p.start(1, 3); uint32_t sf = 9;
        for (uint32_t i = 0; i < 30; i++) {
            const uint32_t id = 40 + i % 3;
            assert(!p.leaseStaged(id, 0, &sf) && !p.commitStaged(sf, id) && !p.presentStaged(id, i & 1) && !p.presentStaged(id, !(i & 1))); p.vblank(0); p.vblank(1);
            assert(p.stage.heads[0].front == sf && p.stage.heads[1].front == sf);
            assert(!p.leaseStaged(id, 0, &sf) && !p.commitStaged(sf, id)); p.vblank(0); p.vblank(1);      // the rest of the frame: on both
            assert(p.stage.heads[0].front == sf && p.stage.heads[1].front == sf);
        }
    }
    puts("stage_test: ok");
}
