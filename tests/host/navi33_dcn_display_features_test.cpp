// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for Navi 33 DCN 3.2.1 display features:
// - MPCC_OGAM 1D LUT gamma (custom float 6e12/6e10, identity bypass, RAM A/B toggle)
// - DPMS sleep/wake state machine
// - 64/128/256 HiDPI hardware cursor geometry & position clipping
// - DisplayPort 1.4 SST link training (CR, EQ, swing/pre-emphasis, rate/lane fallback)
// - Multi-pipe topology, scanout slot partitioning, and AGDC multi-head caps
// - VRR / Adaptive-Sync EDID parser and OTG DRR register encoder
// - CTA-861 Audio SAD/ELD builder and HDMI ACR N/CTS register encoder
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "navi33_dcn_gamma.h"
#include "navi33_dcn_dpms.h"
#include "navi33_cursor.h"
#include "navi33_dp_train.h"
#include "navi33_multipipe.h"
#include "navi33_dcn_vrr.h"
#include "navi33_dcn_audio.h"
#include "navi33_modeset.h"
#include "navi33_dcn321.h"

static void testGamma() {
    using namespace rn_navi33::dcn_gamma;

    // 1. Custom float 6e12 / 6e10 spot checks (bias = 31).
    assert(encodeFloat6e12(0ull) == 0u);
    assert(encodeFloat6e12(1ull << 32) == (31u << 12));       // 1.0 -> exp=31, mant=0
    assert(encodeFloat6e12(1ull << 22) == (21u << 12));       // 2^-10 -> exp=21, mant=0
    assert(encodeFloat6e12(3ull << 31) == ((31u << 12) | 0x800u)); // 1.5 -> exp=31, mant=0.5
    assert(encodeFloat6e10(1ull << 32) == (31u << 10));       // 1.0 in 6e10

    // 2. Identity table triggers bypass.
    uint16_t idR[256], idG[256], idB[256];
    for (uint32_t i = 0; i < 256; i++) idR[i] = idG[i] = idB[i] = static_cast<uint16_t>((i * 65535u + 127u) / 255u);
    assert(isIdentityLut(idR, idG, idB, 256u));
    HwLut lut {};
    assert(buildHwLut(idR, idG, idB, 256u, &lut));
    assert(lut.bypass);

    // 3. Non-identity Night Shift tint (warm red, reduced blue) produces 153 points & rgbEqual=false.
    uint16_t nsR[256], nsG[256], nsB[256];
    for (uint32_t i = 0; i < 256; i++) {
        nsR[i] = idR[i];
        nsG[i] = static_cast<uint16_t>((idG[i] * 85u) / 100u);
        nsB[i] = static_cast<uint16_t>((idB[i] * 60u) / 100u);
    }
    assert(!isIdentityLut(nsR, nsG, nsB, 256u));
    assert(buildHwLut(nsR, nsG, nsB, 256u, &lut));
    assert(!lut.bypass);
    assert(!lut.rgbEqual);
    assert(lut.pointCount == kHwPoints);
    assert(lut.lutR[kHwPoints - 1u] == (31u << 12));
    assert(lut.lutB[kHwPoints - 1u] < lut.lutR[kHwPoints - 1u]);
    assert(lut.endCntl2[0] == (31u << 10));

    // 4. Program into mock segment 3 MMIO and verify double-buffered RAM A -> RAM B flip.
    uint32_t regs[0x240] {};
    uint32_t lutWrites = 0u;
    auto rd3 = [&](uint32_t d) -> uint32_t { return regs[d]; };
    auto wr3 = [&](uint32_t d, uint32_t v) {
        regs[d] = v;
        if (d == kOgamBase[0] + kOffLutData) lutWrites++;
        if (d == kMpccMemPwrCtrl[0] && (v & kMemPwrDis)) regs[d] &= ~kMemPwrStateMask;
    };
    auto delayUs = [&](uint32_t) {};

    // First update from bypass selects RAM A (SELECT=0), writes 3*153 LUT entries.
    assert(programPipeOgam(0u, lut, rd3, wr3, delayUs));
    assert((regs[kOgamBase[0] + kOffControl] & kOgamModeMask) == kOgamModeRam);
    assert((regs[kOgamBase[0] + kOffControl] & kOgamSelectBit) == 0u);
    assert(lutWrites == 3u * kHwPoints);

    // Hardware latches RAM A active -> next update selects RAM B (SELECT=1).
    regs[kOgamBase[0] + kOffControl] |= (kOgamModeRam << 7); // MODE_CURRENT = RAM, SELECT_CURRENT = 0 (RAMA)
    lutWrites = 0u;
    assert(programPipeOgam(0u, lut, rd3, wr3, delayUs));
    assert((regs[kOgamBase[0] + kOffControl] & kOgamSelectBit) != 0u);
    assert(lutWrites == 3u * kHwPoints);

    // 5. Normalization from 8-bit 1-channel macOS gamma table.
    uint8_t tbl8[4] = {0, 85, 170, 255};
    uint16_t oR[4], oG[4], oB[4];
    assert(normalizeMacGammaTable(1u, 4u, 8u, tbl8, oR, oG, oB));
    assert(oR[0] == 0u && oR[3] == 0xffffu && oG[2] == 0xaaaau && oB[1] == 0x5555u);

    // 6. Non-zero black point (lifted dark floor) must encode startBase = y(0) and slope = (y(2^-10)-y(0))<<10.
    uint16_t liftR[256], liftG[256], liftB[256];
    for (uint32_t i = 0; i < 256; i++) {
        // Constant 0.5 -> y(0) = 0.5, y(2^-10) = 0.5, slope = 0.
        liftR[i] = 32768u;
        // Lifted linear ramp from 0.25 to 1.0 -> y(0) = 0.25, positive slope < 1.0.
        liftG[i] = static_cast<uint16_t>(16384u + ((i * (65535u - 16384u)) / 255u));
        // Zero-anchored linear ramp -> startBase == 0.
        liftB[i] = idB[i];
    }
    HwLut liftLut {};
    assert(buildHwLut(liftR, liftG, liftB, 256u, &liftLut));
    assert(!liftLut.bypass);
    assert(liftLut.startBase[2] != 0u);          // R channel (index 2) lifted to ~0.5
    assert(liftLut.startSlope[2] == 0u);         // flat constant R has 0 slope
    assert(liftLut.startBase[1] != 0u);          // G channel (index 1) lifted to ~0.25
    assert(liftLut.startSlope[1] != 0u);         // G ramp has positive slope
    assert(liftLut.startBase[0] == 0u);          // B channel (index 0) starts at 0
}

static void testDpms() {
    using namespace rn_navi33::dcn_dpms;
    Controller c {};
    Policy pol {};
    // Opt-in disabled -> NoOp.
    assert(c.planTransition(false, pol).action == Action::NoOp);

    // Opt-in enabled, live pipe, no link control -> BlankOnly.
    pol.optIn = true;
    pol.hasLivePipe = true;
    pol.canControlLink = false;
    Plan p = c.planTransition(false, pol);
    assert(p.action == Action::SleepBlankOnly && p.disableVblIrq);
    c.recordResult(p, true);
    assert(c.state == State::Blanked && c.sleepCount == 1u);

    // Wake from BlankOnly restores cursor + gamma + VBL.
    p = c.planTransition(true, pol);
    assert(p.action == Action::WakeBlankOnly && p.enableVblIrq && p.restoreCursor && p.restoreGamma);
    c.recordResult(p, true);
    assert(c.state == State::Awake && c.wakeCount == 1u);

    // Full sleep + full wake with link control.
    pol.canControlLink = true;
    p = c.planTransition(false, pol);
    assert(p.action == Action::SleepFull && p.targetState == State::Sleeping);
    c.recordResult(p, true);
    assert(c.isAsleep());
    p = c.planTransition(true, pol);
    assert(p.action == Action::WakeFull && p.targetState == State::Awake);
    c.recordResult(p, true);
    assert(!c.isAsleep() && c.wakeCount == 2u);
}

static void testCursor() {
    using namespace rn_navi33::cursor;
    // An RX 7600 at 1920x1080, 180 Hz (a line is 5.0 us): VUPDATE starts in line 17. Register values read on the card.
    const auto wait = [](uint32_t line) { return vupdateWaitUs(line, 0x001d0455u, 13u, 0x014001f9u, 1112u, 2020u, 404320u); };
    assert(wait(18) > 0u && wait(17) > 0u && wait(4) > 0u);                                  // in it, and less than 70 us before it
    assert(wait(2) == 0u && wait(19) == 0u && wait(35) == 0u && wait(600) == 0u && wait(1111) == 0u && wait(1112) == 0u);
    for (uint32_t line = 4; line <= 18; line++) assert(line * 5u + wait(line) > 18u * 5u && wait(line) <= 90u);      // it is over after the wait
    assert(vupdateWaitUs(1111, 0x00040455u, 3u, 0x014001f9u, 1112u, 2020u, 404320u) > 0u);      // VUPDATE in line 2, seen from the end of the frame before
    // A blank shorter than the start-up, as on an RX 7700 XT at 3440x1440, 240 Hz (blank end 42, start-up 44, 1485 lines; a line of 2.8 us is assumed): VUPDATE starts in line 1484.
    const auto early = [](uint32_t line) { return vupdateWaitUs(line, 0x002a05cau, 44u, 0x014001f9u, 1485u, 3600u, 1283040u); };
    assert(early(1484) > 0u && early(0) > 0u && early(1470) > early(1480) && early(2) == 0u && early(700) == 0u && early(1440) == 0u);
    assert(vupdateWaitUs(17, 0x001d0455u, 13u, 0x014001f9u, 1112u, 0u, 404320u) == 0u && vupdateWaitUs(17, 0x001d0455u, 13u, 0x014001f9u, 1112u, 2020u, 0u) == 0u);
    assert(!selectGeometry(0, 32).valid);
    assert(!selectGeometry(257, 64).valid);

    const auto g64 = selectGeometry(32, 48);
    assert(g64.valid && g64.pitchPixels == 64u && g64.pitchCode == 0u && g64.linesPerChunk == 3u);
    const auto g128 = selectGeometry(96, 96);
    assert(g128.valid && g128.pitchPixels == 128u && g128.pitchCode == 1u && g128.linesPerChunk == 2u);
    const auto g256 = selectGeometry(192, 192);
    assert(g256.valid && g256.pitchPixels == 256u && g256.pitchCode == 2u && g256.linesPerChunk == 1u);
    assert(g256.surfaceBytes == kVramBytes);

    const uint32_t ctl256 = packControl(0u, g256);
    assert(((ctl256 >> 8) & 7u) == 2u);
    assert(((ctl256 >> 16) & 3u) == 2u);
    assert(((ctl256 >> 24) & 0x1fu) == 1u);
    assert(packSize(g256) == ((256u << 16) | 256u));

    const auto pos = computePosition(-12, -8, 128, 128, 3840, 2160, 533250, true, true);
    assert(pos.visible && pos.posX == 0u && pos.posY == 0u && pos.hotX == 12u && pos.hotY == 8u);
    const auto offscreen = computePosition(3840, 0, 128, 128, 3840, 2160, 533250, true, true);
    assert(!offscreen.visible);
}

static void testDpTrainAndModeset() {
    using namespace rn_navi33::dp_train;
    uint8_t dpcd[15] {};
    dpcd[kDpcdRev] = 0x14u;
    dpcd[kDpcdMaxLinkRate] = kRateHbr3;
    dpcd[kDpcdMaxLaneCount] = 4u | 0x80u | 0x40u; // 4 lanes, enhanced framing, TPS3
    dpcd[kDpcdMaxDownspread] = 0x80u;             // TPS4
    dpcd[kDpcdAuxRdInterval] = 1u;                // 4000 us
    SinkCaps caps {};
    assert(parseSinkCaps(dpcd, &caps));
    assert(caps.maxLinkRate == kRateHbr3 && caps.maxLaneCount == 4u && caps.tps4Supported);
    assert(selectEqPattern(caps, kRateHbr3) == kTps4);
    assert(selectEqPattern(caps, kRateHbr2) == kTps3);
    assert(selectEqPattern(caps, kRateHbr) == kTps2);

    // 4K60 24bpp (~533 MHz) requires at least HBR2 x 4 lanes.
    uint8_t selRate = 0, selLanes = 0;
    assert(selectConfigForMode(caps, 533250u, 24u, &selRate, &selLanes));
    assert(selLanes == 4u && selRate == kRateHbr2);

    // Simulate a link where HBR3 fails CR, falls back to HBR2, requests swing=2 pre=1, and locks!
    uint8_t curRate = 0, curLanes = 0, curTps = 0;
    uint8_t lastSwing[4] {}, lastPre[4] {};
    auto auxWr = [&](uint32_t addr, const uint8_t *buf, uint32_t len) -> bool {
        if (addr == kDpcdLinkBwSet && len >= 2u) { curRate = buf[0]; curLanes = buf[1] & 0x1fu; }
        if (addr == kDpcdTrainingPatternSet && len >= 1u) curTps = buf[0];
        return true;
    };
    auto auxRd = [&](uint32_t addr, uint8_t *buf, uint32_t len) -> bool {
        if (addr == kDpcdLane01Status && len >= 6u) {
            memset(buf, 0, len);
            if (curRate == kRateHbr3) {
                // Force CR failure at HBR3 so fallback to HBR2 is exercised.
                buf[4] = 0x33u; buf[5] = 0x33u; // swing=3 on all lanes
                return true;
            }
            // At HBR2: lock CR once swing >= 1, lock EQ once pre >= 1.
            if (curTps == kTps1) {
                if (lastSwing[0] >= 1u) { buf[0] = 0x11u; buf[1] = 0x11u; }
                else { buf[4] = 0x55u; buf[5] = 0x55u; } // request swing=1, pre=1
            } else {
                if (lastPre[0] >= 1u) { buf[0] = 0x77u; buf[1] = 0x77u; buf[2] = 0x01u; }
                else { buf[4] = 0x55u; buf[5] = 0x55u; }
            }
            return true;
        }
        return false;
    };
    auto setPhy = [&](uint8_t r, uint8_t l, const uint8_t sw[4], const uint8_t pe[4]) -> bool {
        curRate = r; curLanes = l;
        memcpy(lastSwing, sw, 4); memcpy(lastPre, pe, 4);
        return true;
    };
    uint8_t finalHwPat = 0xff;
    auto setPat = [&](uint8_t tps) { finalHwPat = tps; };
    auto delayUs = [&](uint32_t) {};

    const TrainResult tr = trainLink(caps, kRateHbr3, 4u, auxRd, auxWr, setPhy, setPat, delayUs);
    assert(tr.ok);
    assert(tr.trainedRate == kRateHbr2 && tr.trainedLanes == 4u);
    assert(tr.fallbackCount == 1u);
    assert(finalHwPat == kTpsDisable);

    // Verify modeSupportedOnLink lifts resolution lock when dpTrainAllowed == true.
    rn_navi33::modeset::ActiveLink link {};
    link.valid = true;
    link.type = rn_navi33::modeset::LinkType::DisplayPort;
    link.digMode = 0;
    link.hpdSel = 0;
    link.dp.rate = kRateHbr;
    link.dp.lanes = 4;
    link.dp.maxRate = kRateHbr2;
    link.dp.maxLanes = 4;
    link.dp.bitsPerPixel = 24;
    link.dp.dtoPhase = 100000;
    link.dp.dtoModulo = 1000000;
    link.dp.bootPixelClockKhz = 148500;
    link.dp.width = 1920;
    link.dp.height = 1080;

    rn_mode m4k {};
    m4k.hactive = 3840; m4k.hfp = 48; m4k.hsync = 32; m4k.hbp = 80; m4k.htotal = 4000;
    m4k.vactive = 2160; m4k.vfp = 3; m4k.vsync = 5; m4k.vbp = 54; m4k.vtotal = 2222;
    m4k.pclk_khz = 533250; m4k.refresh_hz = 60;

    link.dpTrainAllowed = false;
    assert(!rn_navi33::modeset::modeSupportedOnLink(link, m4k, 0, 0));
    link.dpTrainAllowed = true;
    assert(rn_navi33::modeset::modeSupportedOnLink(link, m4k, 0, 0));
}

static void testMultipipeVrrAudioAnd10Bit() {
    // 1. Multi-pipe slot partitioning & AGDC caps.
    uint64_t slots[4] {};
    const uint64_t perSlot = rn_navi33::multipipe::partitionScanoutWindow(0x00800000ull, 0x0A200000ull, 3u, slots);
    assert(perSlot >= (48ull << 20)); // ~51 MiB per pipe for 3 monitors
    assert(slots[0] == 0x00800000ull && slots[1] == slots[0] + perSlot && slots[2] == slots[1] + perSlot);

    const uint64_t fbs[2] = {0x11110000ull, 0x22220000ull};
    const auto agdc = rn_navi33::multipipe::buildAgdcCaps(fbs, 2u);
    assert(agdc.maxFramebuffers == 2u);
    assert(agdc.portMask == ((1ull << 1) | (1ull << 2)));
    assert(agdc.count[0] == 2u && agdc.framebuffers[1] == 0x22220000ull);

    // 2. VRR EDID 0xFD + HF-VSDB + DRR register calculation.
    uint8_t edid[256] {};
    // Base block Monitor Range Limits at offset 54: 48..144 Hz.
    edid[54 + 3] = 0xfdu;
    edid[54 + 5] = 48u;
    edid[54 + 6] = 144u;
    // CTA extension block at offset 128: basic audio + Audio Data Block (2ch LPCM) + Speaker Alloc + HF-VSDB VRR 40..120 Hz.
    edid[128 + 0] = 0x02u; // CTA-861
    edid[128 + 1] = 0x03u; // rev 3
    edid[128 + 2] = 4u + 4u + 4u + 11u; // dtd offset
    edid[128 + 3] = 0x40u; // basic audio
    // Audio Data Block (tag 1, len 3) at 132:
    edid[132] = (1u << 5) | 3u;
    edid[133] = (1u << 3) | 1u; // LPCM, 2 channels
    edid[134] = 0x07u;          // 32/44.1/48 kHz
    edid[135] = 0x07u;          // 16/20/24-bit
    // Speaker Allocation (tag 4, len 3) at 136:
    edid[136] = (4u << 5) | 3u;
    edid[137] = 0x01u;          // FL/FR
    // HF-VSDB (tag 3, len 10) at 140:
    edid[140] = (3u << 5) | 10u;
    edid[141] = 0xd8u; edid[142] = 0x5du; edid[143] = 0xc4u;
    edid[149] = 40u;   // VRRmin = 40 Hz, VRRmax[9:8] = 0
    edid[150] = 120u;  // VRRmax[7:0] = 120 Hz

    const auto vrr = rn_navi33::dcn_vrr::parseEdidVrrCaps(edid, sizeof(edid));
    assert(vrr.supported && vrr.fromMonitorRangeDesc && vrr.fromHdmiHfVsdb);
    assert(vrr.minHz == 40u && vrr.maxHz == 120u);

    rn_mode m1080p100 {};
    m1080p100.hactive = 1920; m1080p100.htotal = 2080;
    m1080p100.vactive = 1080; m1080p100.vtotal = 1099;
    m1080p100.pclk_khz = 228700; m1080p100.refresh_hz = 100;
    const auto drr = rn_navi33::dcn_vrr::computeDrrRegs(m1080p100, vrr, true);
    assert(drr.enabled);
    assert(drr.vTotalMinReg == 1098u);
    assert(drr.vTotalMaxReg > 2700u && drr.vTotalMaxReg < 2800u); // 228.7MHz / (2080*40) ~= 2748
    assert((drr.vTotalControlReg & rn_navi33::dcn_vrr::kVTotalMinSel) != 0u);

    // 3. Audio SAD / ELD + HDMI ACR N/CTS exact values.
    const auto aud = rn_navi33::dcn_audio::parseEdidAudioCaps(edid, sizeof(edid));
    assert(aud.supported && aud.sadCount == 1u && aud.speakerAllocation == 0x01u);
    assert(aud.sads[0].formatCode() == 1u && aud.sads[0].maxChannels() == 2u);
    uint8_t eld[rn_navi33::dcn_audio::kMaxEldBytes] {};
    const uint32_t eldLen = rn_navi33::dcn_audio::buildEld(aud, "VA27EHF", 0x06b3u, 0x2701u, false, eld);
    assert(eldLen == 20u + 7u + 3u);
    assert((eld[0] >> 3) == 2u && eld[7] == 0x01u);

    const auto acr148 = rn_navi33::dcn_audio::computeHdmiAcr(148500u, 48000u);
    assert(acr148.n == 6144u && acr148.cts == 148500u);
    const auto acr297 = rn_navi33::dcn_audio::computeHdmiAcr(297000u, 48000u);
    assert(acr297.n == 5120u && acr297.cts == 247500u);
    assert(rn_navi33::dcn_audio::packAcrReg0(acr148.cts) == (148500u << 12));

    // 4. DCN 3.2.1 planFlip accepts both 8-bit (8) and 10-bit (10) linear surfaces.
    rn_navi33::dcn321::Device dev {rn_navi33::dcn321::kDcnVersion, 0x1000, 0x10000, true, true};
    rn_navi33::dcn321::Snapshot snap {};
    snap.pipe = 0; snap.otgEnabled = true; snap.clockOn = true; snap.timingAgrees = true;
    snap.pixelFormat = 10u; // ARGB2101010
    snap.viewportWidth = 1920; snap.viewportHeight = 1080; snap.pitchPixels = 1920;
    rn_navi33::dcn321::Surface surf {};
    surf.mcAddress = 0x8008000000ull; surf.ownedVramBegin = 0x8000000000ull;
    surf.ownedVramEnd = 0x8010000000ull; surf.pitchPixels = 1920; surf.height = 1080;
    surf.independentlyPinned = true;
    assert(rn_navi33::dcn321::planFlip(dev, 0, snap, surf).error == rn_navi33::dcn321::Error::Ok);

    // 5. True 10-bit wire output encoder (FMT + HDMI DeepColor/GCP + DP MSA MISC0).
    {
        using namespace rn_navi33::modeset;
        const auto dc10 = computeDeepColorRegs(true, bit::kFmtSpatialDitherEn, 0u, 0u, 0u, 0x20000000u);
        assert(dc10.is10Bit && dc10.surfacePixelFormat == 10u);
        assert((dc10.fmtBitDepthControl & bit::kFmtTruncateEn) != 0u);
        assert((dc10.fmtBitDepthControl & bit::kFmtTruncateDepthMask) == bit::kFmtTruncateDepth10bpc);
        assert((dc10.fmtBitDepthControl & bit::kFmtSpatialDitherEn) == 0u);
        assert((dc10.hdmiControl & bit::kHdmiDeepColorEnable) != 0u);
        assert((dc10.hdmiControl & bit::kHdmiDeepColorDepthMask) == bit::kHdmiDeepColorDepth30);
        assert((dc10.hdmiVbiPacketControl & (bit::kHdmiGcSend | bit::kHdmiGcCont)) == (bit::kHdmiGcSend | bit::kHdmiGcCont));
        assert((dc10.hdmiGc & bit::kHdmiGcDefaultPhase) != 0u);
        assert((dc10.dpMsaColorimetry & bit::kDpMsaMisc0BpcMask) == bit::kDpMsaMisc0Bpc10);

        const auto dc8 = computeDeepColorRegs(false, dc10.fmtBitDepthControl, dc10.hdmiControl,
                                              dc10.hdmiVbiPacketControl, dc10.hdmiGc, dc10.dpMsaColorimetry);
        assert(!dc8.is10Bit && dc8.surfacePixelFormat == 8u);
        assert((dc8.fmtBitDepthControl & bit::kFmtTruncateDepthMask) == bit::kFmtTruncateDepth8bpc);
        assert((dc8.hdmiControl & bit::kHdmiDeepColorEnable) == 0u);
        assert((dc8.hdmiVbiPacketControl & (bit::kHdmiGcSend | bit::kHdmiGcCont)) == 0u);
        assert((dc8.dpMsaColorimetry & bit::kDpMsaMisc0BpcMask) == bit::kDpMsaMisc0Bpc8);
    }

    // 6. Complete HDMI Audio InfoFrame, Azalia ELD indirect writes, and DisplayPort SST audio.
    {
        using namespace rn_navi33::dcn_audio;
        const auto aif2 = buildAudioInfoFrame(2u, 0x00u, 0u);
        assert(((0x84u + 0x01u + 0x0au + 0x01u + 0x00u + aif2.checksum) & 0xffu) == 0u);
        assert(((aif2.info0 >> 8) & 7u) == 1u); // CC=1 (2 channels)
        const auto aif8 = buildAudioInfoFrame(8u, 0x13u, 0u);
        assert(((0x84u + 0x01u + 0x0au + 0x07u + 0x13u + aif8.checksum) & 0xffu) == 0u);
        assert((packAudioPacketControl2(2u) & kAfmtAudioChannelEnableMask) == (0x03u << 8));
        assert((packAudioPacketControl2(2u) & kAfmtAudioLayoutSelect) == 0u);
        assert((packAudioPacketControl2(8u) & kAfmtAudioChannelEnableMask) == (0xffu << 8));
        assert((packAudioPacketControl2(8u) & kAfmtAudioLayoutSelect) != 0u);

        const auto dpEn = computeDpAudioRegs(0x00100000u, 2u, 0x01u, true);
        assert(dpEn.enabled);
        assert((dpEn.dpSecCntl & (kDpSecStreamEnable | kDpSecAudioMask | 0x00100000u)) ==
               (kDpSecStreamEnable | kDpSecAudioMask | 0x00100000u));
        assert(dpEn.dpSecAudN == kDpSecAudNDefault);
        assert(dpEn.dpSecTimestamp == kDpSecTimestampModeProgrammable);
        const auto dpDis = computeDpAudioRegs(dpEn.dpSecCntl, 2u, 0x01u, false);
        assert(!dpDis.enabled);
        assert((dpDis.dpSecCntl & kDpSecAudioMask) == 0u);
        assert((dpDis.dpSecCntl & 0x00100000u) == 0x00100000u); // preserves GSP0 enable

        uint32_t azWrites = 0u;
        uint32_t lastIdx = 0u, lastDat = 0u;
        const uint32_t written = writeAzaliaEld(0u, eld, eldLen, [&](uint32_t reg, uint32_t val) {
            if (reg == kRegAzaliaEndpointIndex) lastIdx = val;
            if (reg == kRegAzaliaEndpointData) { lastDat = val; azWrites++; }
        });
        assert(written == eldLen && azWrites == eldLen && lastIdx == kAzaliaRegEldData);
        assert((lastDat >> 8) == eldLen - 1u && (lastDat & 0xffu) == eld[eldLen - 1u]);
    }

    // 7. VRR FreeSync SPD InfoFrame, HDMI 2.1 VRR EMP (VTEM), VPG GSP write, and DPCD 0x0007/0x0107.
    {
        using namespace rn_navi33::dcn_vrr;
        const auto spd = buildFreeSyncSpdInfoFrame(vrr, true);
        assert(spd.valid && spd.hb[0] == 0x83u && spd.sb[1] == 0x1au && spd.sb[2] == 0x00u && spd.sb[3] == 0x00u);
        assert(spd.sb[6] == 0x07u && spd.sb[7] == 40u && spd.sb[8] == 120u);
        uint32_t spdSum = spd.hb[0] + spd.hb[1] + spd.hb[2];
        for (uint32_t i = 0u; i <= 8u; i++) spdSum += spd.sb[i];
        assert((spdSum & 0xffu) == 0u);

        const auto emp = buildHdmiVrrEmp(true, 120u, 8u);
        assert(emp.valid && emp.hb[0] == 0x7fu && emp.hb[1] == 0xc0u);
        assert(emp.sb[2] == 0x01u && emp.sb[4] == 0x01u && emp.sb[6] == 0x04u);
        assert(emp.sb[7] == 0x01u && emp.sb[8] == 8u && emp.sb[10] == 120u);

        assert(dpcdAdaptiveSyncSupported(0x40u));
        assert(!dpcdAdaptiveSyncSupported(0x01u));
        assert(dpcdDownspreadCtrlForVrr(0x10u, true) == 0x90u);
        assert(dpcdDownspreadCtrlForVrr(0x90u, false) == 0x10u);

        uint32_t accessIdx = 0xffu, updateMask = 0u, dataCount = 0u;
        writeVpgGenericPacket(1u, 2u, emp,
                              [](uint32_t) -> uint32_t { return 0u; },
                              [&](uint32_t reg, uint32_t val) {
                                  if (reg == kRegVpgGenericPacketAccessCtrl + kDigStride) accessIdx = val;
                                  if (reg == kRegVpgGenericPacketData + kDigStride) dataCount++;
                                  if (reg == kRegVpgGspFrameUpdateCtrl + kDigStride) updateMask = val;
                              });
        assert(accessIdx == 2u * kVpgPacketDwords);
        assert(dataCount == 9u);
        assert(updateMask == (1u << 2));
    }

    // 8. Multi-pipe secondary head config builder.
    {
        using namespace rn_navi33::multipipe;
        Topology topo {};
        topo.activeCount = 2u;
        topo.pipes[0].active = true; topo.pipes[0].pipeIndex = 0; topo.pipes[0].scanoutVramOffset = slots[0]; topo.pipes[0].scanoutSlotBytes = perSlot;
        topo.pipes[1].active = true; topo.pipes[1].pipeIndex = 1; topo.pipes[1].dig = 2; topo.pipes[1].fe = 1;
        topo.pipes[1].scanoutVramOffset = slots[1]; topo.pipes[1].scanoutSlotBytes = perSlot;
        assert(resolvePipe(topo, 1u) == &topo.pipes[1]);
        assert(resolvePipe(topo, 2u) == nullptr);
        assert(!buildSecondaryHeadConfig(topo, 0u, 0xe0000000ull, 1920, 1080, 7680, 60).valid);
        const auto h1 = buildSecondaryHeadConfig(topo, 1u, 0xe0000000ull, 2560, 1440, 10240, 144);
        assert(h1.valid && h1.pipeIndex == 1 && h1.dig == 2 && h1.fe == 1);
        assert(h1.scanoutPhys == 0xe0000000ull + slots[1]);
        assert(h1.width == 2560u && h1.height == 1440u && h1.refreshHz == 144u);
        topo.pipes[1].width = 3840; topo.pipes[1].height = 2160; topo.pipes[1].refreshHz = 120;
        const auto h1Own = buildSecondaryHeadConfig(topo, 1u, 0xe0000000ull, 2560, 1440, 10240, 144);
        assert(h1Own.valid && h1Own.width == 3840u && h1Own.height == 2160u && h1Own.refreshHz == 120u);
    }
}

int main() {
    testGamma();
    testDpms();
    testCursor();
    testDpTrainAndModeset();
    testMultipipeVrrAudioAnd10Bit();
    printf("navi33_dcn_display_features_test: PASS\n");
    return 0;
}
