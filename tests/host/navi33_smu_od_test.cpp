// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "navi33_smu_od.h"

struct MockOd {
    uint8_t vram[sizeof(rn_navi33::smu_od::OverDriveTable)]{};
    int sendRc = 0;
    uint32_t lastMsg = 0;
    uint32_t lastArg = 0;
    uint32_t sends = 0;
    uint32_t writes = 0;
};

static int mockSend(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out) {
    auto *m = static_cast<MockOd *>(ctx);
    m->lastMsg = msg;
    m->lastArg = arg;
    ++m->sends;
    if (msg == rn_navi33::smu_od::kMsgTransferTableDram2Smu) ++m->writes;
    if (out) *out = 0;
    return m->sendRc;
}
static uint32_t mockRd32(void *ctx, uint64_t off) {
    auto *m = static_cast<MockOd *>(ctx);
    assert(off >= 0x1000u && off + 4u <= 0x1000u + sizeof(m->vram));
    uint32_t w = 0;
    memcpy(&w, m->vram + (off - 0x1000u), 4);
    return w;
}
static void mockWr32(void *ctx, uint64_t off, uint32_t val) {
    auto *m = static_cast<MockOd *>(ctx);
    assert(off >= 0x1000u && off + 4u <= 0x1000u + sizeof(m->vram));
    memcpy(m->vram + (off - 0x1000u), &val, 4);
}

static rn_navi33::smu_od::OverDriveTable makeSaneTable() {
    rn_navi33::smu_od::OverDriveTable t{};
    t.FeatureCtrlMask = 0x10u; // unrelated existing override bit
    t.GfxclkFmin = 500;
    t.GfxclkFmax = 2655;
    t.UclkFmin = 96;
    t.UclkFmax = 1124;
    t.Ppt = 15;
    t.FanMinimumPwm = 30;
    t.FanTargetTemperature = 89;
    t.FanZeroRpmEnable = 1;
    t.FanZeroRpmStopTemp = 50;
    t.FanMode = 0;
    t.MaxOpTemp = 110;
    t.FanLinearPwmPoints[0] = 30;
    t.FanLinearTempPoints[0] = 55;
    return t;
}

int main() {
    using namespace rn_navi33::smu_od;
    MockOd mock{};
    Transport tx{&mock, mockSend, mockRd32, mockWr32};
    const uint64_t off = 0x1000u;

    const OverDriveTable base = makeSaneTable();
    memcpy(mock.vram, &base, sizeof(base));

    // 1. Default volt_mv=0 stays read-only and never writes.
    VoltageOdController od;
    Config cfg{};
    od.configure(cfg);
    assert(od.loadBaseline(tx, off, 0x40u));
    assert(od.baseline.valid && od.baseline.sane);
    assert(!od.writesPermitted());
    assert(od.tick(tx, off, 2000000000ull, 3, 60, false));
    assert(mock.writes == 0);

    // 2. Refuses positive overvolt (clamped to 0) and refuses unset vfMaskBit.
    cfg.targetOffsetMv = 25;
    cfg.vfMaskBit = 0x4u;
    cfg.allowUnverified = true;
    od.configure(cfg);
    assert(od.cfg.targetOffsetMv == 0);
    cfg.targetOffsetMv = -80;
    cfg.vfMaskBit = 0u;
    od.configure(cfg);
    assert(od.cfg.targetOffsetMv == kMinVoltOffsetMv);
    assert(od.loadBaseline(tx, off, kRefDriverIfVersion));
    assert(!od.writesPermitted());
    assert(od.tick(tx, off, 2000000000ull, 3, 60, false) && mock.writes == 0);

    // 3. Unverified driver_if_version blocked unless explicitly opted in.
    cfg.targetOffsetMv = -25;
    cfg.vfMaskBit = 0x4u;
    cfg.allowUnverified = false;
    od.configure(cfg);
    assert(od.loadBaseline(tx, off, 0x40u));
    assert(!od.writesPermitted());

    // 4. Corrupt baseline rejected by sanity check even when allowUnverified=true.
    OverDriveTable bad{};
    bad.FanZeroRpmEnable = 99;
    memcpy(mock.vram, &bad, sizeof(bad));
    cfg.allowUnverified = true;
    od.configure(cfg);
    assert(!od.loadBaseline(tx, off, 0x40u));
    assert(od.baseline.valid && !od.baseline.sane && !od.writesPermitted());

    // 5. Dynamic undervolt preserves unrelated fields/bits, idles at 0 mV,
    //    rolls back at >= 85 C, on stale telemetry, and on restore().
    memcpy(mock.vram, &base, sizeof(base));
    cfg.targetOffsetMv = -25;
    cfg.dynamic = true;
    cfg.vfMaskBit = 0x4u;
    cfg.allowUnverified = false;
    cfg.cooldownNs = 1000000000ull;
    od.configure(cfg);
    assert(od.loadBaseline(tx, off, kRefDriverIfVersion));
    assert(od.writesPermitted());

    // Idle tier 0 stays at stock 0 mV.
    assert(od.tick(tx, off, 1000000000ull, 0, 55, false));
    assert(mock.writes == 0 && od.appliedOffsetMv == 0);

    // Active tier 2 applies -25 mV and preserves FeatureCtrlMask bit 0x10 and Ppt=15.
    assert(od.tick(tx, off, 2000000000ull, 2, 65, false));
    assert(mock.writes == 1 && od.active && od.appliedOffsetMv == -25);
    OverDriveTable written{};
    memcpy(&written, mock.vram, sizeof(written));
    assert(written.FeatureCtrlMask == (0x10u | 0x4u));
    assert(written.Ppt == 15 && written.GfxclkFmax == 2655);
    for (uint32_t i = 0; i < kNumVfZones; ++i) assert(written.VoltageOffsetPerZoneBoundary[i] == -25);

    // Thermal rollback at 85 C immediately restores stock 0 mV (ignores cooldown).
    assert(od.tick(tx, off, 2100000000ull, 3, 85, false));
    assert(mock.writes == 2 && !od.active && od.appliedOffsetMv == 0);
    memcpy(&written, mock.vram, sizeof(written));
    assert(written.FeatureCtrlMask == 0x10u && written.VoltageOffsetPerZoneBoundary[0] == 0);

    // Cooldown prevents thrashing back immediately; after 1 s re-applies cleanly.
    assert(od.tick(tx, off, 2500000000ull, 3, 60, false) && mock.writes == 2);
    assert(od.tick(tx, off, 3200000000ull, 3, 60, false) && mock.writes == 3 && od.appliedOffsetMv == -25);

    // Stale telemetry rolls back to stock immediately.
    assert(od.tick(tx, off, 3300000000ull, 3, 60, true) && mock.writes == 4 && od.appliedOffsetMv == 0);

    // Teardown restore() returns exact baseline table.
    assert(od.tick(tx, off, 4500000000ull, 3, 60, false) && mock.writes == 5);
    od.restore(tx, off);
    assert(mock.writes == 6 && !od.active && od.appliedOffsetMv == 0);
    assert(memcmp(mock.vram, &base, sizeof(base)) == 0);

    // 6. SMU transfer error disables further writes.
    mock.sendRc = -5;
    assert(!od.tick(tx, off, 6000000000ull, 3, 60, false));
    assert(od.failed && !od.writesPermitted());

    puts("navi33_smu_od_test: ok");
    return 0;
}
