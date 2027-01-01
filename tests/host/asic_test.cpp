// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Host tests for RedNavi/asic.cpp. Run with `make test`.
// With a file argument (an IP discovery table as raw bytes) it prints what the lookup makes of it instead:
//   build/asic_test table.bin [pci device ID in hex]
#include "../../RedNavi/asic.h"
#include "../../RedNavi/gc_regs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

struct Ip { uint16_t hwId; uint8_t instance, major, minor, rev; std::vector<uint32_t> bases; };

static void put16(std::vector<uint8_t> &t, size_t o, uint32_t v) { t[o] = v & 0xFF; t[o + 1] = (v >> 8) & 0xFF; }

// A discovery table in the layout of Linux include/discovery.h: binary header v1, IP table v3 (32-bit bases), one die.
static std::vector<uint8_t> build(const std::vector<Ip> &ips) {
    const uint32_t ipOff = 0x3c, dieOff = ipOff + 14 + 16 * 4;
    std::vector<uint8_t> t(dieOff + 4, 0);
    put16(t, 4, 1);              // binary header version_major
    put16(t, 12, ipOff);         // table_list[0].offset
    put16(t, ipOff + 4, 3);      // ip_discovery_header.version
    put16(t, ipOff + 12, 1);     // num_dies
    put16(t, ipOff + 14 + 2, dieOff);
    put16(t, dieOff + 2, static_cast<uint32_t>(ips.size()));
    for (const Ip &ip : ips) {
        size_t o = t.size();
        t.resize(o + 8 + ip.bases.size() * 4, 0);
        put16(t, o, ip.hwId);
        t[o + 2] = ip.instance;
        t[o + 3] = static_cast<uint8_t>(ip.bases.size());
        t[o + 4] = ip.major; t[o + 5] = ip.minor; t[o + 6] = ip.rev;
        for (size_t i = 0; i < ip.bases.size(); i++) { put16(t, o + 8 + i * 4, ip.bases[i] & 0xFFFF); put16(t, o + 10 + i * 4, ip.bases[i] >> 16); }
    }
    return t;
}

// The five blocks of the RX 7800 XT, with the versions and bases of docs/logs/ioreg-rednavi-747e.txt, between blocks the lookup must skip.
static std::vector<Ip> navi32() {
    return {
        {22, 0, 13, 0, 0, {0x16c00, 0x2401800}},                                       // CLKA
        {RN_HWID_DMU, 0, 3, 2, 0, {0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00}},
        {RN_HWID_GC, 1, 9, 9, 9, {0x1}},                                               // not instance 0: skipped
        {RN_HWID_GC, 0, 11, 0, 3, {0x1260, 0xa000, 0x1c000, 0x2402c00}},
        {RN_HWID_MP0, 0, 13, 0, 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
        {RN_HWID_MP1, 0, 13, 0, 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
        {RN_HWID_MMHUB, 0, 3, 0, 0, {0x1a000}},
        {RN_HWID_SDMA0, 0, 6, 0, 3, {0x1260, 0xa000, 0x1c000, 0x2402c00}},
    };
}

static void testVersions() {
    std::vector<uint8_t> t = build(navi32());
    uint32_t len = static_cast<uint32_t>(t.size());
    rn_ip_version v = {};
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_GC, &v) && v.major == 11 && v.minor == 0 && v.rev == 3);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_DMU, &v) && v.major == 3 && v.minor == 2 && v.rev == 0);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_SDMA0, &v) && v.major == 6 && v.minor == 0 && v.rev == 3);
    CHECK(!rn_disc_ip_version(t.data(), len, 12, &v));                    // no VCN in this table
    bool wide = true;
    uint32_t pos = rn_disc_find_ip(t.data(), len, RN_HWID_GC, &wide);
    CHECK(pos && !wide && t[pos + 3] == 4 && t[pos + 8] == 0x60 && t[pos + 9] == 0x12);
}

static void testLookup() {
    std::vector<uint8_t> t = build(navi32());
    uint32_t len = static_cast<uint32_t>(t.size());
    const rn_asic_board *board = nullptr;
    const rn_asic *a = rn_asic_lookup(t.data(), len, 0x747E, &board);
    CHECK(a && !strcmp(a->name, "Navi 32") && board && board->vram_mb == 16384 && !strcmp(board->model, "AMD Radeon RX 7800 XT"));
    CHECK(!rn_asic_uses_halted_rs64(a) && a && !a->ladder_bringup);
    CHECK(!rn_mmhub_is_302(t.data(), len));
    {
        std::vector<Ip> mm302 = navi32();
        for (Ip &ip : mm302) if (ip.hwId == RN_HWID_MMHUB) ip.rev = 2;
        std::vector<uint8_t> t302 = build(mm302);
        CHECK(rn_mmhub_is_302(t302.data(), static_cast<uint32_t>(t302.size())));
    }
    CHECK(!rn_mmhub_is_302(nullptr, 0));
    CHECK(!rn_asic_uses_halted_rs64(nullptr));
    CHECK(!strcmp(rn_display_mode_name(RN_DISPLAY_NONE), "none"));
    CHECK(!strcmp(rn_display_mode_name(RN_DISPLAY_OWN), "own"));
    CHECK(!strcmp(rn_display_mode_name(RN_DISPLAY_INHERIT), "inherit-gop"));
    CHECK(!rn_asic_lookup(t.data(), len, 0x7480, nullptr));              // right versions, a device ID that is not a Navi 32 board
    CHECK(board && board->write_ok == 1);
    // Boards that share the device ID are told apart by the memory size the register reports (16368 MB on the 7800 XT, about 12272 MB on the 7700 XT).
    const rn_asic_board *bd = nullptr;
    bd = nullptr;
    CHECK(rn_asic_lookup(t.data(), len, 0x747E, &bd, 16368) && bd && !strcmp(bd->model, "AMD Radeon RX 7800 XT") && bd->write_ok == 1);
    bd = nullptr;
    CHECK(rn_asic_lookup(t.data(), len, 0x747E, &bd, 12272) && bd && !strcmp(bd->model, "AMD Radeon RX 7700 XT") && bd->vram_mb == 12288 && bd->psp_tmr_mb == 11776 && bd->write_ok == 1 && bd->replay && board && bd->replay_count == board->replay_count && !strncmp(bd->replay[0].name, "DP_DTO0_PHASE", 13) && bd->dp.dig == 0 && bd->dp.phy_id == 0 && bd->dp.aux == 3 && bd->dp.hpd_sel == 4);
    // The HDMI connectors are the board's, and the DIG and DP registers of both replay tables land on the same DIG4 offsets, whichever instance the capture used.
    CHECK(board && board->hdmi[0].phy == 1 && board->hdmi[0].fe == 1 && board->hdmi[0].hpd == 2 && board->hdmi[1].phy == 3 && board->hdmi[1].fe == 3 && board->hdmi[1].hpd == 0);
    CHECK(bd && bd->hdmi[0].phy == 4 && bd->hdmi[0].fe == 4 && bd->hdmi[0].hpd == 4 && bd->hdmi[1].phy == 3 && bd->hdmi[1].fe == 3 && bd->hdmi[1].hpd == 0);
    for (uint32_t i = 0; bd && board && i < bd->replay_count; i++) {
        const RNReplayReg &x = bd->replay[i], &y = board->replay[i];
        const uint32_t dx = x.baseIdx == 2 ? rn_dig4_off(x.dword) : 0, dy = y.baseIdx == 2 ? rn_dig4_off(y.dword) : 0;
        const bool dig = !strncmp(y.name, "DIG4_", 5) || !strncmp(y.name, "DP4_", 4);
        CHECK(dx == dy && (dig ? dy == y.dword : dy == 0));
    }
    // Its own DEV_INFO: 54 compute units (offset 0x30) where the ASIC's snapshot, the RX 7800 XT's, says 60.
    CHECK(bd && bd->dev_info && bd->dev_info_size == 440 && bd->dev_info[0x30] == 54 && a && a->drm_info->dev_info[0x30] == 60 && !board->dev_info);
    for (uint32_t i = 0; bd && bd->replay && i < bd->replay_count; i++) CHECK(!strstr(bd->replay[i].name, "DIG4") && !strstr(bd->replay[i].name, "DP4_"));
    CHECK(!rn_asic_lookup(t.data(), len, 0x747E, nullptr, 8176));        // a size that is no board of the ID
    CHECK(!rn_asic_lookup(t.data(), len, 0x747E, nullptr, 24560));
    CHECK(rn_asic_lookup(t.data(), len, 0x747E, nullptr, 16384) && rn_asic_lookup(t.data(), len, 0x747E, nullptr, 12288));
    // The data behind the row: the DRM_AMDGPU_INFO answers start with the device ID, and the board has its display registers.
    CHECK(a && a->drm_info && a->drm_info->dev_info_size == 448 && a->drm_info->dev_info[0] == 0x7e && a->drm_info->dev_info[1] == 0x74);
    CHECK(a && a->drm_info->fw_count == 16 && a->drm_info->max_ibs_count == 10 && a->drm_info->hw_ip_info[0][0] == 0x0b);
    CHECK(board && board->replay && board->replay_count > 100);
    CHECK(board && board->psp_tmr_mb == 15872 && (uint64_t)board->psp_tmr_mb < board->vram_mb);
    CHECK(board && board->dp.aux == 4 && board->dp.phy_id == 4 && board->dp.hpd_sel == 5 && board->dp.connector_id == 19 && board->dp.lanes == 4 && board->dp.dig == 4);

    std::vector<Ip> other = navi32();
    other[3].rev = 2;                                                     // GC 11.0.2 is Navi 33
    t = build(other);
    CHECK(!rn_asic_lookup(t.data(), static_cast<uint32_t>(t.size()), 0x747E, nullptr));

    other = navi32();
    other.pop_back();                                                     // a table without SDMA
    t = build(other);
    CHECK(!rn_asic_lookup(t.data(), static_cast<uint32_t>(t.size()), 0x747E, nullptr));
}

// Which boards take the IOFramebuffer slot (RedNaviProbe::probe): only a board with write_ok and a replay, matched by device ID and memory size.
static void testDrivesDisplay() {
    CHECK(rn_board_drives_display(0x747E, 16368));    // RX 7800 XT, RCC_CONFIG_MEMSIZE as read on the card
    CHECK(rn_board_drives_display(0x747E, 12272));    // RX 7700 XT
    CHECK(!rn_board_drives_display(0x7480, 8176));    // RX 7600: no display path
    CHECK(!rn_board_drives_display(0x744C, 24560));   // Navi 31: not in the table
    CHECK(!rn_board_drives_display(0x747E, 8176));    // a size that is no board of the ID
    CHECK(!rn_board_drives_display(0x747E, 0));       // unread size: not a wildcard
    CHECK(!rn_board_drives_display(0x747E, 0xFFFFFFFF));   // a dead read of the register
    CHECK(rn_board_accel2_delay(0x747E, 16368) == 0);  // RX 7800 XT: registers at once
    CHECK(rn_board_accel2_delay(0x747E, 12272) == 30); // RX 7700 XT
    CHECK(rn_board_accel2_delay(0x747E, 0) == 0);
    CHECK(rn_board_accel2_delay(0x7480, 8176) == 0);
    CHECK(rn_board_display(0x747E, 16368) == RN_DISPLAY_OWN);       // RX 7800 XT, RCC_CONFIG_MEMSIZE as read on the card
    CHECK(rn_board_display(0x747E, 12272) == RN_DISPLAY_OWN);       // RX 7700 XT
    CHECK(rn_board_display(0x7480, 8176) == RN_DISPLAY_INHERIT);    // RX 7600: no replay, inherits the pipe the GOP lit
    CHECK(rn_board_display(0x7480, 0) == RN_DISPLAY_NONE);          // unread size: keep the boot framebuffer
    CHECK(rn_board_display(0x744C, 24560) == RN_DISPLAY_NONE);      // Navi 31: not in the table
    CHECK(rn_board_display(0x747E, 8176) == RN_DISPLAY_NONE);       // a size that is no board of the ID
    CHECK(rn_board_display(0x747E, 0) == RN_DISPLAY_NONE);          // unread size: not a wildcard
    CHECK(rn_board_display(0x747E, 0xFFFFFFFF) == RN_DISPLAY_NONE); // a dead read of the register
}

static void testBad() {
    std::vector<uint8_t> t = build(navi32());
    rn_ip_version v;
    CHECK(!rn_disc_ip_version(nullptr, 0, RN_HWID_GC, &v));
    for (uint32_t len = 0; len < t.size(); len++) rn_asic_lookup(t.data(), len, 0x747E, nullptr);   // truncated tables must not read past the end (run under ASan to see it)
    CHECK(!rn_asic_lookup(t.data(), 0x3c, 0x747E, nullptr));
    put16(t, 4, 2);                                                       // binary header v2: another layout, not parsed
    CHECK(!rn_asic_lookup(t.data(), static_cast<uint32_t>(t.size()), 0x747E, nullptr));
}

// A table captured from a real card of another die (docs/logs/navi33/rx7600-frame121, an RX 7600 on Linux; run from the repository root, as `make test` does).
// It must read as GC 11.0.2 / DCN 3.2.1 / MP0 and MP1 13.0.7 / SDMA 6.0.2. It matches the Navi 33 row for the RX 7600 (1002:7480, 8176 MB of VRAM) and no other ID or
// memory size; that board has no write stages, so the probe stays read-only on it.
static void testRealNavi33() {
    FILE *f = fopen("docs/logs/navi33/rx7600-frame121/amdgpu_discovery.bin", "rb");
    if (!f) { printf("skipped: the Navi 33 capture is not in this checkout\n"); return; }
    std::vector<uint8_t> t(1 << 16);
    t.resize(fread(t.data(), 1, t.size(), f));
    fclose(f);
    uint32_t len = static_cast<uint32_t>(t.size());
    rn_ip_version v = {};
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_GC, &v) && v.major == 11 && v.minor == 0 && v.rev == 2);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_DMU, &v) && v.major == 3 && v.minor == 2 && v.rev == 1);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_MP0, &v) && v.major == 13 && v.minor == 0 && v.rev == 7);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_MP1, &v) && v.major == 13 && v.minor == 0 && v.rev == 7);
    CHECK(rn_disc_ip_version(t.data(), len, RN_HWID_SDMA0, &v) && v.major == 6 && v.minor == 0 && v.rev == 2);
    for (uint16_t dev : {0x747E, 0x744C, 0x1586}) CHECK(!rn_asic_lookup(t.data(), len, dev, nullptr));
    const rn_asic_board *board = nullptr;
    const rn_asic *a = rn_asic_lookup(t.data(), len, 0x7480, &board, 8176);
    CHECK(a && !strcmp(a->name, "Navi 33") && board && !strcmp(board->model, "AMD Radeon RX 7600") && board->vram_mb == 8192);
    CHECK(rn_asic_uses_halted_rs64(a) && a && a->ladder_bringup == 1);
    CHECK(rn_mmhub_is_302(t.data(), len));
    CHECK(board && board->write_ok == 0 && !board->replay && board->psp_tmr_mb == 8128 && (uint64_t)board->psp_tmr_mb < board->vram_mb);
    CHECK(a && a->drm_info && a->drm_info->dev_info[0] == 0x80 && a->drm_info->dev_info[1] == 0x74 && a->drm_info->fw_count == 16);
    const rn_asic_board *xt = nullptr;                                   // the RX 7600 XT: same ID, 16 GB
    CHECK(rn_asic_lookup(t.data(), len, 0x7480, &xt, 16368) == a && xt && !strcmp(xt->model, "AMD Radeon RX 7600 XT") && xt->vram_mb == 16384);
    CHECK(xt && xt->psp_tmr_mb == 16320 && xt->write_ok == 0 && xt->inherit_gop == 1);
    CHECK(rn_board_display(0x7480, 16368) == rn_board_display(0x7480, 8176));
    CHECK(!rn_asic_lookup(t.data(), len, 0x7480, nullptr, 12272));       // right ID, the memory of another card
    CHECK(!rn_asic_lookup(t.data(), len, 0x7480, nullptr, 4080));
}

int main(int argc, char **argv) {
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        if (!f) { perror(argv[1]); return 1; }
        std::vector<uint8_t> t(1 << 16);
        t.resize(fread(t.data(), 1, t.size(), f));
        fclose(f);
        uint32_t len = static_cast<uint32_t>(t.size());
        static const struct { const char *name; uint16_t hwId; } kBlocks[] = {{"GC", RN_HWID_GC}, {"DCN", RN_HWID_DMU}, {"MP0", RN_HWID_MP0}, {"MP1", RN_HWID_MP1}, {"SDMA", RN_HWID_SDMA0}};
        for (const auto &b : kBlocks) {
            rn_ip_version v;
            if (rn_disc_ip_version(t.data(), len, b.hwId, &v)) printf("%-4s %u.%u.%u\n", b.name, v.major, v.minor, v.rev);
            else printf("%-4s not found\n", b.name);
        }
        uint16_t dev = argc > 2 ? static_cast<uint16_t>(strtoul(argv[2], nullptr, 16)) : 0x747E;
        const rn_asic *a = rn_asic_lookup(t.data(), len, dev, nullptr);
        printf("device 0x%04x: %s\n", dev, a ? a->name : "not in the ASIC table (read-only)");
        return 0;
    }
    // rn_dig_off: the DIG4/DP4 offsets of the 7800 XT move to other instances at a stride of 0x100 (dcn_3_2_0_offset.h)
    CHECK(rn_dig_off(0x250b, 4) == 0x250b);
    CHECK(rn_dig_off(0x250b, 0) == 0x210b);      // DP0_DP_CONFIG
    CHECK(rn_dig_off(0x24b1, 0) == 0x20b1);      // DIG0_DIG_BE_CNTL
    CHECK(rn_dig_off(0x248b, 1) == 0x218b);      // DIG1_DIG_FE_CNTL
    // GC register offsets: 11.0.3 has its own memory hub offsets, 11.0.0 to 11.0.2 use the gc_11_0_0 ones
    CHECK(regGCMC_VM_FB_LOCATION_BASE == 0x1688);   // the default table is 11.0.3's
    CHECK(rn_gc_select({11, 0, 2}) == 1 && regGCMC_VM_FB_LOCATION_BASE == 0x1678 && regGCVM_L2_CNTL == 0x15bc);
    CHECK(rn_gc_select({11, 0, 3}) == 1 && regGCMC_VM_FB_LOCATION_BASE == 0x1688 && regGCVM_L2_CNTL == 0x15c0);
    CHECK(rn_gc_select({11, 5, 0}) == 0 && regGCMC_VM_FB_LOCATION_BASE == 0x1688);   // no table: the selection stays
    CHECK(rn_gb_addr_config_fallback({11, 0, 3}) == 0x444 && rn_gb_addr_config_fallback({11, 0, 2}) == 0x343 && rn_gb_addr_config_fallback({11, 0, 0}) == 0);
    testVersions();
    testLookup();
    testBad();
    testDrivesDisplay();
    testRealNavi33();
    printf(failures ? "%d FAILED\n" : "all asic tests passed\n", failures);
    return failures ? 1 : 0;
}
