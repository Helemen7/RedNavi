// The rules of the live mode change of the Navi 33 (RedNavi/navi33_modeset.h): the
// registers a mode needs are computed from the ones the GOP left, the mailbox of the
// running DMCUB is found in the register window, the DDC line and the TMDS limit are
// decided, and the firmware commands have the bytes that were consumed on the card.
// Pure header, host test: `make test`.

#include "navi33_modeset.h"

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

static uint32_t word(const uint8_t *cmd, unsigned i) {
    uint32_t v;
    std::memcpy(&v, cmd + i * 4, 4);
    return v;
}

static rn_mode mkMode(uint32_t pclk, uint16_t ha, uint16_t hfp, uint16_t hs, uint16_t hb, uint16_t ht,
                      uint16_t va, uint16_t vfp, uint16_t vs, uint16_t vb, uint16_t vt,
                      uint8_t hpos, uint8_t vpos, uint8_t pref, uint8_t vic, uint16_t refresh) {
    rn_mode m {};
    m.pclk_khz = pclk;
    m.hactive = ha; m.hfp = hfp; m.hsync = hs; m.hbp = hb; m.htotal = ht;
    m.vactive = va; m.vfp = vfp; m.vsync = vs; m.vbp = vb; m.vtotal = vt;
    m.hsync_pos = hpos; m.vsync_pos = vpos;
    m.preferred = pref; m.vic = vic; m.refresh_hz = refresh;
    return m;
}

// The 1080p60 the card's pipe was lit for when the registers were captured, and the
// 1080p100 the laboratory session programmed by hand.
static const rn_mode kWire = mkMode(148500, 1920, 88, 44, 148, 2200, 1080, 4, 5, 36, 1125, 1, 1, 0, 16, 60);
static const rn_mode kHundred = mkMode(228700, 1920, 48, 32, 80, 2080, 1080, 3, 5, 11, 1099, 1, 1, 0, 0, 100);

static rn_navi33::modeset::PipeBaseline wireBaseline() {
    using rn_navi33::modeset::PipeBaseline;
    PipeBaseline b {};
    b.valid = true;
    b.mode = kWire;
    b.otgVStartup = 0x0d;
    b.otgVUpdate = 0x01400226;
    b.otgVReady = 0x012c;
    b.vtgControl = 0x84610000;
    b.hubpreqPitch = 0x077f;
    b.hubpreqBlankOff0 = 0x00290040;
    b.hubpreqBlankOff1 = 0x1136;
    b.hubpreqDstDim = 0x1e641;
    b.hubpreqDstAfterScaler = 0x00010000;
    b.hubpreqVblank1 = 0x00112233;
    b.hubpreqVblank3 = 0x00445566;
    b.hubpreqNom1 = 0x00778899;
    b.hubpreqNom5 = 0x00001111;
    b.hubpreqTtuQosWm = 0x06920000;
    b.hubpreqGlobalTtuCntl = 0xe00050aa;
    b.hubpreqTtuCntl0 = 0x08001234;
    b.hubpreqTtuCntl1 = 0x00005678;
    b.hubpreqPerLineDel = 0x00009abc;
    b.hubpreqPerLineDelPre = 0x0000def0;
    b.hubpreqRefToPix = 0x14e5e;
    b.dsclLbCtrl = 0x0000abcd;
    return b;
}

static void testComputeRegs() {
    using rn_navi33::modeset::computeModeRegs;
    const auto b = wireBaseline();

    // The mode the baseline was captured on must come back as the registers themselves.
    const auto r0 = computeModeRegs(b, b.mode);
    check(r0.otgHTotal == 0x897, "identity: OTG_H_TOTAL");
    check(r0.otgHBlankStartEnd == 0x00c00840, "identity: OTG_H_BLANK_START_END");
    check(r0.otgHSyncA == 0x002c0000, "identity: OTG_H_SYNC_A");
    check(r0.otgVTotal == 0x464, "identity: OTG_V_TOTAL");
    check(r0.otgVBlankStartEnd == 0x00290461, "identity: OTG_V_BLANK_START_END");
    check(r0.otgVUpdate == 0x01400226, "identity: OTG_V_UPDATE");
    check(r0.otgVStartup == 0x0d, "identity: OTG_V_STARTUP");
    check(r0.vtgControl == 0x84610000, "identity: VTG_CONTROL");
    check(r0.blankOffset0 == 0x00290040, "identity: HUBPREQ_BLANK_OFFSET_0");
    check(r0.blankOffset1 == 0x1136, "identity: HUBPREQ_BLANK_OFFSET_1");
    check(r0.pitchReg == 0x077f, "identity: HUBPREQ_PITCH");
    check(r0.dstDimensions == b.hubpreqDstDim, "identity: HUBPREQ_DST_DIMENSIONS");
    check(r0.refFreqToPix == b.hubpreqRefToPix, "identity: HUBPREQ_REF_FREQ_TO_PIX");
    check(r0.ttuQosWm == b.hubpreqTtuQosWm, "identity: HUBPREQ_TTU_QOS_WM");
    check(r0.globalTtuCntl == b.hubpreqGlobalTtuCntl, "identity: HUBPREQ_GLOBAL_TTU_CNTL");
    check(r0.dstAfterScaler == b.hubpreqDstAfterScaler, "identity: DST_AFTER_SCALER");
    check(r0.vblank1 == b.hubpreqVblank1 && r0.vblank3 == b.hubpreqVblank3, "identity: VBLANK_PARAMS");
    check(r0.nom1 == b.hubpreqNom1 && r0.nom5 == b.hubpreqNom5, "identity: NOM_PARAMS");
    check(r0.ttuCntl0 == b.hubpreqTtuCntl0 && r0.ttuCntl1 == b.hubpreqTtuCntl1, "identity: TTU_CNTL");
    check(r0.perLineDel == b.hubpreqPerLineDel && r0.perLineDelPre == b.hubpreqPerLineDelPre,
          "identity: PER_LINE_DEL");
    check(r0.otgVReady == b.otgVReady, "identity: OTG_V_READY");
    check(r0.viewportDim == (1920u | (1080u << 16)), "identity: viewport");

    // 1080p100 on the same baseline: exact OTG/VTG timing, DML32 BLANK_OFFSET_1 >= vactive,
    // and MIN_TTU_VBLANK scaled down to fit the 19-line vertical blank.
    const auto r1 = computeModeRegs(b, kHundred);
    check(r1.otgHTotal == 0x81f, "100 Hz: OTG_H_TOTAL");
    check(r1.otgHBlankStartEnd == 0x007007f0, "100 Hz: OTG_H_BLANK_START_END");
    check(r1.otgHSyncA == 0x00200000, "100 Hz: OTG_H_SYNC_A");
    check(r1.otgVTotal == 0x44a, "100 Hz: OTG_V_TOTAL");
    check(r1.otgVBlankStartEnd == 0x00100448, "100 Hz: OTG_V_BLANK_START_END");
    check(r1.otgVUpdate == 0x01400208, "100 Hz: OTG_V_UPDATE");
    check(r1.vtgControl == 0x84480000, "100 Hz: VTG_CONTROL");
    check(r1.blankOffset0 == 0x00100018, "100 Hz: HUBPREQ_BLANK_OFFSET_0");
    check(r1.blankOffset1 == 0x1124, "100 Hz: HUBPREQ_BLANK_OFFSET_1 (DML32)");
    check(r1.globalTtuCntl == 0xe00014e9u, "100 Hz: HUBPREQ_GLOBAL_TTU_CNTL");
    check((r1.dstAfterScaler & 0x00070000u) == 0x00010000u, "100 Hz: DST_Y_AFTER_SCALER preserved");
    check((r1.ttuCntl0 & 0xff800000u) == 0x08000000u, "100 Hz: TTU_CNTL0 upper bits preserved");
}

static void testDispclk() {
    using rn_navi33::modeset::dispclkKhz;
    check(dispclkKhz(0x341f3434u) == 330769u, "dispclk of the captured divider");
    const uint32_t d = dispclkKhz(0x2e192d2du);
    check(d + 100u >= 373913u && d <= 373913u + 100u, "dispclk of the Linux capture");
}

static rn_navi33::modeset::ActiveLink hdmiLink() {
    using rn_navi33::modeset::ActiveLink;
    using rn_navi33::modeset::LinkType;
    ActiveLink l {};
    l.valid = true;
    l.type = LinkType::Hdmi;
    l.dig = 0;
    l.phyId = 0;
    l.hpdSel = 2;
    l.digMode = 3;
    l.feMask = 1;
    l.ddcLine = 0;
    l.encoderObjId = 0x1e;
    l.pllId = 20;
    l.connectorObjId = 0x0c;
    l.maxTmdsKhz = 230000;
    return l;
}

static void testCommands() {
    using namespace rn_navi33::modeset;
    const auto link = hdmiLink();
    uint8_t cmd[64];

    buildSetPixelClockCmd(cmd, link, 148500);
    check(word(cmd, 0) == 0x10000280u, "SET_PIXEL_CLOCK header");
    check(word(cmd, 1) == 1485000u, "SET_PIXEL_CLOCK pixel clock");
    check(word(cmd, 2) == 0x00031e14u, "SET_PIXEL_CLOCK pll/encoder/mode");
    check(word(cmd, 3) == 0, "SET_PIXEL_CLOCK tail");
    for (unsigned i = 4; i < 16u; i++) check(word(cmd, i) == 0, "SET_PIXEL_CLOCK rest zero");

    buildTransmitterCmd(cmd, link, kTransmitterDisable, 0);
    check(word(cmd, 0) == 0x3c000180u, "TRANSMITTER DISABLE header");
    check(word(cmd, 1) == 0x00030000u, "TRANSMITTER DISABLE action block");
    check(word(cmd, 2) == 0, "TRANSMITTER DISABLE clock");
    check(word(cmd, 3) == 0xf60c0103u, "TRANSMITTER DISABLE connector block");
    for (unsigned i = 4; i < 16u; i++) check(word(cmd, i) == 0, "TRANSMITTER DISABLE rest zero");

    buildTransmitterCmd(cmd, link, kTransmitterEnable, 228700);
    check(word(cmd, 0) == 0x3c000180u, "TRANSMITTER ENABLE header");
    check(word(cmd, 1) == 0x04030100u, "TRANSMITTER ENABLE action block");
    check(word(cmd, 2) == 22870u, "TRANSMITTER ENABLE symbol clock");
    check(word(cmd, 3) == 0xf6000103u, "TRANSMITTER ENABLE tail block");
    for (unsigned i = 4; i < 16u; i++) check(word(cmd, i) == 0, "TRANSMITTER ENABLE rest zero");
}

static void testDecodeDig() {
    using rn_navi33::modeset::ActiveLink;
    using rn_navi33::modeset::LinkType;
    using rn_navi33::modeset::activeStreamEncoder;
    using rn_navi33::modeset::decodeActiveDig;
    using rn_navi33::modeset::linkSwitchable;

    ActiveLink l {};
    check(decodeActiveDig(0, 0x01000000u, 0x20030100u, 0x101u, &l), "DIG0 decodes");
    check(l.valid && l.type == LinkType::Hdmi, "DIG0 is HDMI");
    check(l.hpdSel == 2 && l.feMask == 1 && l.digMode == 3, "DIG0 fields");
    check(l.pllId == 20 && l.encoderObjId == 0x1e && l.connectorObjId == 0x0c, "DIG0 atom ids");

    check(!decodeActiveDig(0, 0x01000000u, 0x20030100u, 0x100u, &l), "DIG disabled is refused");
    check(activeStreamEncoder(0x20030200u, 0x101u) == 1, "find the selected stream encoder");
    check(!decodeActiveDig(0, 0x01000001u, 0x20030200u, 0x101u, &l), "a route to OTG1 is refused");
    check(!decodeActiveDig(0, 0x01000000u, 0x20030300u, 0x101u, &l), "a multiple-stream route is refused");
    check(!decodeActiveDig(0, 0xffffffffu, 0x20030100u, 0x101u, &l), "all ones is refused");
    check(!decodeActiveDig(5, 0x01000000u, 0x20030100u, 0x101u, &l), "a sixth encoder is refused");

    check(linkSwitchable(l), "HDMI is switchable");
    check(decodeActiveDig(0, 0, 0x20020100u, 1, &l) && l.type == LinkType::Dvi && linkSwitchable(l),
          "DVI is switchable");
    check(decodeActiveDig(4, 0, 0x40001000u, 1, &l) && l.type == LinkType::DisplayPort && !linkSwitchable(l),
          "DisplayPort is detected on a nonzero stream encoder");
    check(decodeActiveDig(4, 0, 0x40050100u, 1, &l) && l.type == LinkType::DisplayPort && !linkSwitchable(l),
          "DisplayPort MST is detected");
    check(decodeActiveDig(1, 0, 0x20030200u, 1, &l) && l.type == LinkType::Hdmi && !linkSwitchable(l),
          "HDMI on another stream encoder remains detection only");
    check(decodeActiveDig(0, 0, 0x20060100u, 1, &l) && l.type == LinkType::Other && l.digMode == 6 && !linkSwitchable(l),
          "an unknown DIG_MODE is classified as other");
    check(decodeActiveDig(0, 0, 0x200b0100u, 1, &l) && l.type == LinkType::Hdmi,
          "the reserved bit above DCN 3.2.1 DIG_MODE does not change transport");
}

static void testDpSst() {
    using namespace rn_navi33::modeset;
    const uint32_t controls[5] = {0x01440000u, 0x01440001u, 0x01040000u, 0x01240000u, 0xffffffffu};
    check(dpAuxEngine(controls, 4) == 1, "use the enabled AUX of the active HPD route");
    check(dpAuxEngine(controls, 2) == 3, "use a uniquely configured AUX even when disabled");
    check(dpAuxEngine(controls, 7) < 0, "ignore failed register reads in AUX routing");
    const uint32_t ambiguous[5] = {0x01040001u, 0x01040001u, 0x01140000u, 0x01140000u, 0x01240000u};
    check(dpAuxEngine(ambiguous, 0) < 0 && dpAuxEngine(ambiguous, 1) < 0, "refuse ambiguous AUX routes");
    const uint8_t trained[3] = {0x77, 0x77, 0x01};
    const uint8_t down[3] = {0x77, 0x37, 0x01};
    const uint8_t unaligned[3] = {0x77, 0x77, 0};
    check(dpLanesTrained(trained, 4) && dpLanesTrained(down, 2), "validate only the negotiated DP lanes");
    check(!dpLanesTrained(down, 4) && !dpLanesTrained(unaligned, 4) && !dpLanesTrained(trained, 3),
          "reject incomplete training, alignment loss and invalid lane counts");

    ActiveLink link {};
    check(decodeActiveDig(3, 0, 0x40000400u, 1, &link) && link.fe == 2 && dpSstRoute(link),
          "discover DP stream encoder independently of the PHY");
    link.dp = {1, 4, 0x0a, 24, 148500000, 600000000, 148500, 1920, 1080};
    check(dpDtoPhase(link.dp, 148500) == 148500000, "restore the exact boot DTO phase");
    check(dpDtoPhase(link.dp, 228700) == 228700000 && dpVideoM(0x0a, 228700) == 27755,
          "compute new DTO phase and seed the stream M/N ratio");
    check(modeSupportedOnLink(link, kHundred, 8294400, 300000), "1080p100 fits the trained HBR x4 link");
    {   // The 165 and 180 Hz detailed timings of a 1080p DisplayPort monitor, on the HBR2 x4 link it trains.
        const rn_mode k165 = mkMode(371730, 1920, 48, 32, 26, 2026, 1080, 3, 5, 24, 1112, 1, 0, 0, 0, 165);
        const rn_mode k180 = mkMode(404320, 1920, 48, 32, 20, 2020, 1080, 3, 5, 24, 1112, 1, 0, 0, 0, 180);
        const rn_mode k1440p180 = mkMode(808000, 2560, 48, 32, 80, 2720, 1440, 3, 5, 202, 1650, 1, 0, 0, 0, 180);
        const uint32_t normal = dispclkCeilingKhz(352000, false), fast = dispclkCeilingKhz(352000, true);
        ActiveLink hbr2 = link;
        hbr2.dp.rate = 0x14;
        check(!modeSupportedOnLink(hbr2, k165, 8294400, normal) && !modeSupportedOnLink(hbr2, k180, 8294400, normal),
              "165 and 180 Hz stay hidden by default");
        check(modeSupportedOnLink(hbr2, k165, 8294400, fast) && modeSupportedOnLink(hbr2, k180, 8294400, fast),
              "rednavi_dp_modes offers 165 and 180 Hz");
        check(!modeSupportedOnLink(hbr2, k1440p180, 0, fast), "808 MHz stays above the raised limit");
        check(!modeSupportedOnLink(link, k180, 8294400, fast), "HBR x4 does not carry 1080p180");
        check(dispclkCeilingKhz(500000, false) == 500000 && dispclkCeilingKhz(500000, true) == 500000,
              "a pipe that already runs faster keeps its clock");
    }
    link.dp.rate = 0x06;
    check(!modeSupportedOnLink(link, kHundred, 8294400, 300000), "1080p100 exceeds the trained RBR x4 link");
    check(modeSupportedOnLink(link, kWire, 8294400, 300000), "1080p60 fits RBR x4");
    auto otherSize = kWire;
    otherSize.hactive -= 16;
    otherSize.hfp += 16;
    check(!modeSupportedOnLink(link, otherSize, 8294400, 300000), "DP refresh switching keeps the boot resolution");
    link.digMode = 5;
    check(!modeSupportedOnLink(link, kWire, 8294400, 300000), "DP MST stays outside the SST path");

    uint32_t msa[4];
    auto negative = kHundred;
    negative.vsync_pos = 0;
    dpMsaTiming(negative, msa);
    check(msa[0] == 0x0820044bu && msa[1] == 0x00700010u && msa[2] == 0x00208005u && msa[3] == 0x07800438u,
          "MSA encodes totals, sync-relative starts, polarity and active size");
    auto measured = negative;
    measured.pclk_khz -= 4;
    check(sameDpTiming(measured, negative), "DP verification tolerates clock measurement error");
    measured.hfp++;
    measured.hbp--;
    check(!sameDpTiming(measured, negative), "matching totals do not hide a wrongly programmed DP sync start");
}

static rn_navi33::modeset::DmubRegs inboxGood() {
    using rn_navi33::modeset::DmubRegs;
    DmubRegs d {};
    d.cntl = 0x10000;          // DMCUB_ENABLE
    d.scratch0 = 2;            // mailbox ready
    d.inboxBase = 0x80000000;  // region 4
    d.inboxSize = 0x2000;
    d.inboxWptr = 0x580;
    d.inboxRptr = 0x580;
    d.region4OffLo = 0xfec00000;
    d.region4OffHi = 0x81;     // MC address 0x81fec00000
    d.region4Top = 0x80001fff; // enabled, covers the ring
    d.cw4Base = 0x04000000;
    d.cw4Top = 0x8400ffff;
    d.cw4OffLo = 0;
    d.cw4OffHi = 0x80;
    return d;
}

static void testResolveInbox() {
    using rn_navi33::modeset::DmubAttach;
    using rn_navi33::modeset::resolveInbox;
    const uint64_t vramMc = 0x8000000000ull, vramBytes = 8ull << 30;
    uint64_t off = 0;

    auto d = inboxGood();
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::Ok, "inbox resolves");
    check(off == 0x1fec00000ull, "inbox offset");

    d = inboxGood(); d.cntl = 0xffffffffu;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::Dead, "dead registers");
    d = inboxGood(); d.cntl = 0;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::NotEnabled, "firmware not enabled");
    d = inboxGood(); d.scratch0 = 0;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::NotReady, "mailbox not ready");
    d = inboxGood(); d.inboxSize = 0x2001;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::BadRing, "odd ring size");
    d = inboxGood(); d.inboxWptr = 0x5c0;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::Busy, "a command in flight");
    d = inboxGood(); d.region4Top = 0x1fff;   // the window bit is clear
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::NoWindow, "window not enabled");
    d = inboxGood(); d.region4OffHi = 0; d.region4OffLo = 0x1000;   // MC 0x1000, below the VRAM base
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::OutOfVram, "window below VRAM");

    // The same ring seen through the CW4 window of region 3: base 0x64001000 inside
    // cw4 0x04000000..0x0400ffff, MC offset 0x8000000000, so VRAM offset 0x1000.
    d = inboxGood();
    d.inboxBase = 0x64001000;
    check(resolveInbox(d, vramMc, vramBytes, &off) == DmubAttach::Ok, "cw4 inbox resolves");
    check(off == 0x1000ull, "cw4 inbox offset");
}

static void testModeSupport() {
    using rn_navi33::modeset::LinkType;
    using rn_navi33::modeset::modeSupportedOnLink;
    using rn_navi33::modeset::tmdsLimitKhz;

    auto link = hdmiLink();
    link.maxTmdsKhz = 230000;
    check(modeSupportedOnLink(link, kHundred, 0, 0), "230 MHz HDMI takes 228.7 MHz");
    auto m297 = kHundred; m297.pclk_khz = 297000;
    check(!modeSupportedOnLink(link, m297, 0, 0), "297 MHz is over the monitor's limit");

    auto dp = link;
    dp.type = LinkType::DisplayPort;
    dp.digMode = 0;
    check(!modeSupportedOnLink(dp, kHundred, 0, 0), "DisplayPort is refused");

    auto wide = link;
    wide.maxTmdsKhz = 340000;
    auto m326 = kHundred; m326.pclk_khz = 326000;
    auto m320 = kHundred; m320.pclk_khz = 320000;
    check(!modeSupportedOnLink(wide, m326, 0, 330769), "326 MHz does not fit the DISPCLK");
    check(modeSupportedOnLink(wide, m320, 0, 330769), "320 MHz fits the DISPCLK");

    // 1920x1080 takes pitchPixels(1920)*4*1080 = 8294400 bytes, already a page multiple.
    check(!modeSupportedOnLink(wide, kHundred, 8294399, 0), "surface over the slot");
    check(modeSupportedOnLink(wide, kHundred, 8294400, 0), "surface at the slot");

    check(tmdsLimitKhz(LinkType::Hdmi, 0) == 165000u, "HDMI without a data block: single link");
    check(tmdsLimitKhz(LinkType::Hdmi, 600) == 340000u, "HDMI 600 MHz without SCDC stays capped at 340 MHz");
    check(tmdsLimitKhz(LinkType::Hdmi, 600, true) == 600000u, "HDMI 600 MHz with SCDC reaches 600 MHz");
    check(tmdsLimitKhz(LinkType::Dvi, 300, true) == 165000u, "DVI stays single link even with scdc flag");
}

static void testHdmiScdcAndFrl() {
    using namespace rn_navi33::modeset;
    auto link = hdmiLink();
    link.hdmiScdcPresent = true;
    link.hdmiScdcAllowed = true;
    link.hdmiLte340Scramble = false;
    link.maxTmdsKhz = 600000u;

    const rn_mode m4k60 = mkMode(594000, 3840, 176, 88, 296, 4400, 2160, 8, 10, 72, 2250, 1, 1, 1, 97, 60);
    const rn_mode m4k120 = mkMode(1188000, 3840, 176, 88, 296, 4400, 2160, 8, 10, 72, 2250, 1, 1, 0, 118, 120);

    // HDMI 2.0 (>340 MHz) TMDS SCDC scrambling & 1/40 clock ratio.
    check(modeSupportedOnLink(link, m4k60, 0, 0), "HDMI 2.0 with SCDC admits 4K60 594 MHz");
    check(!modeSupportedOnLink(link, m4k120, 0, 0), "4K120 1188 MHz rejected without FRL");
    check(hdmiNeedsHighTmdsClockRatio(link, 594000u), "594 MHz needs 1/40 clock ratio");
    check(hdmiNeedsScrambling(link, 594000u), "594 MHz needs scrambling");
    check(!hdmiNeedsScrambling(link, 228700u), "228.7 MHz unscrambled when LTE_340Mcsc_scramble=0");
    check(scdcTmdsConfigByte(link, 594000u) == 0x03u, "SCDC TMDS_Config for >340 MHz is 0x03");
    check(scdcTmdsConfigByte(link, 148500u) == 0x00u, "SCDC TMDS_Config for 148.5 MHz is 0x00");
    link.hdmiScdcAllowed = false;
    check(tmdsModeFitsLink(link, 340000u) && !tmdsModeFitsLink(link, 340001u),
          "fallback with SCDC disabled never drives high-clock TMDS");
    link.hdmiScdcAllowed = true;
    link.hdmiLte340Scramble = true;
    check(scdcTmdsConfigByte(link, 148500u) == 0x01u, "SCDC TMDS_Config with LTE_340Mcsc_scramble is 0x01");

    // DIGn_HDMI_CONTROL computation: only toggle scramble + clock ratio bits.
    check(computeHdmiControlReg(0x00010011u, true, true) == 0x00010017u,
          "HDMI_CONTROL >340 MHz sets scramble + clock ratio while preserving GOP bits");
    check(computeHdmiControlReg(0x0001001fu, false, false) == 0x00010019u,
          "HDMI_CONTROL <=340 MHz clears scramble & clock ratio while preserving upper bits");
    check(computeHdmiControlReg(0x00010011u, false, false) == 0x00010011u,
          "HDMI_CONTROL <=340 MHz leaves GOP value unchanged when scramble bits are already clear");
    check(computeHdmiControlReg(0x00010011u, true, false) == 0x00010013u,
          "HDMI_CONTROL LTE_340Mcsc sets scramble without 1/40 clock ratio");

    // HDMI 2.1 FRL opt-in selection, command building, LTP evaluation, and borrow params.
    link.hdmiFrlAllowed = true;
    link.hdmiMaxFrlRate = 5u; // 4x10G (40 Gbps -> up to 1400 MHz uncompressed 8-bpc)
    check(modeSupportedOnLink(link, m4k120, 0, 0), "4K120 admitted with FRL 4x10G");
    check(selectFrlRateForMode(link, m4k60) == 0u, "4K60 stays on TMDS when TMDS fits");
    check(selectFrlRateForMode(link, m4k120) == 5u, "4K120 picks FRL rate 5 (4x10G)");
    link.hdmiForceFrlRate = 3u;
    check(selectFrlRateForMode(link, m4k60) == 3u, "forced FRL rate 3 applies to 4K60");
    check(!modeSupportedOnLink(link, m4k120, 0, 0), "FRL-only 4K120 is hidden when the forced rate is too low");
    link.hdmiForceFrlRate = 0u;

    uint8_t cmd[64];
    buildFrlTransmitterCmd(cmd, link, kTransmitterEnable, 5u);
    check(word(cmd, 0) == 0x3c000180u, "FRL TRANSMITTER ENABLE header");
    check(cmd[4 + 2] == kDigModeHdmiFrl && cmd[4 + 3] == 4u, "FRL digmode=4, 4 lanes");
    check(word(cmd, 2) == 55555u, "FRL 10G symclk_10khz is 55555");
    check(cmd[4 + 11] == 0u, "FRL HPO_instance is 0");

    // LTP request evaluation & register packing.
    const auto pass = frlEvalLtpRequest(0x00u, 0x00u, 4u);
    check(pass.action == FrlLtAction::Pass, "LTP all zero -> Pass");
    const auto pass3 = frlEvalLtpRequest(0x00u, 0xf0u, 3u);
    check(pass3.action == FrlLtAction::Pass, "3-lane FRL ignores lane 3");
    const auto lower = frlEvalLtpRequest(0x55u, 0xf5u, 4u);
    check(lower.action == FrlLtAction::LowerRate, "LTP 0xF requests lower rate");
    const auto ffe = frlEvalLtpRequest(0x5eu, 0x55u, 4u);
    check(ffe.action == FrlLtAction::NextFfe, "LTP 0xE requests next FFE");
    const auto wait = frlEvalLtpRequest(0x35u, 0x55u, 4u, false);
    check(wait.action == FrlLtAction::Wait, "LTP 0x3 waits when timeout enabled");
    const auto pats = frlEvalLtpRequest(0x65u, 0x87u, 4u);
    check(pats.action == FrlLtAction::SetPatterns &&
          pats.hwPattern[0] == 4u && pats.hwPattern[1] == 5u &&
          pats.hwPattern[2] == 6u && pats.hwPattern[3] == 7u,
          "LTP 5,6,7,8 maps to HW patterns 4,5,6,7");
    check(packFrlEncConfig(4u, true, pats.hwPattern) == 0x76540003u, "HDMI_FRL_ENC_CONFIG packing");

    const auto bp = computeFrlBorrowParams(m4k120, 5u);
    check(bp.hActive == 3840u && bp.hBlank == 560u, "FRL borrow active/blank geometry");
}

static void testScdcTransactions() {
    using namespace rn_navi33::modeset::scdc;

    const auto checkStart = [](const uint8_t *samples, unsigned polls, bool ack, bool expected,
                               unsigned expectedReads, unsigned expectedWrites) {
        unsigned reads = 0, writes = 0, delays = 0;
        const auto read = [&](uint8_t reg, uint8_t *value) {
            check(reg == kUpdate0, "FRL start polls UPDATE_0");
            *value = samples[reads++];
            return *value != 0xffu;
        };
        const auto write = [&](uint8_t reg, uint8_t value) {
            check(reg == kUpdate0 && value == kUpdate0FrlStart, "acknowledge only FRL_START");
            writes++;
            return ack;
        };
        check(waitForFrlStart(polls, read, write, [&] { delays++; }) == expected, "FRL start result");
        check(delays == reads && reads == expectedReads && writes == expectedWrites, "bounded FRL start polling");
    };
    const uint8_t start[] = {0xff, 0, kUpdate0FrlStart};
    checkStart(start, 3, true, true, 3, 1);
    checkStart(start, 3, false, false, 3, 1);
    const uint8_t timeout[] = {0, 0xff, 0};
    checkStart(timeout, 3, true, false, 3, 0);
    const uint8_t retrain[] = {kUpdate0FltUpdate, kUpdate0FrlStart};
    checkStart(retrain, 2, true, false, 1, 0);
    const uint8_t both[] = {kUpdate0FltUpdate | kUpdate0FrlStart};
    checkStart(both, 1, true, false, 1, 0);

    const auto readUnavailable = [](uint8_t, uint8_t *) { return false; };
    unsigned writes = 0;
    const auto writeTmds = [&](uint8_t reg, uint8_t value) {
        check(reg == (writes == 0 ? kConfig1 : kTmdsConfig), "clear FRL before configuring TMDS");
        check(value == (writes == 0 ? 0u : kTmdsScramblingEn | kTmdsClockRatio40), "SCDC write payload");
        writes++;
        return true;
    };
    const uint8_t highClock = kTmdsScramblingEn | kTmdsClockRatio40;
    check(configureTmds(highClock, true, readUnavailable, writeTmds) && writes == 2,
          "a known FRL link is cleared even if SCDC reads fail");
    const auto nackFrl = [](uint8_t reg, uint8_t value) {
        check(reg == kConfig1 && value == 0, "a failed FRL clear stops TMDS configuration");
        return false;
    };
    check(!configureTmds(highClock, true, readUnavailable, nackFrl), "FRL clear failure propagates");
    const auto nackTmds = [&](uint8_t reg, uint8_t value) {
        check(reg == kTmdsConfig && value == highClock, "high-clock TMDS config must reach the sink");
        return false;
    };
    check(!configureTmds(highClock, false, readUnavailable, nackTmds), "TMDS config failure propagates");
}

static void testHpdStateMachine() {
    using namespace rn_navi33::modeset;
    check(hpdSenseConnected(0x12u), "HPD sense + delayed reads connected");
    check(hpdSenseConnected(0x02u), "HPD sense bit alone reads connected");
    check(!hpdSenseConnected(0x00u), "HPD zero reads disconnected");
    check(!hpdSenseConnected(0xffffffffu), "dead BAR read is not connected");

    HpdPortState st {};
    check(hpdPollSample(st, true, 2u) == HpdEvent::None && st.initialized && st.stableConnected,
          "initial connected sample seeds state without event");
    // Single transient glitch does not fire unplug.
    check(hpdPollSample(st, false, 2u) == HpdEvent::None, "1st low sample debounces");
    check(hpdPollSample(st, true, 2u) == HpdEvent::None && st.stableConnected, "glitch back high clears debounce");
    // Two consecutive low samples fire Unplugged.
    check(hpdPollSample(st, false, 2u) == HpdEvent::None, "1st real unplug sample");
    check(hpdPollSample(st, false, 2u) == HpdEvent::Unplugged && !st.stableConnected && st.unplugCount == 1u,
          "2nd low sample fires Unplugged");
    check(hpdPollSample(st, false, 2u) == HpdEvent::None, "steady low fires no duplicate event");
    // Two consecutive high samples fire Plugged.
    check(hpdPollSample(st, true, 2u) == HpdEvent::None, "1st plug sample");
    check(hpdPollSample(st, true, 2u) == HpdEvent::Plugged && st.stableConnected && st.plugCount == 1u,
          "2nd high sample fires Plugged");
}

static void testDdc() {
    using rn_navi33::modeset::i2cTransaction;
    using rn_navi33::modeset::pickDdcLine;

    uint32_t speed[5] = {0, 0, 0x03e80002u, 0, 0};
    check(pickDdcLine(2u << 8, speed) == 2, "the selected line with a prescale wins");
    uint32_t two[5] = {0, 0x03e80002u, 0, 0x03e80002u, 0};
    check(pickDdcLine(0, two) == 0xff, "two candidates with a dead select is ambiguous");
    uint32_t one[5] = {0, 0, 0, 0x03e80002u, 0};
    check(pickDdcLine(0, one) == 3, "the only line with a prescale wins");

    check(i2cTransaction(false, false, 1) == ((1u << 8) | (1u << 12) | (1u << 16)), "write transaction");
    check(i2cTransaction(true, true, 128) == (1u | (1u << 8) | (1u << 12) | (1u << 13) | (128u << 16)),
          "read transaction");
}

static void testSameTiming() {
    using rn_navi33::modeset::sameTiming;
    auto measured = kWire;
    measured.pclk_khz = 148496;
    check(sameTiming(measured, kWire), "148.496 MHz is the wire mode");
    measured.pclk_khz = 150000;
    check(!sameTiming(measured, kWire), "150 MHz is not");
    measured = kWire;
    measured.htotal = 2201;
    check(!sameTiming(measured, kWire), "another total is not");
}

static void testDramStateCntl() {
    using rn_navi33::modeset::computeDramStateCntl;
    // 60 Hz baseline: MIN_TTU_VBLANK (0x50aa = 20650) >= UCLK WM (20200) -> no override.
    check(computeDramStateCntl(0x00001002u, 0xe00050aau, 20200u, true) == 0x00001002u,
          "60 Hz: keeps ALLOW_PSTATE override clear");
    // Switching back from 100 Hz to 60 Hz clears any prior override while preserving SR/max-cap bits.
    check(computeDramStateCntl(0x00001032u, 0xe00050aau, 20200u, true) == 0x00001002u,
          "restore to 60 Hz: clears prior ALLOW_PSTATE override");
    // 100 Hz: MIN_TTU_VBLANK (0x14e9 = 5353) < UCLK WM (20200) with pinned UCLK -> forces ALLOW_PSTATE.
    check(computeDramStateCntl(0x00001002u, 0xe00014e9u, 20200u, true) == 0x00001032u,
          "100 Hz with pinned UCLK: forces ALLOW_PSTATE high");
    // Without pinned UCLK, never force ALLOW_PSTATE high.
    check(computeDramStateCntl(0x00001002u, 0xe00014e9u, 20200u, false) == 0x00001002u,
          "100 Hz without pinned UCLK: keeps override clear");
    check(computeDramStateCntl(0x00001032u, 0xe00014e9u, 20200u, false) == 0x00001002u,
          "unlocked UCLK clears stale override");
    // Absent/invalid watermark or dead BAR read stays safe.
    check(computeDramStateCntl(0x00001032u, 0xe00014e9u, 0u, true) == 0x00001002u,
          "zero UCLK watermark clears override");
    check(computeDramStateCntl(0x00001032u, 0xe00014e9u, 0xffffffffu, true) == 0x00001002u,
          "invalid UCLK watermark clears override");
    check(computeDramStateCntl(0xffffffffu, 0xe00014e9u, 20200u, true) == 0xffffffffu,
          "dead register value preserved");
}

int main() {
    testComputeRegs();
    testDispclk();
    testCommands();
    testDecodeDig();
    testDpSst();
    testResolveInbox();
    testModeSupport();
    testHdmiScdcAndFrl();
    testScdcTransactions();
    testHpdStateMachine();
    testDdc();
    testSameTiming();
    testDramStateCntl();
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("navi33_modeset_test: ok\n");
    return 0;
}
