// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Pure, host-testable parser for the ATOM BIOS display object table (v1.4 / v1.5)
// used on Navi 33 (DCN 3.2.1) to map physical board connectors to UNIPHY / DIG
// instances, HPD pins, and DDC/I2C lines for hot-plug and cold-plug bring-up.
//
// Table layouts follow Linux drivers/gpu/drm/amd/include/atomfirmware.h and
// drivers/gpu/drm/amd/display/dc/bios/bios_parser2.c (MIT).
#ifndef REDNAVI_NAVI33_VBIOS_DISPLAY_H
#define REDNAVI_NAVI33_VBIOS_DISPLAY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "navi33_modeset.h"

namespace rn_navi33 {
namespace vbios {

constexpr uint32_t kMaxConnectors = 6u;

// ATOM object type (bits 15:12) and low-byte object IDs (ObjectID.h).
constexpr uint8_t kObjTypeEncoder = 2u;
constexpr uint8_t kObjTypeConnector = 3u;

constexpr uint8_t kEncUniphy = 0x1eu;
constexpr uint8_t kEncUniphy1 = 0x20u;
constexpr uint8_t kEncUniphy2 = 0x21u;

constexpr uint8_t kConnDviSingleI = 0x01u;
constexpr uint8_t kConnDviDualI = 0x02u;
constexpr uint8_t kConnDviSingleD = 0x03u;
constexpr uint8_t kConnDviDualD = 0x04u;
constexpr uint8_t kConnHdmiTypeA = 0x0cu;
constexpr uint8_t kConnDisplayPort = 0x13u;
constexpr uint8_t kConnEdp = 0x14u;
constexpr uint8_t kConnUsbC = 0x18u;

// ATOM display object record types (atomfirmware.h).
constexpr uint8_t kRecI2c = 1u;
constexpr uint8_t kRecHpdInt = 2u;
constexpr uint8_t kRecConnectorCap = 3u;
constexpr uint8_t kRecConnectorSpeed = 4u;
constexpr uint8_t kRecEncoderCap = 20u;
constexpr uint8_t kRecLast = 0xffu;

// Master data table indices (struct atom_master_list_of_data_tables_v2_1).
constexpr uint32_t kDataTableGpioPinLut = 12u;
constexpr uint32_t kDataTableDisplayObjectInfo = 22u;

struct ConnectorEntry {
    bool valid {false};
    uint8_t pathIndex {0};
    uint8_t connectorObjId {0};     // low byte (0x0c HDMI_TYPE_A, 0x13 DP, etc.)
    uint8_t connectorEnum {0};      // 1-based enum
    uint8_t encoderObjId {0};       // 0x1e UNIPHY, 0x20 UNIPHY1, 0x21 UNIPHY2
    uint8_t encoderEnum {0};        // 1 or 2
    uint8_t phyId {0xff};           // 0..4 (UNIPHY A..E), 0xff if unmapped
    uint8_t dig {0xff};             // link encoder / DIG back-end index (= phyId on DCN 3.2.1)
    uint8_t pllId {0xff};           // ATOM_COMBOPHY_PLL0 (20) + phyId
    uint8_t hpdSel {0xff};          // 0-based HPD pin (0..4), 0xff if absent
    uint8_t ddcLine {0xff};         // 0-based DDC/I2C line (0..4), 0xff if absent
    uint8_t i2cId {0};              // raw ATOM I2C/DDC line ID (e.g. 0x90..0x94)
    uint16_t deviceTag {0};
    uint16_t connectorCaps {0};
    uint32_t encoderCaps {0};
    uint32_t maxSpeedMhz {0};       // e.g. 12000 for HDMI 2.1 12G FRL, 13500 for UHBR13.5
    rn_navi33::modeset::LinkType linkType {rn_navi33::modeset::LinkType::Unknown};
};

struct ConnectorTable {
    bool valid {false};
    uint8_t formatRev {0};
    uint8_t contentRev {0};
    uint16_t supportedDevices {0};
    uint32_t count {0};
    ConnectorEntry entries[kMaxConnectors] {};
};

inline bool readU16(const uint8_t *buf, size_t len, size_t off, uint16_t *out) {
    if (!buf || !out || off + 2u > len) return false;
    *out = static_cast<uint16_t>(buf[off] | (static_cast<uint16_t>(buf[off + 1u]) << 8));
    return true;
}

inline bool readU32(const uint8_t *buf, size_t len, size_t off, uint32_t *out) {
    if (!buf || !out || off + 4u > len) return false;
    *out = static_cast<uint32_t>(buf[off]) |
           (static_cast<uint32_t>(buf[off + 1u]) << 8) |
           (static_cast<uint32_t>(buf[off + 2u]) << 16) |
           (static_cast<uint32_t>(buf[off + 3u]) << 24);
    return true;
}

// Map ATOM encoder object ID + enum to UNIPHY transmitter index (A=0 .. E=4).
// Matches Linux translate_encoder_to_transmitter / bios_parser2.c.
inline uint8_t encoderToPhyId(uint8_t encId, uint8_t encEnum) {
    if (encId == kEncUniphy) {
        if (encEnum == 1u) return 0u; // UNIPHY A
        if (encEnum == 2u) return 1u; // UNIPHY B
    } else if (encId == kEncUniphy1) {
        if (encEnum == 1u) return 2u; // UNIPHY C
        if (encEnum == 2u) return 3u; // UNIPHY D
    } else if (encId == kEncUniphy2) {
        if (encEnum == 1u) return 4u; // UNIPHY E
    }
    return 0xffu;
}

inline rn_navi33::modeset::LinkType connectorToLinkType(uint8_t connId) {
    using rn_navi33::modeset::LinkType;
    switch (connId) {
    case kConnHdmiTypeA:
        return LinkType::Hdmi;
    case kConnDviSingleI:
    case kConnDviDualI:
    case kConnDviSingleD:
    case kConnDviDualD:
        return LinkType::Dvi;
    case kConnDisplayPort:
    case kConnEdp:
    case kConnUsbC:
        return LinkType::DisplayPort;
    default:
        return LinkType::Other;
    }
}

// Decode a raw ATOM I2C/DDC line ID (bit 7 = HW I2C capable, low nibble = DDC engine 0..4).
inline uint8_t decodeDdcLine(uint8_t i2cId) {
    if (!(i2cId & 0x80u)) return 0xffu;
    const uint8_t line = static_cast<uint8_t>(i2cId & 0x0fu);
    return line < 5u ? line : 0xffu;
}

// Parse an ATOM VBIOS image into a ConnectorTable. Safe on arbitrary/truncated input.
inline bool parseDisplayObjects(const uint8_t *rom, size_t len, ConnectorTable *out) {
    if (!out) return false;
    *out = ConnectorTable {};
    if (!rom || len < 0x50u) return false;

    uint16_t atomOff = 0;
    if (!readU16(rom, len, 0x48u, &atomOff)) return false;
    if (static_cast<size_t>(atomOff) + 36u > len) return false;
    if (memcmp(rom + atomOff + 4u, "ATOM", 4u) != 0) return false;

    uint16_t masterDataOff = 0;
    if (!readU16(rom, len, static_cast<size_t>(atomOff) + 32u, &masterDataOff)) return false;
    const size_t dispTableEntryOff = static_cast<size_t>(masterDataOff) + 4u + 2u * kDataTableDisplayObjectInfo;
    uint16_t doOff = 0;
    if (!readU16(rom, len, dispTableEntryOff, &doOff) || doOff == 0u) return false;
    if (static_cast<size_t>(doOff) + 8u > len) return false;

    uint16_t doSize = 0;
    if (!readU16(rom, len, doOff, &doSize) || doSize < 8u) return false;
    const size_t doEnd = static_cast<size_t>(doOff) + doSize;
    if (doEnd > len) return false;

    const uint8_t fmtRev = rom[doOff + 2u];
    const uint8_t contRev = rom[doOff + 3u];
    uint16_t supportedDevs = 0;
    if (!readU16(rom, len, static_cast<size_t>(doOff) + 4u, &supportedDevs)) return false;
    const uint8_t numPaths = rom[doOff + 6u];

    out->formatRev = fmtRev;
    out->contentRev = contRev;
    out->supportedDevices = supportedDevs;

    // Both atom_display_object_path_v2 (v1.4) and v3 (v1.5) are 16 bytes.
    for (uint8_t i = 0; i < numPaths && out->count < kMaxConnectors; i++) {
        const size_t pOff = static_cast<size_t>(doOff) + 8u + static_cast<size_t>(i) * 16u;
        if (pOff + 16u > doEnd) break;

        uint16_t dispObjId = 0, recRel = 0, encObjId = 0, devTag = 0;
        if (!readU16(rom, len, pOff + 0u, &dispObjId) ||
            !readU16(rom, len, pOff + 2u, &recRel) ||
            !readU16(rom, len, pOff + 4u, &encObjId) ||
            !readU16(rom, len, pOff + 12u, &devTag)) break;

        const uint8_t objType = static_cast<uint8_t>((dispObjId >> 12) & 0x07u);
        if (objType != kObjTypeConnector) continue;

        ConnectorEntry e {};
        e.valid = true;
        e.pathIndex = i;
        e.connectorObjId = static_cast<uint8_t>(dispObjId & 0xffu);
        e.connectorEnum = static_cast<uint8_t>((dispObjId >> 8) & 0x0fu);
        e.encoderObjId = static_cast<uint8_t>(encObjId & 0xffu);
        e.encoderEnum = static_cast<uint8_t>((encObjId >> 8) & 0x0fu);
        e.phyId = encoderToPhyId(e.encoderObjId, e.encoderEnum);
        e.dig = e.phyId;
        e.pllId = e.phyId < 5u ? static_cast<uint8_t>(20u + e.phyId) : 0xffu;
        e.deviceTag = devTag;
        e.linkType = connectorToLinkType(e.connectorObjId);

        if (recRel != 0u) {
            size_t rOff = static_cast<size_t>(doOff) + recRel;
            for (unsigned guard = 0; guard < 32u && rOff + 2u <= doEnd; guard++) {
                const uint8_t rt = rom[rOff];
                const uint8_t rs = rom[rOff + 1u];
                if (rt == kRecLast || rs < 2u || rOff + rs > doEnd) break;
                const size_t body = rOff + 2u;
                const size_t bodyLen = static_cast<size_t>(rs) - 2u;
                if (rt == kRecI2c && bodyLen >= 1u) {
                    e.i2cId = rom[body];
                    e.ddcLine = decodeDdcLine(e.i2cId);
                } else if (rt == kRecHpdInt && bodyLen >= 1u) {
                    const uint8_t pinId = rom[body];
                    if (pinId >= 1u && pinId <= 5u) e.hpdSel = static_cast<uint8_t>(pinId - 1u);
                } else if (rt == kRecConnectorCap && bodyLen >= 2u) {
                    readU16(rom, len, body, &e.connectorCaps);
                } else if (rt == kRecConnectorSpeed && bodyLen >= 4u) {
                    readU32(rom, len, body, &e.maxSpeedMhz);
                } else if (rt == kRecEncoderCap && bodyLen >= 4u) {
                    readU32(rom, len, body, &e.encoderCaps);
                }
                rOff += rs;
            }
        }

        // Also parse v1.4 encoder record offset if present and encoderCaps still 0.
        if (contRev < 5u && e.encoderCaps == 0u) {
            uint16_t encRecRel = 0;
            if (readU16(rom, len, pOff + 8u, &encRecRel) && encRecRel != 0u) {
                size_t rOff = static_cast<size_t>(doOff) + encRecRel;
                for (unsigned guard = 0; guard < 16u && rOff + 2u <= doEnd; guard++) {
                    const uint8_t rt = rom[rOff];
                    const uint8_t rs = rom[rOff + 1u];
                    if (rt == kRecLast || rs < 2u || rOff + rs > doEnd) break;
                    if (rt == kRecEncoderCap && rs >= 6u) {
                        readU32(rom, len, rOff + 2u, &e.encoderCaps);
                    }
                    rOff += rs;
                }
            }
        }

        out->entries[out->count++] = e;
    }

    out->valid = out->count > 0u;
    return out->valid;
}

inline const ConnectorEntry *findByHpd(const ConnectorTable &t, uint8_t hpdSel) {
    if (!t.valid || hpdSel >= 5u) return nullptr;
    for (uint32_t i = 0; i < t.count; i++) {
        if (t.entries[i].valid && t.entries[i].hpdSel == hpdSel) return &t.entries[i];
    }
    return nullptr;
}

inline const ConnectorEntry *findByPhy(const ConnectorTable &t, uint8_t phyId) {
    if (!t.valid || phyId >= 5u) return nullptr;
    for (uint32_t i = 0; i < t.count; i++) {
        if (t.entries[i].valid && t.entries[i].phyId == phyId) return &t.entries[i];
    }
    return nullptr;
}

inline bool isTmdsConnector(const ConnectorEntry &e) {
    using rn_navi33::modeset::LinkType;
    return e.valid && e.phyId < 5u && e.hpdSel < 5u &&
           (e.linkType == LinkType::Hdmi || e.linkType == LinkType::Dvi);
}

// Find the first HDMI/DVI connector whose HPD pin is asserted in `hpdSenseMask`.
inline const ConnectorEntry *findFirstTmdsByHpdMask(const ConnectorTable &t, uint32_t hpdSenseMask) {
    if (!t.valid || !hpdSenseMask) return nullptr;
    for (uint32_t i = 0; i < t.count; i++) {
        if (isTmdsConnector(t.entries[i]) && ((hpdSenseMask & (1u << t.entries[i].hpdSel)) != 0u))
            return &t.entries[i];
    }
    return nullptr;
}

// Construct an ActiveLink targeting stream encoder 0 (DIG0 FE -> OTG0) for a
// cold-plugged HDMI/DVI connector discovered from the VBIOS object table.
inline bool buildActiveLinkForConnector(const ConnectorEntry &e, bool sinkIsHdmi,
                                        rn_navi33::modeset::ActiveLink *out) {
    using namespace rn_navi33::modeset;
    if (!out || !isTmdsConnector(e)) return false;
    ActiveLink l {};
    l.valid = true;
    const bool hdmi = (e.linkType == LinkType::Hdmi) && sinkIsHdmi;
    l.type = hdmi ? LinkType::Hdmi : LinkType::Dvi;
    l.dig = e.dig;
    l.phyId = e.phyId;
    l.hpdSel = e.hpdSel;
    l.digMode = hdmi ? 3u : 2u;     // ATOM_ENCODER_MODE_HDMI (3) / DVI (2)
    l.feMask = 1u;                  // stream encoder 0 (DIG0 FE -> OTG0)
    l.fe = 0u;
    l.ddcLine = e.ddcLine;
    l.encoderObjId = e.encoderObjId ? e.encoderObjId : encoderObjectIdForPhy(e.phyId);
    l.pllId = static_cast<uint8_t>(20u + e.phyId);
    l.connectorObjId = e.connectorObjId ? e.connectorObjId : kConnHdmiTypeA;
    l.maxTmdsKhz = kTmdsDefaultMaxKhz;
    *out = l;
    return true;
}

} // namespace vbios
} // namespace rn_navi33

#endif // REDNAVI_NAVI33_VBIOS_DISPLAY_H
