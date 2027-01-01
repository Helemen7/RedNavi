// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The fan curve of the card's firmware (SMU 13.0.0 and 13.0.10): the overdrive table, its limits, and the checks before a curve is sent. The firmware runs the fan by itself, with
// the factory rules or with this curve, so the fan does not depend on the driver once the table is there. Layouts and offsets: Linux smu13_driver_if_v13_0_0.h
// (OverDriveTable_t, OverDriveLimits_t) and smu_v13_0_0_pptable.h (struct smu_13_0_0_powerplay_table); the edits are those of smu_v13_0_0_od_edit_dpm_table.
// Without the kernel, for tests/host/fan_test.cpp; RedNaviProbe::fanCommand talks to the SMU.
#ifndef RN_FAN_H
#define RN_FAN_H

#include <stdint.h>
#include <sys/errno.h>

namespace rn_fan {

enum : uint32_t {
    kTableOverdrive = 8, kTableComboPptable = 1,       // TABLE_OVERDRIVE, TABLE_COMBO_PPTABLE
    kFeatureCurve = 1u << 3, kFeatureZeroRpm = 1u << 9, // PP_OD_FEATURE_FAN_CURVE_BIT, PP_OD_FEATURE_ZERO_FAN_BIT
    kPptableBytes = 4804,                              // struct smu_13_0_0_powerplay_table
    kLimitsMinAt = 832 + 2928, kLimitsMaxAt = 832 + 3016, // smc_pptable.SkuTable.OverDriveLimitsMin and OverDriveLimitsBasicMax
    kPoints = 5,                                       // Linux sets the first five of the six points and leaves the last one alone
};
enum : uint8_t { kAuto = 0, kManual = 1 };             // FanMode_e

struct table {
    uint32_t features;                                 // which groups of settings this transfer is about; everything else in it is ignored
    int16_t voltage[6];
    uint32_t reserved;
    int16_t gfxMin, gfxMax;
    uint16_t uclkMin, uclkMax;
    int16_t ppt, tdc;
    uint8_t pwm[6], temp[6];                           // percent, hotspot in C
    uint16_t minPwm, targetRpm, limitRpm, targetTemp;
    uint8_t zeroRpm, zeroRpmStop, mode, maxOpTemp;
    uint32_t spare[13], pad[8];
};
static_assert(sizeof(table) == 140, "OverDriveTable_t");

struct limits {
    uint32_t features;
    int16_t voltage;
    uint16_t reserved1, reserved2;
    int16_t gfxMin, gfxMax;
    uint16_t uclkMin, uclkMax;
    int16_t ppt, tdc;
    uint8_t pwm, temp;
    uint16_t minPwm, targetRpm, limitRpm, targetTemp;
    uint8_t zeroRpm, zeroRpmStop, mode, maxOpTemp;
    uint32_t spare[13];
};
static_assert(sizeof(limits) == 88, "OverDriveLimits_t");

struct curve { uint8_t temp[kPoints], pwm[kPoints]; int zeroRpm; };   // zeroRpm: 0 the fan never stops, 1 it may, -1 as the card has it

// The two firmware generations these layouts are for (MP1 in the IP discovery table).
inline bool known(uint32_t major, uint32_t minor, uint32_t rev) { return major == 13 && minor == 0 && (rev == 0 || rev == 10); }

// The limits come from offsets into a large table: numbers that no card has mean that the offsets are wrong here, and nothing is sent then.
inline const char *limitsWrong(const limits &lo, const limits &hi) {
    if (!(hi.features & kFeatureCurve)) return "the card does not offer a fan curve";
    if (hi.pwm != 100 || lo.pwm > 50) return "fan speed limits not understood";
    if (lo.temp >= hi.temp || hi.temp < 90 || hi.temp > 115 || lo.temp > 50) return "temperature limits not understood";
    return nullptr;
}

// The slowest the fan may turn on the way up. Checked on the curve between the points, so that points close together at the top cannot leave the fan at its minimum below them.
struct least { uint8_t temp, pwm; };
constexpr least kLeast[] = {{75, 30}, {85, 50}};

// The speed that the curve gives at a temperature, rounded down. Below the first point the card's lowest speed is counted: what the firmware does there was not measured.
inline uint32_t speedAt(const curve &c, uint32_t temp, uint32_t lowest) {
    if (temp < c.temp[0]) return lowest;
    for (uint32_t i = 1; i < kPoints; i++) {
        const uint32_t t = c.temp[i - 1], p = c.pwm[i - 1];
        if (temp < c.temp[i]) return p + (c.pwm[i] - p) * (temp - t) / (c.temp[i] - t);
    }
    return c.pwm[kPoints - 1];
}

// Rising temperatures, no speed below the one before, inside the card's limits, fast enough on the way up, and nearly full speed while the card is still under the 110 C where it
// throttles.
inline const char *curveWrong(const curve &c, const limits &lo, const limits &hi) {
    for (uint32_t i = 0; i < kPoints; i++) {
        if (c.temp[i] < lo.temp || c.temp[i] > hi.temp) return "a temperature is outside the card's limits";
        if (c.pwm[i] < lo.pwm || c.pwm[i] > hi.pwm) return "a speed is outside the card's limits";
        if (i && c.temp[i] <= c.temp[i - 1]) return "temperatures must rise";
        if (i && c.pwm[i] < c.pwm[i - 1]) return "speeds must not fall";
    }
    if (c.temp[kPoints - 1] > 100 || c.pwm[kPoints - 1] < 80) return "the last point must be at least 80 % at 100 C or less";
    for (const least &l : kLeast) if (speedAt(c, l.temp, lo.pwm) < l.pwm) return "the fan must do at least 30 % at 75 C and 50 % at 85 C";
    if (c.zeroRpm >= 0 && !(hi.features & kFeatureZeroRpm)) return "the card does not offer the zero speed setting";
    return nullptr;
}

// The table to send: what the card had at the start, with the fan's part changed. Clocks, voltage and power are not named in `features`, so the firmware leaves them.
inline table with(const table &boot, const curve &c) {
    table t = boot;
    for (uint32_t i = 0; i < kPoints; i++) { t.temp[i] = c.temp[i]; t.pwm[i] = c.pwm[i]; }
    t.mode = kManual;
    t.features = kFeatureCurve;
    if (c.zeroRpm >= 0) { t.zeroRpm = static_cast<uint8_t>(c.zeroRpm); t.features |= kFeatureZeroRpm; }
    return t;
}

inline table factory(const table &boot, bool zeroRpmToo) {
    table t = boot;
    t.mode = kAuto;
    t.features = kFeatureCurve | (zeroRpmToo ? kFeatureZeroRpm : 0u);
    return t;
}

// What was read back says what was sent, as far as the fan goes.
inline bool taken(const table &sent, const table &got) {
    if (got.mode != sent.mode) return false;
    if ((sent.features & kFeatureZeroRpm) && got.zeroRpm != sent.zeroRpm) return false;
    for (uint32_t i = 0; sent.mode == kManual && i < kPoints; i++) if (got.temp[i] != sent.temp[i] || got.pwm[i] != sent.pwm[i]) return false;
    return true;
}

// What may still be in the card because of this driver. Set before a curve goes out, and cleared only when the card itself shows its factory rules: a transfer can fail after the card
// took the table, and the factory rules must still come back before the machine goes down.
struct left { bool curve = false, zeroRpm = false; };

// In both, send(table) and read(table &) return 0 or a negative errno. After -ETIMEDOUT the SMU does not answer and is left alone.
constexpr int kNotTaken = 1;                           // every message was answered, but the card shows something else

// The factory rules, up to three times until the card shows them. An error with `l` cleared means that they are back but something after the table failed (the clock limits).
template <class Send, class Read> int restore(const table &boot, left &l, Send send, Read read) {
    const table t = factory(boot, l.zeroRpm);
    l.curve = true;
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        rc = send(t);
        if (rc == -ETIMEDOUT) break;
        table now = {};
        const int seen = read(now);
        if (!seen && taken(t, now)) { l = left(); break; }
        rc = seen ? seen : rc ? rc : kNotTaken;
        if (rc == -ETIMEDOUT) break;
    }
    return rc;
}

// A curve. When anything goes wrong on the way, the factory rules again.
template <class Send, class Read> int give(const table &boot, const curve &c, left &l, Send send, Read read) {
    const table t = with(boot, c);
    l.curve = true;
    l.zeroRpm = l.zeroRpm || c.zeroRpm >= 0;
    int rc = send(t);
    table now = {};
    if (!rc) rc = read(now);
    if (!rc && !taken(t, now)) rc = kNotTaken;
    if (rc && rc != -ETIMEDOUT) restore(boot, l, send, read);
    return rc;
}

// "50:20 65:28 75:38 85:55 95:100", optionally with " zero=0" or " zero=1" at the end. Digits, one separator, nothing else.
inline bool parse(const char *s, curve &c) {
    c = curve();
    c.zeroRpm = -1;
    const auto number = [&s](uint32_t max, uint32_t &v) {
        const char *from = s;
        for (v = 0; *s >= '0' && *s <= '9' && s - from < 3; s++) v = v * 10 + static_cast<uint32_t>(*s - '0');
        return s != from && v <= max;
    };
    for (uint32_t i = 0; i < kPoints; i++) {
        uint32_t t = 0, p = 0;
        if (i && *s++ != ' ') return false;
        if (!number(255, t) || *s++ != ':' || !number(255, p)) return false;
        c.temp[i] = static_cast<uint8_t>(t);
        c.pwm[i] = static_cast<uint8_t>(p);
    }
    if (!*s) return true;
    for (const char *k = " zero="; *k; k++) if (*s++ != *k) return false;
    if (*s != '0' && *s != '1') return false;
    c.zeroRpm = *s++ - '0';
    return !*s;
}

// The same from a boot-arg, where a space would end the value: "50:25,65:35,75:45,85:60,95:100,zero=0". The commas become spaces; false when it is not a curve then.
constexpr uint32_t kBootTextBytes = 64;                // the longest curve has 46 characters, so one that the kernel cut to this size is never a valid one
inline bool bootText(char *s) {
    for (char *p = s; *p; p++) {
        if (*p == ' ') return false;
        if (*p == ',') *p = ' ';
    }
    curve c;
    return parse(s, c);
}

}

#endif
