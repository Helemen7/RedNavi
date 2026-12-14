// SPDX-License-Identifier: BSD-3-Clause
// Host test of RedNavi/hdmi_mode.h: register arithmetic and DMCUB command bytes.
#include <assert.h>
#include <stdio.h>
#include "../../RedNavi/hdmi_mode.h"

int main() {
    const rn_mode base = {148500, 1920, 88, 44, 148, 2200, 1080, 4, 5, 36, 1125, 1, 1, 0, 16, 60};
    rn_hdmi::PipeBaseline b {};
    b.mode = base;
    b.vStartup = 40; b.vUpdate = 0x00f70226; b.vReady = 328;
    b.pitch = 1919; b.blankOff0 = 0x00290100; b.blankOff1 = 0x1194; b.dstDim = 189000; b.refToPix = 176000;
    b.globalTtuCntl = 0x10001000; b.perLineDel = 5000; b.lbCtrl = 0x0a0a1f00; b.ttuQosWm = 0x02000100;

    // The baseline mode gives the firmware's own values back.
    rn_hdmi::PipeRegs r = rn_hdmi::computeRegs(b, base);
    assert(r.hTotal == 2199 && r.vTotal == 1124);
    assert(r.hBlank == 0x00c00840 && r.vBlank == 0x00290461);       // as read on the RX 7800 XT
    assert(r.pitch == b.pitch && r.lbCtrl == b.lbCtrl && r.viewport == 0x04380780);
    assert(r.blankOff0 == b.blankOff0 && r.blankOff1 == b.blankOff1 && r.dstDim == b.dstDim);
    assert(r.refToPix == b.refToPix && r.perLineDel == b.perLineDel && r.globalTtuCntl == b.globalTtuCntl && r.ttuQosWm == b.ttuQosWm);

    // Twice the pixel clock, same timing: pixel-clock and line-time values halve.
    rn_mode fast = base;
    fast.pclk_khz = 297000; fast.refresh_hz = 120;
    r = rn_hdmi::computeRegs(b, fast);
    assert(r.dstDim == b.dstDim / 2 && r.refToPix == b.refToPix / 2 && r.perLineDel == b.perLineDel / 2);

    // A smaller picture: sizes and pitch follow, a short blank lowers the start-up line.
    const rn_mode small = {74250, 1280, 110, 40, 220, 1650, 720, 5, 5, 20, 750, 1, 1, 0, 4, 60};
    r = rn_hdmi::computeRegs(b, small);
    assert(r.viewport == 0x02d00500 && r.pitch == 1279 && r.lbCtrl == 0x10101f00 && r.vStartup == 29);
    assert(r.blankOff1 == (750u - 5u + 1u) * 4u);

    assert(rn_hdmi::modeSupported(base) && rn_hdmi::modeSupported(small));
    rn_mode tooFast = base;
    tooFast.pclk_khz = 594000;
    assert(!rn_hdmi::modeSupported(tooFast));

    assert(rn_hdmi::dramStateCntl(0, 100, 200, true) == 0x30);
    assert(rn_hdmi::dramStateCntl(0x30, 300, 200, true) == 0);
    assert(rn_hdmi::dramStateCntl(0x30, 100, 200, false) == 0);

    const rn_hdmi::Link link = {1, 1, 2};
    uint8_t c[64];
    rn_hdmi::setPixelClockCmd(c, link, 148500);
    const uint8_t pix[11] = {128, 2, 0, 16, 0xc8, 0xa8, 0x16, 0x00, 21, 0x1e, 3};   // 1485000 in 100 Hz
    assert(!memcmp(c, pix, sizeof(pix)));
    rn_hdmi::transmitterCmd(c, link, true, 148500);
    const uint8_t on[16] = {128, 1, 0, 60, 1, 1, 3, 4, 0x02, 0x3a, 0, 0, 3, 2, 0, 0xf6};   // 14850 in 10 kHz
    assert(!memcmp(c, on, sizeof(on)));
    rn_hdmi::transmitterCmd(c, link, false, 0);
    assert(c[5] == 0 && c[7] == 0 && c[8] == 0 && c[14] == 0x0c);
    // The commands of a cable move at 222.75 MHz, as Linux sent them on this card but for the deep colour ratio.
    uint8_t want[64] = {128, 0, 0, 12, 3, 0x0f, 3, 4, 0x03, 0x57};
    rn_hdmi::encoderSetupCmd(c, rn_hdmi::kNavi32Hdmi[1], 222750);
    assert(!memcmp(c, want, sizeof(want)));
    const uint8_t clockOn[14] = {128, 2, 0, 16, 0x2c, 0xfd, 0x21, 0x00, 23, 0x20, 3, 0, 0, 0};
    rn_hdmi::setPixelClockCmd(c, rn_hdmi::kNavi32Hdmi[1], 222750);
    assert(!memcmp(c, clockOn, sizeof(clockOn)));
    const uint8_t clockOff[14] = {128, 2, 0, 16, 0, 0, 0, 0, 23, 0, 0x0f, 1, 0xff, 0};
    rn_hdmi::pixelClockOffCmd(c, rn_hdmi::kNavi32Hdmi[1]);
    assert(!memcmp(c, clockOff, sizeof(clockOff)));
    puts("hdmi_mode_test: ok");
}
