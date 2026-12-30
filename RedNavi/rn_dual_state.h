// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// Which connector the second screen has. The caller holds the lock (modeLock).
#pragma once
#include <stdint.h>

namespace rn_dual {
constexpr uint32_t connector_count = 4;
constexpr uint32_t no_connector = 0xffffffffu;
enum Connector : uint32_t { hdmi_a3, hdmi_a4, dp1, dp2 };
constexpr uint32_t hpd_pin[connector_count] = {2, 0, 4, 3};   // by Connector
struct State { uint32_t second {no_connector}; };
// The sensed cables without the second screen's: the hot-plug code of the first picks the connector to move to from these bits, so it can never take the other one's.
inline uint32_t primary_levels(const State &s, uint32_t levels) {
    return s.second < connector_count ? levels & ~(1u << hpd_pin[s.second]) : levels;
}
// Which DisplayPort connector goes with HDMI, as the second screen or as the first (rednavi_dual_dp2=1): the one that is the first screen, else the one with a
// monitor, DP-1 when both have one. now: DP-2 at the moment. held: a second screen is up or starting, so nothing changes under it.
inline bool second_is_dp2(bool now, bool held, bool dpFirstPipe, bool firstIsDp2, uint32_t levels) {
    if (held) return now;
    if (dpFirstPipe) return firstIsDp2;
    if (levels & (1u << hpd_pin[dp1])) return false;
    return levels & (1u << hpd_pin[dp2]) ? true : now;
}
} // namespace rn_dual
