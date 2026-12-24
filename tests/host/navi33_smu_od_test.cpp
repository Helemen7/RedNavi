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
};

static int mockSend(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out) {
    auto *m = static_cast<MockOd *>(ctx);
    m->lastMsg = msg;
    m->lastArg = arg;
    ++m->sends;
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

static rn_navi33::smu_od::OverDriveTable makeSaneTable() {
    rn_navi33::smu_od::OverDriveTable t{};
    t.FeatureCtrlMask = 0x10u;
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
    Transport tx{&mock, mockSend, mockRd32};
    const uint64_t off = 0x1000u;

    const OverDriveTable base = makeSaneTable();
    memcpy(mock.vram, &base, sizeof(base));

    // 1. Valid read-only baseline snapshot succeeds and passes sanity check.
    Snapshot snap{};
    assert(readSnapshot(tx, off, kRefDriverIfVersion, snap));
    assert(mock.sends == 1 && mock.lastMsg == kMsgTransferTableSmu2Dram && mock.lastArg == kTableOverDrive);
    assert(snap.valid && snap.sane && snap.driverIfVersion == kRefDriverIfVersion);
    assert(snap.table.MaxOpTemp == 110 && snap.table.FanTargetTemperature == 89);

    // 2. Corrupt baseline is flagged insane.
    OverDriveTable bad{};
    bad.FanZeroRpmEnable = 99;
    memcpy(mock.vram, &bad, sizeof(bad));
    assert(readSnapshot(tx, off, 0x40u, snap));
    assert(snap.valid && !snap.sane);

    // 3. SMU transfer error propagates cleanly.
    mock.sendRc = -5;
    assert(!readSnapshot(tx, off, kRefDriverIfVersion, snap));
    assert(!snap.valid && snap.readRc == -5);

    puts("navi33_smu_od_test: ok");
    return 0;
}
