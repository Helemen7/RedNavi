// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Host tests for RedNavi/navi33_vbios_display.h (ATOM BIOS display object table parser).
// Run with `make test`.

#include "navi33_ddc_vbios.h"
#include "navi33_vbios_display.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

static void putU16(uint8_t *buf, size_t off, uint16_t v) {
    buf[off] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<uint8_t>(v >> 8);
}

static void putU32(uint8_t *buf, size_t off, uint32_t v) {
    buf[off] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xffu);
    buf[off + 2u] = static_cast<uint8_t>((v >> 16) & 0xffu);
    buf[off + 3u] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

// Build a minimal synthetic ATOM v1.5 ROM with 3 paths:
//  path 0: HDMI Type A on UNIPHY A (0x1e, enum 1 -> phy 0), HPD pin 3 (hpdSel 2), DDC 0x90 (line 0), max speed 12000 MHz
//  path 1: DisplayPort on UNIPHY B (0x1e, enum 2 -> phy 1), HPD pin 1 (hpdSel 0), DDC 0x91 (line 1)
//  path 2: DVI-D on UNIPHY C (0x20, enum 1 -> phy 2), HPD pin 4 (hpdSel 3), DDC 0x92 (line 2)
static void buildSyntheticRom(uint8_t rom[512], uint8_t contRev) {
    std::memset(rom, 0, 512);
    rom[0] = 0x55;
    rom[1] = 0xaa;
    const uint16_t atomOff = 0x60u;
    const uint16_t masterDataOff = 0x90u;
    const uint16_t doOff = 0x100u;
    putU16(rom, 0x48u, atomOff);
    std::memcpy(rom + atomOff + 4u, "ATOM", 4u);
    putU16(rom, atomOff + 32u, masterDataOff);
    putU16(rom, masterDataOff + 4u + 2u * rn_navi33::vbios::kDataTableDisplayObjectInfo, doOff);

    // Display object table header at doOff (size 0xe0).
    putU16(rom, doOff, 0xe0u);
    rom[doOff + 2u] = 1u;       // formatRev
    rom[doOff + 3u] = contRev;  // contentRev (4 or 5)
    putU16(rom, doOff + 4u, 0x0007u);
    rom[doOff + 6u] = 3u;       // numPaths

    auto writePath = [&](unsigned idx, uint16_t dispObjId, uint16_t recRel, uint16_t encObjId,
                         uint16_t encRecRel, uint16_t devTag) {
        const size_t p = doOff + 8u + idx * 16u;
        putU16(rom, p + 0u, dispObjId);
        putU16(rom, p + 2u, recRel);
        putU16(rom, p + 4u, encObjId);
        putU16(rom, p + 8u, encRecRel);
        putU16(rom, p + 12u, devTag);
    };

    // Records live after 3 * 16 = 48 bytes -> relative offset 0x40, 0x60, 0x80.
    // Path 0: HDMI Type A (type=3 << 12 | enum=1 << 8 | 0x0c) on UNIPHY A (enum=1 << 8 | 0x1e).
    writePath(0, 0x310cu, 0x40u, 0x211eu, 0x00u, 0x0001u);
    {
        size_t r = doOff + 0x40u;
        rom[r] = 1u; rom[r + 1u] = 4u; rom[r + 2u] = 0x90u; r += 4u;             // I2C DDC0
        rom[r] = 2u; rom[r + 1u] = 4u; rom[r + 2u] = 3u; r += 4u;                // HPD3 -> hpdSel 2
        rom[r] = 4u; rom[r + 1u] = 6u; putU32(rom, r + 2u, 12000u); r += 6u;     // 12G speed
        rom[r] = 20u; rom[r + 1u] = 6u; putU32(rom, r + 2u, 0x12345678u); r += 6u;
        rom[r] = 0xffu; rom[r + 1u] = 2u;
    }

    // Path 1: DP (0x13) on UNIPHY B (enum=2 << 8 | 0x1e).
    writePath(1, 0x3113u, 0x60u, 0x221eu, 0x00u, 0x0002u);
    {
        size_t r = doOff + 0x60u;
        rom[r] = 1u; rom[r + 1u] = 4u; rom[r + 2u] = 0x91u; r += 4u;             // DDC1
        rom[r] = 2u; rom[r + 1u] = 4u; rom[r + 2u] = 1u; r += 4u;                // HPD1 -> hpdSel 0
        rom[r] = 0xffu; rom[r + 1u] = 2u;
    }

    // Path 2: DVI-D single (0x03) on UNIPHY C (enum=1 << 8 | 0x20), v1.4 separate encoder record at 0xa0.
    writePath(2, 0x3103u, 0x80u, 0x2120u, 0xa0u, 0x0004u);
    {
        size_t r = doOff + 0x80u;
        rom[r] = 1u; rom[r + 1u] = 4u; rom[r + 2u] = 0x92u; r += 4u;             // DDC2
        rom[r] = 2u; rom[r + 1u] = 4u; rom[r + 2u] = 4u; r += 4u;                // HPD4 -> hpdSel 3
        rom[r] = 0xffu; rom[r + 1u] = 2u;
    }
    {
        size_t r = doOff + 0xa0u;
        rom[r] = 20u; rom[r + 1u] = 6u; putU32(rom, r + 2u, 0xdeadbeefu); r += 6u;
        rom[r] = 0xffu; rom[r + 1u] = 2u;
    }
}

int main() {
    using namespace rn_navi33::vbios;
    using rn_navi33::modeset::ActiveLink;
    using rn_navi33::modeset::LinkType;

    // 1. Parse valid v1.5 ROM.
    uint8_t rom[512];
    buildSyntheticRom(rom, 5u);
    ConnectorTable t {};
    check(parseDisplayObjects(rom, sizeof(rom), &t), "v1.5 display object table parses");
    check(t.valid && t.count == 3u && t.formatRev == 1u && t.contentRev == 5u, "table header & count");

    const ConnectorEntry *hdmi = findByHpd(t, 2u);
    check(hdmi && hdmi->linkType == LinkType::Hdmi && hdmi->phyId == 0u && hdmi->ddcLine == 0u &&
          hdmi->pllId == 20u && hdmi->maxSpeedMhz == 12000u && hdmi->encoderCaps == 0x12345678u,
          "HDMI connector fields decoded");
    const ConnectorEntry *dp = findByPhy(t, 1u);
    check(dp && dp->linkType == LinkType::DisplayPort && dp->hpdSel == 0u && dp->ddcLine == 1u &&
          !isTmdsConnector(*dp), "DP connector decoded and excluded from TMDS");
    const ConnectorEntry *dvi = findByPhy(t, 2u);
    check(dvi && dvi->linkType == LinkType::Dvi && dvi->hpdSel == 3u && dvi->ddcLine == 2u &&
          isTmdsConnector(*dvi), "DVI connector decoded");

    // 2. Cold-plug HPD mask selection ignores DP and picks asserted TMDS connector.
    check(findFirstTmdsByHpdMask(t, 1u << 0) == nullptr, "DP-only HPD mask yields no TMDS connector");
    check(findFirstTmdsByHpdMask(t, (1u << 0) | (1u << 2)) == hdmi, "HDMI picked from HPD mask");
    check(findFirstTmdsByHpdMask(t, 1u << 3) == dvi, "DVI picked from HPD mask");

    // 3. Build ActiveLink for cold-plugged HDMI/DVI connectors.
    ActiveLink link {};
    check(buildActiveLinkForConnector(*hdmi, true, &link), "buildActiveLinkForConnector HDMI");
    check(link.valid && link.type == LinkType::Hdmi && link.dig == 0u && link.phyId == 0u &&
          link.hpdSel == 2u && link.ddcLine == 0u && link.digMode == 3u && link.feMask == 1u &&
          link.pllId == 20u && link.connectorObjId == kConnHdmiTypeA,
          "built HDMI ActiveLink fields");
    check(buildActiveLinkForConnector(*hdmi, false, &link) && link.type == LinkType::Dvi && link.digMode == 2u,
          "HDMI port with DVI sink drops to DVI mode");
    check(!buildActiveLinkForConnector(*dp, true, &link), "DP connector refused by TMDS builder");

    // The I2C line of an HDMI connector (navi33_ddc_vbios.h): the HDMI port here is DIG 0, HPD 2, line 0.
    check(hdmiDdcLine(t, 0u, 2u) == 0u, "DDC line from DIG and HPD");
    check(hdmiDdcLine(t, 0xffu, 2u) == 0u && hdmiDdcLine(t, 0u, 0xffu) == 0u, "DDC line from one of the two");
    check(hdmiDdcLine(t, 1u, 0u) == 0xffu, "no DDC line for a DisplayPort connector");
    check(hdmiDdcLine(t, 0xffu, 0xffu) == 0xffu, "no DDC line for an unknown connector");
    check(hdmiDdcLine(ConnectorTable {}, 0u, 2u) == 0xffu, "no DDC line from an invalid table");
    {
        ConnectorTable two {};
        two.valid = true;
        two.count = 2u;
        for (uint8_t i = 0; i < 2u; i++) {
            two.entries[i].valid = true;
            two.entries[i].linkType = LinkType::Hdmi;
            two.entries[i].dig = i;
            two.entries[i].hpdSel = i;
            two.entries[i].ddcLine = static_cast<uint8_t>(i + 1u);
        }
        check(hdmiDdcLine(two, 1u, 1u) == 2u, "the connector that agrees on both wins");
        check(hdmiDdcLine(two, 0u, 1u) == 0xffu, "two connectors with different lines are ambiguous");
    }

    // 4. Parse v1.4 ROM with separate encoder record.
    buildSyntheticRom(rom, 4u);
    check(parseDisplayObjects(rom, sizeof(rom), &t), "v1.4 display object table parses");
    dvi = findByPhy(t, 2u);
    check(dvi && dvi->encoderCaps == 0xdeadbeefu, "v1.4 separate encoder record parsed");

    // 5. Reject bad / truncated input safely.
    check(!parseDisplayObjects(nullptr, 0, &t), "null ROM refused");
    check(!parseDisplayObjects(rom, 32, &t), "short ROM refused");
    rom[0x64] = 'X'; // break "ATOM" signature
    check(!parseDisplayObjects(rom, sizeof(rom), &t) && !t.valid, "corrupt ATOM signature refused");

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("navi33_vbios_display_test: ok\n");
    return 0;
}
