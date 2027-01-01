// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Omar Hany Kasban (SteavenGamerYT)
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The I2C line of a lit HDMI connector from the VBIOS display object table, for a card whose GOP left the DDC registers without a usable line (pickDdcLine
// answers 0xff). From the RX 7600 XT patch in github.com/SteavenGamerYT/ASUS-X870-MAX-GAMING-WIFI7-Hackintosh-EFI (post-install/, GPL-3.0), changed 2027-01-01:
// moved out of the probe, and two connectors that name different lines give no answer.
#ifndef REDNAVI_NAVI33_DDC_VBIOS_H
#define REDNAVI_NAVI33_DDC_VBIOS_H

#include "navi33_vbios_display.h"

namespace rn_navi33 {
namespace vbios {

// 0xff when the table does not name one line. A connector that agrees on both the link encoder and the HPD pin wins over one that agrees on a single one.
inline uint8_t hdmiDdcLine(const ConnectorTable &t, uint8_t dig, uint8_t hpdSel) {
    if (!t.valid) return 0xff;
    uint8_t line = 0xff;
    for (uint32_t i = 0; i < t.count && i < kMaxConnectors; i++) {
        const ConnectorEntry &c = t.entries[i];
        if (!c.valid || c.linkType != modeset::LinkType::Hdmi || c.ddcLine >= 5u) continue;
        const bool sameDig = dig < 5u && c.dig == dig, sameHpd = hpdSel < 5u && c.hpdSel == hpdSel;
        if (sameDig && sameHpd) return c.ddcLine;
        if (!sameDig && !sameHpd) continue;
        line = (line == 0xff || line == c.ddcLine) ? c.ddcLine : 0xfe;
    }
    return line < 5u ? line : 0xff;
}

} // namespace vbios
} // namespace rn_navi33

#endif
