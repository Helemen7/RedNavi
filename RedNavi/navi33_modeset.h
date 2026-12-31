// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The mode change of the Navi 33 (DCN 3.2.1), the pure part: which output is lit, where the mailbox of the
// display firmware is, which modes the link carries, what the registers of the pipe have to hold for a mode,
// and the bytes of the firmware commands. No kernel headers; the probe and tests/host/navi33_modeset_test.cpp
// share it.
//
// The pipe of this card is lit by the firmware of the machine (GOP), not by this driver, and the display
// firmware (DMCUB) that the GOP started keeps running. A mode change therefore starts from the registers as
// the GOP left them (PipeBaseline) and asks the running DMCUB for the two things only it can do: the PHY PLL
// (SET_PIXEL_CLOCK) and the transmitter (DIG1_TRANSMITTER_CONTROL).
//
// What was measured on the RX 7600 over HDMI, through the laboratory switch (2026-11-22):
//  - inbox1 of the boot DMCUB is in region 4 (DMCUB address 0x80000000), 0x2000 bytes, not in CW4;
//    SCRATCH0 reads 2; the firmware consumes commands written there.
//  - SET_PIXEL_CLOCK (v1.7, 16 bytes, miscinfo 0) moves the pixel clock; with the transmitter left on the
//    picture is lost, so the order is transmitter off, clock, DIG FIFO reset, transmitter on.
//  - DIG1_TRANSMITTER_CONTROL is the 60-byte v1.7 layout; DISABLE and ENABLE were consumed and every DIG and
//    DCCG register came back.
//  - Changing the OTG timing alone on the running pipe (1080p60 to 1080p100) left the OPTC underflowing and
//    the screen black. Blanking the plane, stopping the OTG and rescaling HUBP delivery made a
//    1080p75 to 1080p100 and back round trip work on the RX 7600 on 2026-11-29.
//  - Reading DC_I2C_DATA with the I2C engine not owned took the card off the bus. The EDID read of the probe
//    owns the engine first and reads the data register only after a transaction that finished. This read
//    obtained two EDID blocks from the VA27EHF in the 2026-11-29 HDMI test.
// For DisplayPort SST the trained link stays on. The stream encoder and the OTG
// pixel clock are retimed together for another EDID mode of the same resolution.
//
// Register offsets and bit fields are those of Linux dcn_3_2_1_offset.h and dcn_3_2_1_sh_mask.h, the command
// layouts those of dmub_cmd.h and atomfirmware.h (MIT).
#ifndef REDNAVI_NAVI33_MODESET_H
#define REDNAVI_NAVI33_MODESET_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "edid.h"

namespace rn_navi33 {
namespace modeset {

// TMDS limits. Above 340 MHz HDMI 2.0 requires SCDC scrambling and the 1/40 TMDS
// bit clock ratio (up to 600 MHz). Monitors without SCDC in their HF-VSDB stay
// capped at 340 MHz; monitors without an HDMI block and DVI stay at 165 MHz.
constexpr uint32_t kTmdsNoScrambleMaxKhz = 340000u;
constexpr uint32_t kTmdsScrambleMaxKhz = 600000u;
constexpr uint32_t kTmdsDefaultMaxKhz = 165000u;
constexpr uint32_t kMinModeWidth = 640u;
constexpr uint32_t kMinModeHeight = 480u;
constexpr uint32_t kMaxModeWidth = 4096u;
constexpr uint32_t kMaxModeHeight = 2160u;
// The VCO behind DENTIST_DISPCLK_CNTL in kHz: 4.3 GHz as in dc/clk_mgr and RedNavi/mode_regs.cpp, which agrees
// with the one Linux capture of this card (divider code 0x2e, 373.9 MHz). The probe never writes the divider:
// a mode whose pixel clock the DISPCLK of the GOP cannot carry is left out of the list.
constexpr uint64_t kDentistVcoKhz = 4300000ull;

// Dword offsets inside the DMU segments.
namespace reg {
// Segment 1 (DCCG)
constexpr uint32_t kDentistDispclkCntl = 0x0064u;
constexpr uint32_t kDtbClkPCntl = 0x0068u;
constexpr uint32_t kOtgPixelRateDiv = 0x006fu;
constexpr uint32_t kOtg0PixelRateCntl = 0x0080u;
constexpr uint32_t kDpDto0Phase = 0x0081u;
constexpr uint32_t kDpDto0Modulo = 0x0082u;
constexpr uint32_t kSymClkEnable[5] = {0x00a0u, 0x00a1u, 0x00a2u, 0x00a3u, 0x00a4u};

// Segment 2: DCCG HPO/HDMI clocks
constexpr uint32_t kDtbClkDto0Phase = 0x0018u;
constexpr uint32_t kDtbClkDto0Modulo = 0x001fu;
constexpr uint32_t kHdmiCharClk0Cntl = 0x004au;
constexpr uint32_t kPhySymClkCntlBase = 0x0052u;     // + phyId (0..4)
constexpr uint32_t kHdmiStreamClkCntl = 0x0059u;

// Segment 2: DMCUB
constexpr uint32_t kDmubRegion4OffLo = 0x0196u;
constexpr uint32_t kDmubRegion4OffHi = 0x0197u;
constexpr uint32_t kDmubRegion4Top = 0x01a1u;
constexpr uint32_t kDmubCw4Base = 0x01a9u;
constexpr uint32_t kDmubCw4Top = 0x01b1u;
constexpr uint32_t kDmubCw4OffLo = 0x01bdu;
constexpr uint32_t kDmubCw4OffHi = 0x01beu;
constexpr uint32_t kDmubInbox1Base = 0x01d4u;
constexpr uint32_t kDmubInbox1Size = 0x01d5u;
constexpr uint32_t kDmubInbox1Wptr = 0x01d6u;
constexpr uint32_t kDmubInbox1Rptr = 0x01d7u;
constexpr uint32_t kDmubScratch0 = 0x01e3u;
constexpr uint32_t kDmubCntl = 0x01f6u;

// Segment 2: DCHUBBUB / pipe 0
constexpr uint32_t kDchubbubArbDramStateCntl = 0x04fcu;
constexpr uint32_t kDchubbubArbUclkPstateWmA = 0x0503u;
constexpr uint32_t kVtg0Control = 0x052eu;
constexpr uint32_t kHubpPriViewportDim = 0x05eau;
constexpr uint32_t kHubpSecViewportDim = 0x05eeu;
constexpr uint32_t kHubp0Cntl = 0x05f3u;
constexpr uint32_t kHubpreqPitch = 0x0607u;
constexpr uint32_t kHubpreqSurfaceLow = 0x060au;
constexpr uint32_t kHubpreqSurfaceHigh = 0x060bu;
constexpr uint32_t kHubpreqFlipControl = 0x061bu;
constexpr uint32_t kHubpreqTtuQosWm = 0x0629u;
constexpr uint32_t kHubpreqGlobalTtuCntl = 0x062au;
constexpr uint32_t kHubpreqTtuCntl0 = 0x062bu;
constexpr uint32_t kHubpreqTtuCntl1 = 0x062cu;
constexpr uint32_t kHubpreqBlankOffset0 = 0x0643u;
constexpr uint32_t kHubpreqBlankOffset1 = 0x0644u;
constexpr uint32_t kHubpreqDstDimensions = 0x0645u;
constexpr uint32_t kHubpreqDstAfterScaler = 0x0646u;
constexpr uint32_t kHubpreqVblankParams1 = 0x064au;
constexpr uint32_t kHubpreqVblankParams3 = 0x064cu;
constexpr uint32_t kHubpreqNomParams1 = 0x0652u;
constexpr uint32_t kHubpreqNomParams5 = 0x0656u;
constexpr uint32_t kHubpreqPerLineDelPre = 0x0659u;
constexpr uint32_t kHubpreqPerLineDel = 0x065au;
constexpr uint32_t kHubpreqRefFreqToPix = 0x065cu;
constexpr uint32_t kDsclRecoutSize = 0x0d12u;
constexpr uint32_t kDsclMpcSize = 0x0d13u;
constexpr uint32_t kDsclLbMemoryCtrl = 0x0d15u;
constexpr uint32_t kOptcInputGlobalControl = 0x1acau;
constexpr uint32_t kOtg0HTotal = 0x1b2au;
constexpr uint32_t kOtg0HBlankStartEnd = 0x1b2bu;
constexpr uint32_t kOtg0HSyncA = 0x1b2cu;
constexpr uint32_t kOtg0HSyncACntl = 0x1b2du;
constexpr uint32_t kOtg0VTotal = 0x1b2fu;
constexpr uint32_t kOtg0VBlankStartEnd = 0x1b36u;
constexpr uint32_t kOtg0VSyncA = 0x1b37u;
constexpr uint32_t kOtg0VSyncACntl = 0x1b38u;
constexpr uint32_t kOtg0Control = 0x1b41u;
constexpr uint32_t kOtg0FrameCount = 0x1b4cu;
constexpr uint32_t kOtg0ClockControl = 0x1b85u;
constexpr uint32_t kOtg0VStartup = 0x1b86u;
constexpr uint32_t kOtg0VUpdate = 0x1b87u;
constexpr uint32_t kOtg0VReady = 0x1b88u;

// Segment 2: the I2C engine of the display engine. kDcI2cData is the register whose read took the card off
// the bus (2026-11-22): it is touched only between acquire and release of the engine.
constexpr uint32_t kDcI2cControl = 0x1e98u;
constexpr uint32_t kDcI2cArbitration = 0x1e99u;
constexpr uint32_t kDcI2cSwStatus = 0x1e9bu;
constexpr uint32_t kDcI2cDdcSpeedBase = 0x1ea2u;      // + line * 2
constexpr uint32_t kDcI2cDdcSetupBase = 0x1ea3u;      // + line * 2
constexpr uint32_t kDcI2cTransactionBase = 0x1eaeu;   // + index (0..3)
constexpr uint32_t kDcI2cData = 0x1eb2u;
constexpr uint32_t kDioMemPwrStatus = 0x1eddu;
constexpr uint32_t kDioMemPwrCtrl = 0x1edeu;

// Segment 2: HPD (stride 8 dwords: HPD0 0x1f14 .. HPD4 0x1f34)
constexpr uint32_t kHpd0IntStatus = 0x1f14u;
constexpr uint32_t kHpd0IntControl = 0x1f15u;
constexpr uint32_t kHpd0Control = 0x1f16u;
constexpr uint32_t kHpdStride = 0x0008u;
constexpr uint32_t kDcGpioHpdY = 0x28f7u;

// Segment 2: FMT (OPP) bit-depth / dithering (dcn_3_2_1_offset.h)
constexpr uint32_t kFmtBitDepthControl[4] = {0x1841u, 0x189bu, 0x18f5u, 0x194fu};

// Segment 2: DIG. The stream encoder (front end) in use is DIG0; the link encoder (back end) is DIG0 + n * stride.
constexpr uint32_t kDigStride = 0x0100u;
constexpr uint32_t kDig0FeCntl = 0x208bu;
constexpr uint32_t kDig0ClockPattern = 0x208eu;
constexpr uint32_t kDig0FifoCtrl0 = 0x2091u;
constexpr uint32_t kDig0HdmiControl = 0x2094u;
constexpr uint32_t kDig0HdmiVbiPacketControl = 0x2098u;
constexpr uint32_t kDig0HdmiGc = 0x209eu;
constexpr uint32_t kDig0BeCntl = 0x20b1u;
constexpr uint32_t kDig0BeEnCntl = 0x20b2u;
constexpr uint32_t kDig0TmdsCntl = 0x20d8u;
constexpr uint32_t kDp0LinkCntl = 0x2108u;
constexpr uint32_t kDp0PixelFormat = 0x2109u;
constexpr uint32_t kDp0MsaColorimetry = 0x210au;
constexpr uint32_t kDp0Config = 0x210bu;
constexpr uint32_t kDp0StreamCntl = 0x210cu;
constexpr uint32_t kDp0SteerFifo = 0x210du;
constexpr uint32_t kDp0MsaMisc = 0x210eu;
constexpr uint32_t kDp0VidTiming = 0x2110u;
constexpr uint32_t kDp0VidN = 0x2111u;
constexpr uint32_t kDp0VidM = 0x2112u;
constexpr uint32_t kDp0MsaTiming = 0x214cu; // four consecutive registers
constexpr uint32_t kDp0DscCntl = 0x2152u;
constexpr uint32_t kAux0Control = 0x1f50u;
constexpr uint32_t kAuxStride = 0x1cu;

// Segment 3: HPO HDMI FRL stream & link encoder (dcn_3_2_1_offset.h, unverified on hardware).
constexpr uint32_t kHdmiStreamEncClockControl = 0x08d3u;
constexpr uint32_t kHdmiStreamEncInputMuxControl = 0x08d5u;
constexpr uint32_t kHdmiStreamEncFifoCtrl0 = 0x08d6u;
constexpr uint32_t kHdmiStreamEncFifoCtrl2 = 0x08d8u;
constexpr uint32_t kHdmiTbEncControl = 0x08dfu;
constexpr uint32_t kHdmiTbEncPixelFormat = 0x08e0u;
constexpr uint32_t kHdmiTbEncPacketControl = 0x08e1u;
constexpr uint32_t kHdmiTbEncVbiPacketCtrl1 = 0x08e3u;
constexpr uint32_t kHdmiTbEncGcControl = 0x08e5u;
constexpr uint32_t kHdmiTbEncDbControl = 0x08f1u;
constexpr uint32_t kHdmiTbEncHActiveBlank = 0x0900u;
constexpr uint32_t kHdmiTbEncHcActiveBlank = 0x0901u;
constexpr uint32_t kHdmiTbEncMode = 0x0908u;
constexpr uint32_t kHdmiLinkEncControl = 0x095bu;
constexpr uint32_t kHdmiLinkEncClkCtrl = 0x095cu;
constexpr uint32_t kHdmiFrlEncConfig = 0x0965u;
constexpr uint32_t kHdmiFrlEncConfig2 = 0x0966u;
constexpr uint32_t kHdmiFrlEncMemCtrl = 0x0968u;
} // namespace reg

// Bit fields the sequences use.
namespace bit {
// DCHUBBUB_ARB_DRAM_STATE_CNTL (dcn_3_2_1_sh_mask.h)
constexpr uint32_t kDchubbubAllowPstateForceVal = 1u << 4;
constexpr uint32_t kDchubbubAllowPstateForceEn = 1u << 5;
// HUBPREQ0_DCN_GLOBAL_TTU_CNTL
constexpr uint32_t kHubpreqMinTtuVblankMask = 0x00ffffffu;
// DCHUBP_CNTL: the bits that are configuration (the rest is status or write-one-to-act), blank and TTU disable.
constexpr uint32_t kHubpConfigMask = 0x0b00f7f1u;
constexpr uint32_t kHubpBlankEn = 1u << 0;
constexpr uint32_t kHubpNoOutstandingReq = 1u << 1;
constexpr uint32_t kHubpInBlank = 1u << 3;
constexpr uint32_t kHubpTtuDisable = 1u << 12;
constexpr uint32_t kHubpUnderflowStatus = 7u << 28;
constexpr uint32_t kHubpUnderflowClear = 1u << 31;
// OTG_CONTROL
constexpr uint32_t kOtgConfigMask = 0x00307300u;
constexpr uint32_t kOtgMasterEn = 1u << 0;
constexpr uint32_t kOtgDisablePointMask = 3u << 8;
constexpr uint32_t kOtgDisablePointVblank = 3u << 8;
constexpr uint32_t kOtgCurrentMasterEnState = 1u << 16;
constexpr uint32_t kOtgOutMuxMask = 3u << 20;
constexpr uint32_t kOtgOutMuxDio = 0u << 20;
constexpr uint32_t kOtgOutMuxHpoFrl = 1u << 20;
constexpr uint32_t kOtgBusy = 1u << 16;                 // OTG_CLOCK_CONTROL
constexpr uint32_t kVtgEnable = 1u << 31;
// OPTC_INPUT_GLOBAL_CONTROL
constexpr uint32_t kOptcConfigMask = 0x00000300u;
constexpr uint32_t kOptcUnderflowOccurredStatus = 1u << 10;
constexpr uint32_t kOptcUnderflowClear = 1u << 12;
constexpr uint32_t kOptcUnderflowOccurredCurrent = 1u << 13;
// DIG_FIFO_CTRL0
constexpr uint32_t kFifoConfigMask = 0x000001ffu;
constexpr uint32_t kFifoEnable = 1u << 0;
constexpr uint32_t kFifoReset = 1u << 1;
constexpr uint32_t kFifoReadStartLevelMask = 0x7cu;
constexpr uint32_t kFifoReadStartLevel7 = 7u << 2;
constexpr uint32_t kFifoOutputPixelMode = 1u << 8;
constexpr uint32_t kFifoResetDone = 1u << 20;
constexpr uint32_t kFifoError = 3u << 28;
// DP stream encoder and DCCG
constexpr uint32_t kDigSymclkFeOn = 1u << 24;
constexpr uint32_t kDpLinkTrained = 1u << 4;
constexpr uint32_t kDpStreamEnable = 1u << 0;
constexpr uint32_t kDpStreamDisablePoint = 3u << 8;
constexpr uint32_t kDpStreamDisableAtVblank = 2u << 8;
constexpr uint32_t kDpStreamActive = 1u << 16;
constexpr uint32_t kDpStreamConfigMask = kDpStreamEnable | kDpStreamDisablePoint | (1u << 20);
constexpr uint32_t kDpSteerFifoReset = 1u << 0;
constexpr uint32_t kDpSteerOverflowFlag = 1u << 4;
constexpr uint32_t kDpSteerOverflowAck = 1u << 6;
constexpr uint32_t kDpTuOverflowFlag = 1u << 8;
constexpr uint32_t kDpTuOverflowAck = 1u << 12;
constexpr uint32_t kDpComponentDepthMask = 0x7u << 24;
constexpr uint32_t kDpComponentDepth8bpc = 0x1u << 24;
constexpr uint32_t kDpPixelPerCycle2 = 1u << 30;
constexpr uint32_t kDpMnGenerate = 1u << 8;
constexpr uint32_t kDpNMultiply = 3u << 10;
constexpr uint32_t kDpNMultiply2 = 1u << 10;
constexpr uint32_t kOtg0DivK1Mask = 1u << 0;
constexpr uint32_t kOtg0DivK2Mask = 3u << 1;
constexpr uint32_t kOtg0DivK2By2 = 1u << 1;
constexpr uint32_t kOtg0DivK2By4 = 3u << 1;
constexpr uint32_t kDentistWdivMask = 0x7fu;
constexpr uint32_t kDentistRdivShift = 8u;
constexpr uint32_t kDentistRdivMask = 0x7f00u;
constexpr uint32_t kDpDtoEnabled = (1u << 4) | (1u << 7);
constexpr uint32_t kDtoSourceMask = 3u << 12;
constexpr uint32_t kDtoSourceDprefclk = 1u << 12;
// DMCUB
constexpr uint32_t kDmubEnable = 1u << 16;              // DMCUB_CNTL
constexpr uint32_t kDmubMailboxReady = 1u << 1;         // DMCUB_SCRATCH0
// DC_I2C_CONTROL
constexpr uint32_t kI2cGo = 1u << 0;
constexpr uint32_t kI2cSoftReset = 1u << 1;
constexpr uint32_t kI2cSendReset = 1u << 2;
constexpr uint32_t kI2cSwStatusReset = 1u << 3;
constexpr uint32_t kI2cDdcSelectMask = 7u << 8;
constexpr uint32_t kI2cTransactionCountMask = 3u << 20;
// DC_I2C_ARBITRATION
constexpr uint32_t kI2cSwPriorityMask = 3u << 0;
constexpr uint32_t kI2cRegRwCntlStatusMask = 3u << 2;
constexpr uint32_t kI2cRegRwDmcuOnly = 2u << 2;
constexpr uint32_t kI2cNoQueuedSwGo = 1u << 4;
constexpr uint32_t kI2cAbortBits = (1u << 8) | (1u << 12);
constexpr uint32_t kI2cSwUseReq = 1u << 20;
constexpr uint32_t kI2cSwDoneUsing = 1u << 21;
constexpr uint32_t kI2cDmcuUseReq = 1u << 24;
// DC_I2C_SW_STATUS
constexpr uint32_t kI2cSwStatusMask = 3u << 0;
constexpr uint32_t kI2cSwStatusUsedBySw = 1u;
constexpr uint32_t kI2cSwDone = 1u << 2;
constexpr uint32_t kI2cSwFailMask = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8);
// DC_I2C_DDCn_SETUP
constexpr uint32_t kI2cSetupEnable = 1u << 6;
constexpr uint32_t kI2cSetupDriveAndDelayMask = 0x00ffff83u;
constexpr uint32_t kI2cSetupTimeLimitMask = 0xff000000u;
// DC_I2C_DATA
constexpr uint32_t kI2cDataRead = 1u << 0;
constexpr uint32_t kI2cIndexWrite = 1u << 31;
// DIO_MEM_PWR_CTRL / DIO_MEM_PWR_STATUS
constexpr uint32_t kDioI2cLightSleepForce = 1u << 0;
constexpr uint32_t kDioI2cLightSleepDis = 1u << 1;
constexpr uint32_t kDioI2cMemPwrState = 1u << 0;
// DIGn_HDMI_CONTROL (dcn_3_2_1_sh_mask.h)
constexpr uint32_t kHdmiKeepoutMode = 1u << 0;
constexpr uint32_t kHdmiDataScrambleEn = 1u << 1;
constexpr uint32_t kHdmiClockChannelRate = 1u << 2;
constexpr uint32_t kHdmiNoExtraNullPacket = 1u << 3;
constexpr uint32_t kHdmiPacketGenVersion = 1u << 4;
constexpr uint32_t kHdmiDeepColorEnable = 1u << 24;
constexpr uint32_t kHdmiDeepColorDepthMask = 3u << 28;
constexpr uint32_t kHdmiDeepColorDepth24 = 0u << 28;
constexpr uint32_t kHdmiDeepColorDepth30 = 1u << 28;
// DIGn_HDMI_VBI_PACKET_CONTROL / DIGn_HDMI_GC
constexpr uint32_t kHdmiGcSend = 1u << 4;
constexpr uint32_t kHdmiGcCont = 1u << 5;
constexpr uint32_t kHdmiGcDefaultPhase = 1u << 4;
// FMTn_FMT_BIT_DEPTH_CONTROL (dcn_3_2_1_sh_mask.h)
constexpr uint32_t kFmtTruncateEn = 1u << 0;
constexpr uint32_t kFmtTruncateDepthMask = 3u << 4;
constexpr uint32_t kFmtTruncateDepth8bpc = 1u << 4;
constexpr uint32_t kFmtTruncateDepth10bpc = 2u << 4;
constexpr uint32_t kFmtSpatialDitherEn = 1u << 8;
// DPn_DP_MSA_COLORIMETRY (DP 1.4 Table 2-96 MISC0 bits 7:5 in DP_MSA_MISC0[31:24])
constexpr uint32_t kDpMsaMisc0Shift = 24u;
constexpr uint32_t kDpMsaMisc0BpcMask = 0x7u << (24u + 5u);
constexpr uint32_t kDpMsaMisc0Bpc8 = 0x1u << (24u + 5u);
constexpr uint32_t kDpMsaMisc0Bpc10 = 0x2u << (24u + 5u);
// HPDn_DC_HPD_INT_STATUS / HPDn_DC_HPD_CONTROL
constexpr uint32_t kHpdSense = 1u << 1;
constexpr uint32_t kHpdSenseDelayed = 1u << 4;
constexpr uint32_t kHpdControlEn = 1u << 28;
// DCCG HPO HDMI FRL clocks
constexpr uint32_t kDtbClkDto0Enable = 1u << 3;
constexpr uint32_t kDtbClkDto0EnableStatus = 1u << 6;
constexpr uint32_t kDtoSourceDtbclk = 2u << 12;
constexpr uint32_t kDtbClkP0SrcDtbclk0 = 2u << 0;
constexpr uint32_t kDtbClkP0En = 1u << 3;
constexpr uint32_t kHdmiCharClkEn = 1u << 0;
constexpr uint32_t kHdmiCharClkSrcMask = 7u << 4;
constexpr uint32_t kPhySymClkForceEn = 1u << 0;
constexpr uint32_t kPhySymClkForceSrcMask = 3u << 4;
constexpr uint32_t kPhySymClkForceSrcFrl = 1u << 4;
constexpr uint32_t kHdmiStreamClkSrcMask = 7u << 0;
constexpr uint32_t kHdmiStreamClkEn = 1u << 3;
constexpr uint32_t kHdmiStreamClkDtoBypass = 1u << 4;
// HPO HDMI FRL link & stream encoder (dcn_3_2_1_sh_mask.h)
constexpr uint32_t kHpoLinkEncEnable = 1u << 0;
constexpr uint32_t kHpoLinkEncSoftReset = 1u << 4;
constexpr uint32_t kHpoLinkEncClkEn = 1u << 0;
constexpr uint32_t kHpoFrlLaneCount4 = 1u << 0;
constexpr uint32_t kHpoFrlTrainingEnable = 1u << 1;
constexpr uint32_t kHpoFrlMemPwrDis = 1u << 0;
constexpr uint32_t kHpoFrlMemPwrStateMask = 3u << 4;
constexpr uint32_t kHpoStreamClkEn = 1u << 0;
constexpr uint32_t kHpoFifoEnable = 1u << 0;
constexpr uint32_t kHpoFifoReset = 1u << 4;
constexpr uint32_t kHpoFifoResetDone = 1u << 20;
constexpr uint32_t kHpoFifoDbDisable = 1u << 12;
constexpr uint32_t kHpoTbEncEn = 1u << 0;
constexpr uint32_t kHpoTbEncReset = 1u << 4;
constexpr uint32_t kHpoTbEncResetDone = 1u << 8;
constexpr uint32_t kHpoTbDbDisable = 1u << 12;
} // namespace bit

enum class LinkType : uint8_t {
    Unknown = 0,
    DisplayPort = 1,
    Hdmi = 2,
    Dvi = 3,
    Other = 4,
};

struct DpLink {
    uint8_t aux {0xff};
    uint8_t lanes {0};
    uint8_t rate {0};              // DPCD LINK_BW_SET, in units of 270 MHz serial rate
    uint8_t bitsPerPixel {0};
    uint32_t dtoPhase {0};
    uint32_t dtoModulo {0};
    uint32_t bootPixelClockKhz {0};
    uint16_t width {0}, height {0};
    uint8_t maxLanes {0};          // DPCD MAX_LANE_COUNT (0 if sink caps not read)
    uint8_t maxRate {0};           // DPCD MAX_LINK_RATE (0 if sink caps not read)
};

struct ActiveLink {
    bool valid {false};
    LinkType type {LinkType::Unknown};
    uint8_t dig {0};               // the link encoder (DIG back end) 0..4, which is also the PHY
    uint8_t phyId {0};             // UNIPHY A=0..E=4
    uint8_t hpdSel {0};            // DIG_HPD_SELECT, 0-based
    uint8_t digMode {0};           // DIG_MODE (0 DP, 2 DVI, 3 HDMI)
    uint8_t feMask {0};            // DIG_FE_SOURCE_SELECT: bit n is stream encoder n
    uint8_t fe {0};                // the selected stream encoder
    uint8_t ddcLine {0xff};        // I2C line 0..4 of the connector, 0xff when not known
    uint8_t encoderObjId {0x1e};   // ENCODER_OBJECT_ID_INTERNAL_UNIPHY*
    uint8_t pllId {20};            // ATOM_COMBOPHY_PLL0 + PHY
    uint8_t connectorObjId {0x0c}; // 0x0c HDMI_TYPE_A, 0x13 DISPLAYPORT
    uint32_t maxTmdsKhz {kTmdsDefaultMaxKhz};   // the highest TMDS clock the monitor takes
    bool hdmiScdcPresent {false};               // HF-VSDB SCDC_Present
    bool hdmiLte340Scramble {false};            // HF-VSDB LTE_340Mcsc_scramble
    bool hdmiScdcAllowed {true};                // allow HDMI 2.0 >340 MHz SCDC scrambling
    bool hdmiFrlAllowed {false};                // opt-in HDMI 2.1 FRL via rednavi_navi33_hdmi_frl=1
    bool dpTrainAllowed {false};                // opt-in DP 1.4 SST link training via rednavi_navi33_dp_train=1
    uint8_t hdmiMaxFrlRate {0};                 // HF-VSDB Max_FRL_Rate (0=none, 1=3x3G .. 6=4x12G)
    uint8_t hdmiForceFrlRate {0};               // optional forced FRL rate (1..6) for testing
    DpLink dp {};
};

// ATOM encoder object ID for PHY A..E (ObjectID.h). Only PHY A was run.
inline uint8_t encoderObjectIdForPhy(uint8_t phyId) {
    if (phyId <= 1) return 0x1eu; // ENCODER_OBJECT_ID_INTERNAL_UNIPHY (A, B)
    if (phyId <= 3) return 0x20u; // ENCODER_OBJECT_ID_INTERNAL_UNIPHY1 (C, D)
    return 0x21u;                 // ENCODER_OBJECT_ID_INTERNAL_UNIPHY2 (E)
}

// Return the single stream encoder selected by an enabled link. A multiple-stream
// route cannot identify a single output for the framebuffer's pipe.
inline int activeStreamEncoder(uint32_t beCntl, uint32_t beEnCntl) {
    if (beCntl == 0xffffffffu || beEnCntl == 0xffffffffu || !(beEnCntl & 1u)) return -1;
    const uint32_t source = (beCntl >> 8) & 0x7fu;
    for (int fe = 0; fe < 5; fe++) {
        if (source == (1u << fe)) return fe;
    }
    return -1;
}

// The lit output, from the registers of its link encoder and selected stream
// encoder. The caller reads only clocked link encoders. OTG0 is our scanout.
inline bool decodeActiveDig(uint8_t dig, uint32_t feCntl, uint32_t beCntl, uint32_t beEnCntl, ActiveLink *out) {
    const int fe = activeStreamEncoder(beCntl, beEnCntl);
    if (!out || dig >= 5 || fe < 0) return false;
    if (feCntl == 0xffffffffu || (feCntl & 0x7u) != 0u) return false; // DIG_SOURCE_SELECT: OTG0
    const uint8_t mode = static_cast<uint8_t>((beCntl >> 16) & 0x7u);
    const uint8_t hpd = static_cast<uint8_t>((beCntl >> 28) & 0x7u);
    ActiveLink l {};
    l.valid = true;
    l.dig = dig;
    l.phyId = dig;
    l.hpdSel = hpd;
    l.digMode = mode;
    l.feMask = static_cast<uint8_t>((beCntl >> 8) & 0x7fu);
    l.fe = static_cast<uint8_t>(fe);
    l.encoderObjId = encoderObjectIdForPhy(l.phyId);
    l.pllId = static_cast<uint8_t>(20u + l.phyId);
    if (mode == 0u || mode == 5u) {
        l.type = LinkType::DisplayPort;
        l.connectorObjId = 0x13u;
    } else if (mode == 3u) {
        l.type = LinkType::Hdmi;
        l.connectorObjId = 0x0cu;
    } else if (mode == 2u) {
        l.type = LinkType::Dvi;
        l.connectorObjId = 0x0cu;
    } else {
        l.type = LinkType::Other;
        l.connectorObjId = 0;
    }
    *out = l;
    return true;
}

inline bool dpSstRoute(const ActiveLink &link) {
    return link.valid && link.type == LinkType::DisplayPort && link.digMode == 0 && link.hpdSel < 5;
}

inline bool dp8b10bRate(uint8_t rate) {
    return rate == 0x06 || rate == 0x0a || rate == 0x14 || rate == 0x1e;
}

// Prefer the GOP's enabled AUX with the same HPD route. An unambiguous
// configured engine also works if the GOP disabled AUX after reading EDID.
inline int dpAuxEngine(const uint32_t (&controls)[5], uint8_t hpd) {
    int configured = -1, enabled = -1;
    for (int i = 0; i < 5; i++) {
        const uint32_t value = controls[i];
        if (value == 0xffffffffu || ((value >> 20) & 7u) != hpd) continue;
        configured = configured == -1 ? i : -2;
        if (value & 1u) enabled = enabled == -1 ? i : -2;
    }
    return enabled == -1 ? configured : enabled;
}

inline bool dpLanesTrained(const uint8_t (&status)[3], uint8_t lanes) {
    if ((lanes != 1 && lanes != 2 && lanes != 4) || !(status[2] & 1u)) return false;
    for (uint8_t i = 0; i < lanes; i++) {
        if (((status[i / 2] >> ((i % 2) * 4)) & 7u) != 7u) return false;
    }
    return true;
}

// Whether the probe can change the mode on this link at all.
inline bool linkSwitchable(const ActiveLink &link) {
    if (dpSstRoute(link)) return link.dp.dtoPhase && link.dp.dtoModulo && link.dp.bootPixelClockKhz &&
                                link.dp.bitsPerPixel && dp8b10bRate(link.dp.rate);
    return link.valid && link.feMask == 1 && link.hpdSel <= 5 &&
           (link.type == LinkType::Hdmi || link.type == LinkType::Dvi);
}

// The highest TMDS clock for a monitor: what its HDMI data block names, the single-link limit when it names
// nothing or is DVI, capped at 340 MHz without SCDC or 600 MHz with HDMI 2.0 SCDC scrambling.
inline uint32_t tmdsLimitKhz(LinkType type, uint32_t edidMaxTmdsMhz, bool scdcPresent = false) {
    uint32_t khz = kTmdsDefaultMaxKhz;
    if (type == LinkType::Hdmi && edidMaxTmdsMhz) khz = edidMaxTmdsMhz * 1000u;
    const uint32_t cap = (type == LinkType::Hdmi && scdcPresent) ? kTmdsScrambleMaxKhz : kTmdsNoScrambleMaxKhz;
    return khz > cap ? cap : khz;
}

inline bool tmdsModeFitsLink(const ActiveLink &link, uint32_t pixelClockKhz) {
    const uint32_t cap = (link.type == LinkType::Hdmi && link.hdmiScdcPresent && link.hdmiScdcAllowed)
        ? kTmdsScrambleMaxKhz : kTmdsNoScrambleMaxKhz;
    return pixelClockKhz && pixelClockKhz <= link.maxTmdsKhz && pixelClockKhz <= cap;
}

// Conservative uncompressed 8-bpc RGB FRL pixel clock ceiling in kHz for HF-VSDB
// Max_FRL_Rate 1..6 (3x3G=9G .. 4x12G=48G with 16b/18b + ~2.2% framing overhead).
inline uint32_t frlMaxUncompressedPclkKhz(uint8_t frlRate) {
    switch (frlRate) {
    case 1u: return 315000u;  // 3 lanes x 3 Gbps (9 Gbps)
    case 2u: return 630000u;  // 3 lanes x 6 Gbps (18 Gbps)
    case 3u: return 840000u;  // 4 lanes x 6 Gbps (24 Gbps)
    case 4u: return 1120000u; // 4 lanes x 8 Gbps (32 Gbps)
    case 5u: return 1400000u; // 4 lanes x 10 Gbps (40 Gbps)
    case 6u: return 1680000u; // 4 lanes x 12 Gbps (48 Gbps)
    default: return 0u;
    }
}

// Prefer TMDS when it fits, unless the FRL rate is forced for testing.
inline uint8_t selectFrlRateForMode(const ActiveLink &link, const rn_mode &m) {
    if (link.type != LinkType::Hdmi || !link.hdmiFrlAllowed || !link.hdmiScdcPresent || link.hdmiMaxFrlRate == 0u)
        return 0u;
    const uint8_t maxRate = link.hdmiMaxFrlRate > 6u ? 6u : link.hdmiMaxFrlRate;
    if (link.hdmiForceFrlRate >= 1u && link.hdmiForceFrlRate <= 6u) {
        const uint8_t forced = link.hdmiForceFrlRate <= maxRate ? link.hdmiForceFrlRate : maxRate;
        return m.pclk_khz <= frlMaxUncompressedPclkKhz(forced) ? forced : 0u;
    }
    if (tmdsModeFitsLink(link, m.pclk_khz)) return 0u;
    for (uint8_t rate = 1u; rate <= maxRate; rate++) {
        if (m.pclk_khz <= frlMaxUncompressedPclkKhz(rate)) return rate;
    }
    return 0u;
}

inline uint32_t pitchPixels(uint32_t width) {
    return (width + 63u) & ~63u;
}

inline uint64_t surfaceBytes(uint32_t width, uint32_t height) {
    const uint64_t raw = static_cast<uint64_t>(pitchPixels(width)) * 4ull * height;
    return (raw + 4095ull) & ~4095ull;
}

// DISPCLK in kHz for a value of DENTIST_DISPCLK_CNTL (the divider table of dc/clk_mgr, in quarter steps).
inline uint32_t dispclkKhz(uint32_t dentist) {
    uint32_t did = (dentist >> 24) & 0x7fu;
    if (did < 0x08u) did = 0x08u;
    uint32_t units;
    if (did < 0x40u) units = 8u + (did - 0x08u);
    else if (did < 0x60u) units = 64u + 2u * (did - 0x40u);
    else if (did < 0x7eu) units = 128u + 4u * (did - 0x60u);
    else units = 248u + 264u * (did - 0x7eu);
    return static_cast<uint32_t>(4ull * kDentistVcoKhz / units);
}

// Reuse the measured calibration of the running DTO and keep its reference
// clock and modulo. This also preserves the exact GOP phase on a round trip.
inline uint32_t dpDtoPhase(const DpLink &link, uint32_t pixelClockKhz) {
    if (!link.bootPixelClockKhz) return 0;
    const uint64_t phase = (static_cast<uint64_t>(link.dtoPhase) * pixelClockKhz + link.bootPixelClockKhz / 2)
                         / link.bootPixelClockKhz;
    return phase <= 0xffffffffu ? static_cast<uint32_t>(phase) : 0;
}

inline void dpMsaTiming(const rn_mode &m, uint32_t (&msa)[4]) {
    constexpr uint32_t negativeSync = 1u << 15;
    const uint32_t hStart = static_cast<uint32_t>(m.hsync) + m.hbp;
    const uint32_t vStart = static_cast<uint32_t>(m.vsync) + m.vbp;
    const uint32_t hSync = m.hsync | (m.hsync_pos ? 0u : negativeSync);
    const uint32_t vSync = m.vsync | (m.vsync_pos ? 0u : negativeSync);
    msa[0] = (static_cast<uint32_t>(m.htotal) << 16) | m.vtotal;
    msa[1] = (hStart << 16) | vStart;
    msa[2] = (hSync << 16) | vSync;
    msa[3] = (static_cast<uint32_t>(m.hactive) << 16) | m.vactive;
}

constexpr uint32_t kDpVideoN = 0x8000u;

inline uint32_t dpVideoM(uint8_t linkRate, uint32_t pixelClockKhz) {
    return linkRate ? static_cast<uint32_t>(static_cast<uint64_t>(kDpVideoN) * pixelClockKhz / (linkRate * 27000u)) : 0;
}

// The DISPCLK a mode of the list may ask for, in kHz. `now` is what the pipe runs at. By default nothing goes above the
// value of the Linux capture of an RX 7600 (DENTIST_DISPCLK_CNTL 0x2e192d2d in rx7600-gigabyte/dcn_pipe.txt).
// fastDp (rednavi_dp_modes=1, DisplayPort only) allows one step more, enough for 1920x1080 at 165 and 180 Hz
// (404 MHz of pixel clock needs 411 MHz). Only the divider changes, the SMU is not asked for a voltage.
constexpr uint32_t kDispclkCaptureKhz = 373913u;
constexpr uint32_t kDispclkFastDpKhz = 430000u;
inline uint32_t dispclkCeilingKhz(uint32_t now, bool fastDp) {
    const uint32_t cap = fastDp ? kDispclkFastDpKhz : kDispclkCaptureKhz;
    return now > cap ? now : cap;
}

// Whether `link` carries m and its surface fits into maxSurfaceBytes (0: no limit). dispclk is the DISPCLK of
// the pipe in kHz (0: not checked); the pixel clock needs 1.75% of headroom below it, as Linux keeps.
inline bool modeSupportedOnLink(const ActiveLink &link, const rn_mode &m, uint64_t maxSurfaceBytes, uint32_t dispclk = 0) {
    if (!linkSwitchable(link) || !m.pclk_khz || !m.refresh_hz) return false;
    if (m.hactive < kMinModeWidth || m.vactive < kMinModeHeight) return false;
    if (m.hactive > kMaxModeWidth || m.vactive > kMaxModeHeight) return false;
    if (m.htotal <= m.hactive || m.vtotal <= m.vactive) return false;
    if (!m.hsync || !m.vsync) return false;
    if (static_cast<uint32_t>(m.hfp) + m.hsync + m.hbp + m.hactive != m.htotal) return false;
    if (static_cast<uint32_t>(m.vfp) + m.vsync + m.vbp + m.vactive != m.vtotal) return false;
    if (maxSurfaceBytes && surfaceBytes(m.hactive, m.vactive) > maxSurfaceBytes) return false;
    if (dispclk && static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(dispclk) * 10000ull) return false;
    if (dpSstRoute(link)) {
        if (!dpDtoPhase(link.dp, m.pclk_khz)) return false;
        if (!link.dpTrainAllowed && (m.hactive != link.dp.width || m.vactive != link.dp.height)) return false;
        // Bits per second in kHz units. Leave 3% of the 8b/10b payload for transport overhead.
        // When DP link training is opted in and sink max capabilities were read, check against
        // the sink's maximum supported (rate, lanes) rather than only the boot link parameters.
        const uint8_t effRate = (link.dpTrainAllowed && link.dp.maxRate > link.dp.rate) ? link.dp.maxRate : link.dp.rate;
        const uint8_t effLanes = (link.dpTrainAllowed && link.dp.maxLanes > link.dp.lanes) ? link.dp.maxLanes : link.dp.lanes;
        const uint64_t payload = static_cast<uint64_t>(effRate) * 27000u * effLanes * 8u;
        return static_cast<uint64_t>(m.pclk_khz) * link.dp.bitsPerPixel * 100u <= payload * 97u;
    }
    return tmdsModeFitsLink(link, m.pclk_khz) || selectFrlRateForMode(link, m) != 0u;
}

// Whether a measured timing is the timing of m: same totals and active size, pixel clock within half a percent
// (the pixel clock of the live pipe is worked out from a measured frame period).
inline bool sameTiming(const rn_mode &measured, const rn_mode &m) {
    if (measured.hactive != m.hactive || measured.vactive != m.vactive ||
        measured.htotal != m.htotal || measured.vtotal != m.vtotal) return false;
    const uint32_t a = measured.pclk_khz, b = m.pclk_khz;
    const uint32_t d = a > b ? a - b : b - a;
    return b && static_cast<uint64_t>(d) * 200ull <= b;
}

inline bool sameDpTiming(const rn_mode &measured, const rn_mode &mode) {
    if (!sameTiming(measured, mode)) return false;
    uint32_t actual[4], requested[4];
    dpMsaTiming(measured, actual);
    dpMsaTiming(mode, requested);
    return memcmp(actual, requested, sizeof(actual)) == 0;
}

// The registers of pipe 0 as the GOP left them, with the mode they belong to. Everything a mode needs that the
// display mode library of Linux would compute is scaled from these instead: the GOP does not program the pipe
// the way Linux does, so neither the Linux values nor the Linux formulas hold here.
struct PipeBaseline {
    bool valid {false};
    rn_mode mode {};
    uint32_t dentistDispclk {0};
    uint32_t otgHSyncCntl {0};
    uint32_t otgVSyncCntl {0};
    uint32_t otgVStartup {0};
    uint32_t otgVUpdate {0};
    uint32_t otgVReady {0};
    uint32_t vtgControl {0};
    uint32_t hubpreqPitch {0};
    uint32_t hubpreqBlankOff0 {0};
    uint32_t hubpreqBlankOff1 {0};
    uint32_t hubpreqDstDim {0};
    uint32_t hubpreqDstAfterScaler {0};
    uint32_t hubpreqVblank1 {0};
    uint32_t hubpreqVblank3 {0};
    uint32_t hubpreqNom1 {0};
    uint32_t hubpreqNom5 {0};
    uint32_t hubpreqTtuQosWm {0};
    uint32_t hubpreqGlobalTtuCntl {0};
    uint32_t hubpreqTtuCntl0 {0};
    uint32_t hubpreqTtuCntl1 {0};
    uint32_t hubpreqPerLineDel {0};
    uint32_t hubpreqPerLineDelPre {0};
    uint32_t hubpreqRefToPix {0};
    uint32_t dsclLbCtrl {0};       // read only when the size of the picture changes
};

struct ComputedRegs {
    // OTG0 and its VTG
    uint32_t otgHTotal, otgHBlankStartEnd, otgHSyncA, otgHSyncACntl;
    uint32_t otgVTotal, otgVBlankStartEnd, otgVSyncA, otgVSyncACntl;
    uint32_t otgVStartup, otgVUpdate, otgVReady, vtgControl;
    // The size of the picture (HUBP0, HUBPREQ0, DSCL0)
    uint32_t viewportDim, pitchReg, dsclLbCtrl;
    // The delivery of the plane (HUBPREQ0)
    uint32_t blankOffset0, blankOffset1, dstDimensions, dstAfterScaler;
    uint32_t vblank1, vblank3, nom1, nom5;
    uint32_t ttuQosWm, globalTtuCntl, ttuCntl0, ttuCntl1, perLineDel, perLineDelPre, refFreqToPix;
};

inline uint32_t scaleU32(uint32_t base, uint64_t num, uint64_t den) {
    if (!den) return base;
    const uint64_t v = (static_cast<uint64_t>(base) * num + den / 2) / den;
    return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
}

inline uint32_t lbPartitions(uint32_t width) {
    const uint32_t p = width ? 20480u / width : 16u;
    return p > 16u ? 16u : (p ? p : 1u);
}

// The registers of pipe 0 for m. Exact: the OTG timing, the VTG, the sizes, the line the blank ends on. Kept
// from the baseline: the start-up line (lowered only when the blank is shorter than it), the width of the
// update pulse, the ready offset. Scaled from the baseline: everything counted in cycles of the reference
// clock, by the time of a line (totals), by the pixel clock, or by the time of the active part of a line, as
// RedNavi/mode_regs.cpp does for the other card. For 1920x1080 at 100 Hz (2080x1099, 228.7 MHz) on the GOP
// 1080p60 baseline this gives the values the laboratory session worked out by hand.
inline ComputedRegs computeModeRegs(const PipeBaseline &b, const rn_mode &m) {
    ComputedRegs r {};
    const uint32_t hBlankEnd = static_cast<uint32_t>(m.hsync) + m.hbp;
    const uint32_t vBlankEnd = static_cast<uint32_t>(m.vsync) + m.vbp;
    const uint32_t vBlankStart = static_cast<uint32_t>(m.vtotal) - m.vfp;
    const uint32_t vBlankLines = static_cast<uint32_t>(m.vtotal) - m.vactive;
    const uint32_t pclk = m.pclk_khz ? m.pclk_khz : 1u;
    const uint32_t basePclk = b.mode.pclk_khz ? b.mode.pclk_khz : pclk;
    const uint32_t baseHtotal = b.mode.htotal ? b.mode.htotal : m.htotal;
    const uint32_t baseHactive = b.mode.hactive ? b.mode.hactive : m.hactive;
    const uint32_t baseHBlankEnd = static_cast<uint32_t>(b.mode.hsync) + b.mode.hbp;
    const uint32_t baseVBlankLines = b.mode.vtotal > b.mode.vactive
        ? static_cast<uint32_t>(b.mode.vtotal) - b.mode.vactive
        : vBlankLines;

    r.otgHTotal = static_cast<uint32_t>(m.htotal) - 1u;
    r.otgHBlankStartEnd = (static_cast<uint32_t>(m.htotal) - m.hfp) | (hBlankEnd << 16);
    r.otgHSyncA = static_cast<uint32_t>(m.hsync) << 16;
    r.otgHSyncACntl = (b.otgHSyncCntl & ~1u) | (m.hsync_pos ? 0u : 1u);
    r.otgVTotal = static_cast<uint32_t>(m.vtotal) - 1u;
    r.otgVBlankStartEnd = vBlankStart | (vBlankEnd << 16);
    r.otgVSyncA = static_cast<uint32_t>(m.vsync) << 16;
    r.otgVSyncACntl = (b.otgVSyncCntl & ~1u) | (m.vsync_pos ? 0u : 1u);
    uint32_t vStartup = b.otgVStartup & 0x3ffu;
    if (!vStartup || vStartup > vBlankLines - 1u) vStartup = vBlankLines > 1u ? vBlankLines - 1u : 1u;
    r.otgVStartup = vStartup;
    r.otgVUpdate = (b.otgVUpdate & 0x03ff0000u) | ((static_cast<uint32_t>(m.htotal) / 4u) & 0xffffu);
    r.otgVReady = b.otgVReady;
    // VTG: the line the vertical counter starts on is the first line of the blank; FP2 is how far the start-up
    // line lies behind the end of the blank (optc1_program_timing).
    const uint32_t fp2 = vStartup > vBlankEnd ? vStartup - vBlankEnd : 0u;
    r.vtgControl = (b.vtgControl & bit::kVtgEnable) | ((vBlankStart & 0x7fffu) << 16) | (fp2 & 0x7fffu);

    r.viewportDim = static_cast<uint32_t>(m.hactive) | (static_cast<uint32_t>(m.vactive) << 16);
    r.pitchReg = (b.hubpreqPitch & 0xffff0000u) | (pitchPixels(m.hactive) - 1u);
    const uint32_t parts = lbPartitions(m.hactive);
    r.dsclLbCtrl = (b.dsclLbCtrl & 0x0000ffffu) | (parts << 24) | (parts << 16);

    const uint64_t lineNum = static_cast<uint64_t>(m.htotal) * basePclk;
    const uint64_t lineDen = static_cast<uint64_t>(baseHtotal) * pclk;
    const uint64_t actNum = static_cast<uint64_t>(m.hactive) * basePclk;
    const uint64_t actDen = static_cast<uint64_t>(baseHactive) * pclk;
    // BLANK_OFFSET_0: the end of the horizontal blank in reference cycles below, the end of the vertical blank
    // in lines above. BLANK_OFFSET_1 (MIN_DST_Y_NEXT_START): preserved on the baseline vertical timing, and
    // computed from Linux DML32 ((VTotal - VFrontPorch + 1) in quarter-lines) for any other vertical timing so
    // it never drops below active height on reduced-blanking high-refresh modes.
    const uint32_t refHBlankEnd = baseHBlankEnd
        ? scaleU32(b.hubpreqBlankOff0 & 0x1fffu, static_cast<uint64_t>(hBlankEnd) * basePclk, static_cast<uint64_t>(baseHBlankEnd) * pclk)
        : (b.hubpreqBlankOff0 & 0x1fffu);
    r.blankOffset0 = (refHBlankEnd & 0x1fffu) | (vBlankEnd << 16);
    const bool sameVert = (m.vactive == b.mode.vactive && m.vtotal == b.mode.vtotal &&
                           m.vfp == b.mode.vfp && m.vsync == b.mode.vsync && m.vbp == b.mode.vbp);
    if (sameVert && b.hubpreqBlankOff1) {
        r.blankOffset1 = b.hubpreqBlankOff1 & 0x3ffffu;
    } else {
        r.blankOffset1 = ((vBlankStart + 1u) * 4u) & 0x3ffffu;
    }
    r.dstDimensions = scaleU32(b.hubpreqDstDim, lineNum, lineDen);
    r.dstAfterScaler = (b.hubpreqDstAfterScaler & ~0x1fffu) |
                       (scaleU32(b.hubpreqDstAfterScaler & 0x1fffu, basePclk, pclk) & 0x1fffu);
    r.vblank1 = scaleU32(b.hubpreqVblank1, lineNum, lineDen);
    r.vblank3 = scaleU32(b.hubpreqVblank3, lineNum, lineDen);
    r.nom1 = scaleU32(b.hubpreqNom1, lineNum, lineDen);
    r.nom5 = scaleU32(b.hubpreqNom5, lineNum, lineDen);
    r.ttuQosWm = (b.hubpreqTtuQosWm & 0x0000ffffu) |
                 ((scaleU32((b.hubpreqTtuQosWm >> 16) & 0x3fffu, lineNum, lineDen) & 0x3fffu) << 16);
    // GLOBAL_TTU_CNTL bits 23:0 hold MIN_TTU_VBLANK in refclk cycles: scale by total vblank duration in two
    // overflow-safe steps (line-time ratio, then vblank-lines ratio), keeping the upper QoS/mode bits.
    const uint32_t minTtuVblank = scaleU32(scaleU32(b.hubpreqGlobalTtuCntl & 0x00ffffffu, lineNum, lineDen),
                                           vBlankLines, baseVBlankLines);
    r.globalTtuCntl = (b.hubpreqGlobalTtuCntl & 0xff000000u) | (minTtuVblank & 0x00ffffffu);
    r.ttuCntl0 = (b.hubpreqTtuCntl0 & 0xff800000u) |
                 (scaleU32(b.hubpreqTtuCntl0 & 0x007fffffu, basePclk, pclk) & 0x007fffffu);
    r.ttuCntl1 = scaleU32(b.hubpreqTtuCntl1, basePclk, pclk);
    r.perLineDel = scaleU32(b.hubpreqPerLineDel, actNum, actDen);
    r.perLineDelPre = scaleU32(b.hubpreqPerLineDelPre, actNum, actDen);
    r.refFreqToPix = scaleU32(b.hubpreqRefToPix, basePclk, pclk);
    return r;
}

// Compute DCHUBBUB_ARB_DRAM_STATE_CNTL for the target mode's MIN_TTU_VBLANK.
// When a shorter vertical blanking interval scales MIN_TTU_VBLANK below the
// firmware's UCLK P-state change watermark, DCHUBBUB stops asserting ALLOW_PSTATE
// and SMU 13.0.7 stalls on subsequent DPM/table messages (SetSoftMaxByFreq,
// TransferTableSmu2Dram). When UCLK is already pinned so DRAM clock switches
// cannot disrupt scanout, force ALLOW_PSTATE high for short-VBlank modes and
// clear the override whenever MIN_TTU_VBLANK clears the watermark again.
inline uint32_t computeDramStateCntl(uint32_t currentDramCtl,
                                     uint32_t globalTtuCntl,
                                     uint32_t uclkPstateWmA,
                                     bool uclkLocked) {
    if (currentDramCtl == 0xffffffffu) return currentDramCtl;
    const uint32_t cleared = currentDramCtl &
        ~(bit::kDchubbubAllowPstateForceVal | bit::kDchubbubAllowPstateForceEn);
    if (!uclkLocked || uclkPstateWmA == 0u || uclkPstateWmA == 0xffffffffu) {
        return cleared;
    }
    const uint32_t minTtuVblank = globalTtuCntl & bit::kHubpreqMinTtuVblankMask;
    if (minTtuVblank < uclkPstateWmA) {
        return cleared | bit::kDchubbubAllowPstateForceVal | bit::kDchubbubAllowPstateForceEn;
    }
    return cleared;
}

// The mailbox of the running DMCUB.
constexpr uint32_t kDmubRegion3Base = 0x60000000u;
constexpr uint32_t kDmubRegion4Base = 0x80000000u;
constexpr uint32_t kDmubRegion5Base = 0xa0000000u;
constexpr uint32_t kDmubAddrMask = 0x1fffffffu;
constexpr uint32_t kDmubWindowEnable = 0x80000000u;

struct DmubRegs {
    uint32_t cntl, scratch0;
    uint32_t inboxBase, inboxSize, inboxWptr, inboxRptr;
    uint32_t region4OffLo, region4OffHi, region4Top;
    uint32_t cw4Base, cw4Top, cw4OffLo, cw4OffHi;
};

enum class DmubAttach : uint32_t {
    Ok = 0,
    Dead = 1,         // a register read all ones
    NotEnabled = 2,   // DMCUB_ENABLE is clear
    NotReady = 3,     // the firmware does not say its mailbox is ready
    BadRing = 4,      // the size or the pointers of inbox1 are not those of a ring of 64-byte commands
    Busy = 5,         // a command is in flight
    NoWindow = 6,     // inbox1 is in no window that is switched on
    OutOfVram = 7,    // the window is not in the VRAM of the card
    NoHistory = 8,    // the slot before the write pointer does not hold a command the GOP sent (probe-side check)
};

// Where inbox1 is in VRAM, from the registers of the DMCUB. inbox1 is addressed in the address space of the
// firmware: region 4 starts at 0x80000000 and has an offset register and a top; the windows of region 3 (CW4
// is the one Linux uses) have a base, a top and an offset each. The offset registers hold the MC address.
inline DmubAttach resolveInbox(const DmubRegs &d, uint64_t vramMcBase, uint64_t vramBytes, uint64_t *vramOffset) {
    if (d.cntl == 0xffffffffu || d.inboxBase == 0xffffffffu || d.inboxSize == 0xffffffffu ||
        d.inboxWptr == 0xffffffffu || d.inboxRptr == 0xffffffffu) return DmubAttach::Dead;
    if (!(d.cntl & bit::kDmubEnable)) return DmubAttach::NotEnabled;
    if (!(d.scratch0 & bit::kDmubMailboxReady)) return DmubAttach::NotReady;
    const uint32_t size = d.inboxSize;
    if (size < 128u || size > 0x10000u || (size & 63u)) return DmubAttach::BadRing;
    if (d.inboxWptr >= size || d.inboxRptr >= size || (d.inboxWptr & 63u) || (d.inboxRptr & 63u)) return DmubAttach::BadRing;
    if (d.inboxWptr != d.inboxRptr) return DmubAttach::Busy;
    uint64_t mc = 0;
    if (d.inboxBase >= kDmubRegion4Base && d.inboxBase < kDmubRegion5Base) {
        if (!(d.region4Top & kDmubWindowEnable)) return DmubAttach::NoWindow;
        const uint32_t rel = d.inboxBase - kDmubRegion4Base;
        if (static_cast<uint64_t>(rel) + size - 1u > (d.region4Top & kDmubAddrMask)) return DmubAttach::NoWindow;
        mc = ((static_cast<uint64_t>(d.region4OffHi) << 32) | d.region4OffLo) + rel;
    } else if (d.inboxBase >= kDmubRegion3Base && d.inboxBase < kDmubRegion4Base) {
        if (!(d.cw4Top & kDmubWindowEnable)) return DmubAttach::NoWindow;
        const uint32_t a = d.inboxBase & kDmubAddrMask, lo = d.cw4Base & kDmubAddrMask, hi = d.cw4Top & kDmubAddrMask;
        if (a < lo || static_cast<uint64_t>(a) + size - 1u > hi) return DmubAttach::NoWindow;
        mc = ((static_cast<uint64_t>(d.cw4OffHi) << 32) | d.cw4OffLo) + (a - lo);
    } else {
        return DmubAttach::NoWindow;
    }
    if (mc < vramMcBase) return DmubAttach::OutOfVram;
    const uint64_t off = mc - vramMcBase;
    if (off >= vramBytes || size > vramBytes - off) return DmubAttach::OutOfVram;
    if (vramOffset) *vramOffset = off;
    return DmubAttach::Ok;
}

// DMUB_CMD__VBIOS / SET_PIXEL_CLOCK: struct set_pixel_clock_parameter_v1_7, 16 bytes, as it was sent and
// consumed on the card (miscinfo 0, CRTC 1, 8 bits per colour).
inline void buildSetPixelClockCmd(uint8_t cmd[64], const ActiveLink &link, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128u;                    // DMUB_CMD__VBIOS
    cmd[1] = 2u;                      // DMUB_CMD__VBIOS_SET_PIXEL_CLOCK
    cmd[3] = 16u;                     // payload bytes
    const uint32_t pixclk100Hz = pclkKhz * 10u;
    memcpy(cmd + 4, &pixclk100Hz, 4);
    cmd[4 + 4] = link.pllId;
    cmd[4 + 5] = link.encoderObjId;
    cmd[4 + 6] = link.digMode;        // ATOM_ENCODER_MODE_HDMI 3, DVI 2
}

constexpr uint8_t kTransmitterDisable = 0u;   // ATOM_TRANSMITTER_ACTION_DISABLE
constexpr uint8_t kTransmitterEnable = 1u;    // ATOM_TRANSMITTER_ACTION_ENABLE

// DMUB_CMD__VBIOS / DIG1_TRANSMITTER_CONTROL: struct dmub_dig_transmitter_control_data_v1_7, 60 bytes, filled
// as Linux fills it and as it was consumed on the card. DISABLE names the connector and carries no lanes and
// no clock; ENABLE carries four lanes and the symbol clock (the pixel clock for TMDS at 8 bits) and leaves the
// connector zero. HPO_instance is (uint8_t)(0 - ENGINE_ID_HPO_0) for an output that is not HPO.
inline void buildTransmitterCmd(uint8_t cmd[64], const ActiveLink &link, uint8_t action, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128u;                    // DMUB_CMD__VBIOS
    cmd[1] = 1u;                      // DMUB_CMD__VBIOS_DIG1_TRANSMITTER_CONTROL
    cmd[3] = 60u;                     // payload bytes
    const bool enable = action == kTransmitterEnable;
    const uint32_t symclk10k = enable ? pclkKhz / 10u : 0u;
    cmd[4 + 0] = link.phyId;
    cmd[4 + 1] = action;
    cmd[4 + 2] = link.digMode;
    cmd[4 + 3] = enable ? 4u : 0u;
    memcpy(cmd + 4 + 4, &symclk10k, 4);
    cmd[4 + 8] = static_cast<uint8_t>(link.hpdSel + 1u);   // 1 is HPD1
    cmd[4 + 9] = link.feMask;
    cmd[4 + 10] = enable ? 0u : link.connectorObjId;
    cmd[4 + 11] = 0xf6u;
}

// One transaction of the I2C engine (DC_I2C_TRANSACTIONn): start, stop on a NACK, `count` data bytes, a stop
// after the last transaction.
inline uint32_t i2cTransaction(bool read, bool stop, uint32_t count) {
    return (read ? 1u : 0u) | (1u << 8) | (1u << 12) | (stop ? (1u << 13) : 0u) | ((count & 0x3ffu) << 16);
}

// HDMI 2.0 / 2.1 SCDC register addresses (7-bit I2C slave 0x54: write 0xA8, read 0xA9).
namespace scdc {
constexpr uint8_t kI2cAddr7 = 0x54u;
constexpr uint8_t kSinkVersion = 0x01u;
constexpr uint8_t kSourceVersion = 0x02u;
constexpr uint8_t kUpdate0 = 0x10u;
constexpr uint8_t kTmdsConfig = 0x20u;
constexpr uint8_t kScramblerStatus = 0x21u;
constexpr uint8_t kConfig0 = 0x30u;
constexpr uint8_t kConfig1 = 0x31u;
constexpr uint8_t kSourceTestReq = 0x35u;
constexpr uint8_t kStatusFlags0 = 0x40u;
constexpr uint8_t kLtpReq = 0x41u;

constexpr uint8_t kUpdate0FrlStart = 1u << 4;
constexpr uint8_t kUpdate0FltUpdate = 1u << 5;
constexpr uint8_t kTmdsScramblingEn = 1u << 0;
constexpr uint8_t kTmdsClockRatio40 = 1u << 1;
constexpr uint8_t kStatusClockDetected = 1u << 0;
constexpr uint8_t kStatusCh0Locked = 1u << 1;
constexpr uint8_t kStatusCh1Locked = 1u << 2;
constexpr uint8_t kStatusCh2Locked = 1u << 3;
constexpr uint8_t kStatusFltReady = 1u << 6;
constexpr uint8_t kTestReqFltNoTimeout = 1u << 5;

// A new FLT_UPDATE during LTS:P invalidates the preceding training pass.
template <typename Read, typename Write, typename Delay>
bool waitForFrlStart(unsigned polls, Read read, Write write, Delay delay) {
    for (unsigned p = 0; p < polls; p++) {
        delay();
        uint8_t update = 0;
        if (!read(kUpdate0, &update)) continue;
        if (update & kUpdate0FltUpdate) return false;
        if (update & kUpdate0FrlStart) return write(kUpdate0, kUpdate0FrlStart);
    }
    return false;
}

template <typename Read, typename Write>
bool configureTmds(uint8_t config, bool leavingFrl, Read read, Write write) {
    uint8_t frl = 0;
    if ((leavingFrl || (read(kConfig1, &frl) && (frl & 0x0fu))) && !write(kConfig1, 0u))
        return false;
    uint8_t update = 0;
    if (read(kUpdate0, &update)) {
        const uint8_t stale = update & (kUpdate0FltUpdate | kUpdate0FrlStart);
        if (stale) write(kUpdate0, stale);
    }
    uint8_t sinkVersion = 0;
    if (read(kSinkVersion, &sinkVersion) && sinkVersion == 1u) write(kSourceVersion, 1u);
    return write(kTmdsConfig, config);
}
} // namespace scdc

inline bool hdmiNeedsHighTmdsClockRatio(const ActiveLink &link, uint32_t pclkKhz) {
    return link.type == LinkType::Hdmi && pclkKhz > kTmdsNoScrambleMaxKhz;
}

inline bool hdmiNeedsScrambling(const ActiveLink &link, uint32_t pclkKhz) {
    if (link.type != LinkType::Hdmi || !link.hdmiScdcPresent || !link.hdmiScdcAllowed) return false;
    return pclkKhz > kTmdsNoScrambleMaxKhz || link.hdmiLte340Scramble;
}

inline uint8_t scdcTmdsConfigByte(const ActiveLink &link, uint32_t pclkKhz) {
    if (hdmiNeedsHighTmdsClockRatio(link, pclkKhz)) return scdc::kTmdsScramblingEn | scdc::kTmdsClockRatio40;
    if (hdmiNeedsScrambling(link, pclkKhz)) return scdc::kTmdsScramblingEn;
    return 0u;
}

// Compute DIGn_HDMI_CONTROL for an HDMI 1.4/2.0 TMDS mode: only toggle
// HDMI_DATA_SCRAMBLE_EN (bit 1) and HDMI_CLOCK_CHANNEL_RATE (bit 2), leaving
// GOP's packet/keepout/null-packet bits untouched so HDMI 1.4 framing stays exact.
inline uint32_t computeHdmiControlReg(uint32_t currentHdmiControl, bool scramble, bool highClockRatio) {
    uint32_t v = currentHdmiControl & ~(bit::kHdmiDataScrambleEn | bit::kHdmiClockChannelRate);
    if (scramble) v |= bit::kHdmiDataScrambleEn;
    if (highClockRatio) v |= bit::kHdmiClockChannelRate;
    return v;
}

// HDMI 2.1 FRL link parameters, DMUB transmitter command, and SCDC link training
// state machine (follows Linux link_hdmi_frl.c & dcn30_hpo_frl_link_encoder.c;
// opt-in via rednavi_navi33_hdmi_frl=1, unverified on hardware).
constexpr uint8_t kDigModeHdmiFrl = 4u;

inline uint8_t frlLanesForRate(uint8_t frlRate) {
    if (frlRate == 1u || frlRate == 2u) return 3u;
    if (frlRate >= 3u && frlRate <= 6u) return 4u;
    return 0u;
}

inline uint32_t frlSymclkKhzForRate(uint8_t frlRate) {
    switch (frlRate) {
    case 1u: return 166667u;
    case 2u:
    case 3u: return 333333u;
    case 4u: return 444444u;
    case 5u: return 555555u;
    case 6u: return 666667u;
    default: return 0u;
    }
}

inline uint32_t frlRateGbpsPerLane(uint8_t frlRate) {
    switch (frlRate) {
    case 1u: return 3u;
    case 2u:
    case 3u: return 6u;
    case 4u: return 8u;
    case 5u: return 10u;
    case 6u: return 12u;
    default: return 0u;
    }
}

inline void buildFrlTransmitterCmd(uint8_t cmd[64], const ActiveLink &link, uint8_t action, uint8_t frlRate) {
    memset(cmd, 0, 64);
    cmd[0] = 128u;                    // DMUB_CMD__VBIOS
    cmd[1] = 1u;                      // DMUB_CMD__VBIOS_DIG1_TRANSMITTER_CONTROL
    cmd[3] = 60u;                     // payload bytes
    const bool enable = action == kTransmitterEnable;
    const uint32_t symclk10k = enable ? (frlSymclkKhzForRate(frlRate) / 10u) : 0u;
    cmd[4 + 0] = link.phyId;
    cmd[4 + 1] = action;
    cmd[4 + 2] = kDigModeHdmiFrl;
    cmd[4 + 3] = enable ? frlLanesForRate(frlRate) : 0u;
    memcpy(cmd + 4 + 4, &symclk10k, 4);
    cmd[4 + 8] = static_cast<uint8_t>(link.hpdSel + 1u);
    cmd[4 + 9] = link.feMask;
    cmd[4 + 10] = enable ? 0u : link.connectorObjId;
    cmd[4 + 11] = 0u;                 // ENGINE_ID_HPO_0 - ENGINE_ID_HPO_0
}

enum class FrlLtAction : uint8_t {
    Pass = 0,
    SetPatterns = 1,
    LowerRate = 2,
    NextFfe = 3,
    Wait = 4,
};

struct FrlLtDecision {
    FrlLtAction action {FrlLtAction::Wait};
    uint8_t req[4] {};        // raw SCDC LTP requests (0..15)
    uint8_t hwPattern[4] {};  // DCN HDMI_FRL_ENC_CONFIG lane patterns (0..7)
};

inline FrlLtDecision frlEvalLtpRequest(uint8_t ltpByte0, uint8_t ltpByte1, uint8_t lanes, bool fltNoTimeout = false) {
    FrlLtDecision d {};
    d.req[0] = static_cast<uint8_t>(ltpByte0 & 0x0fu);
    d.req[1] = static_cast<uint8_t>((ltpByte0 >> 4) & 0x0fu);
    d.req[2] = static_cast<uint8_t>(ltpByte1 & 0x0fu);
    d.req[3] = lanes >= 4u ? static_cast<uint8_t>((ltpByte1 >> 4) & 0x0fu) : 0u;
    const uint8_t active = lanes >= 4u ? 4u : 3u;
    if (!fltNoTimeout) {
        for (uint8_t i = 0; i < active; i++) {
            if (d.req[i] == 0x03u) { d.action = FrlLtAction::Wait; return d; }
        }
    }
    bool allZero = true;
    for (uint8_t i = 0; i < active; i++) {
        if (d.req[i] != 0u) allZero = false;
        if (d.req[i] == 0x0fu) { d.action = FrlLtAction::LowerRate; return d; }
    }
    if (allZero) { d.action = FrlLtAction::Pass; return d; }
    for (uint8_t i = 0; i < active; i++) {
        if (d.req[i] == 0x0eu) { d.action = FrlLtAction::NextFfe; return d; }
    }
    d.action = FrlLtAction::SetPatterns;
    for (uint8_t i = 0; i < active; i++) {
        d.hwPattern[i] = (d.req[i] >= 1u && d.req[i] <= 8u) ? static_cast<uint8_t>(d.req[i] - 1u) : 0u;
    }
    return d;
}

inline uint32_t packFrlEncConfig(uint8_t lanes, bool trainingEnable, const uint8_t hwPattern[4]) {
    uint32_t v = (lanes >= 4u ? bit::kHpoFrlLaneCount4 : 0u) |
                 (trainingEnable ? bit::kHpoFrlTrainingEnable : 0u);
    v |= (static_cast<uint32_t>(hwPattern[0] & 0x0fu) << 16);
    v |= (static_cast<uint32_t>(hwPattern[1] & 0x0fu) << 20);
    v |= (static_cast<uint32_t>(hwPattern[2] & 0x0fu) << 24);
    v |= (static_cast<uint32_t>(hwPattern[3] & 0x0fu) << 28);
    return v;
}

struct FrlBorrowParams {
    uint16_t hActive {0};
    uint16_t hBlank {0};
    uint16_t hcActiveTarget {0};
    uint16_t hcBlankTarget {0};
    uint8_t borrowMode {0};   // 0=NONE, 1=FROM_ACTIVE, 2=FROM_BLANK
};

// Integer-only uncompressed 8-bpc RGB tribyte / borrow parameters for HPO HDMI
// tribyte encoder (HDMI_TB_ENC_H_ACTIVE_BLANK / HC_ACTIVE_BLANK / MODE).
inline FrlBorrowParams computeFrlBorrowParams(const rn_mode &m, uint8_t frlRate) {
    FrlBorrowParams p {};
    p.hActive = m.hactive;
    p.hBlank = m.htotal > m.hactive ? static_cast<uint16_t>(m.htotal - m.hactive) : 0u;
    const uint32_t lanes = frlLanesForRate(frlRate);
    const uint32_t gbps = frlRateGbpsPerLane(frlRate);
    if (!lanes || !gbps || !m.pclk_khz || !m.htotal) return p;
    // Net FRL character rate across all lanes (16b/18b + ~2.2% framing overhead):
    // chars_per_sec ~= lanes * gbps * 1e9 / 18 * 0.978 -> in kHz: lanes * gbps * 54333.
    const uint64_t netCharKhz = static_cast<uint64_t>(lanes) * gbps * 54333ull;
    const uint64_t cFrlLine = (netCharKhz * m.htotal) / m.pclk_khz;
    const uint64_t cFrlActive = (cFrlLine * p.hActive) / m.htotal;
    // 8-bpc RGB active line needs 1.5 FRL characters per pixel (3 bytes / 2 bytes per FRL char).
    const uint64_t activeNeedChars = (static_cast<uint64_t>(p.hActive) * 3ull + 1ull) / 2ull;
    if (activeNeedChars <= cFrlActive) {
        p.borrowMode = 0u;
    } else {
        p.borrowMode = 2u; // borrow from horizontal blanking
    }
    return p;
}

// Hot-Plug Detect (HPD) status decoding and software debounce state machine.
inline bool hpdSenseConnected(uint32_t intStatus) {
    if (intStatus == 0xffffffffu) return false;
    return (intStatus & (bit::kHpdSense | bit::kHpdSenseDelayed)) != 0u;
}

enum class HpdEvent : uint8_t {
    None = 0,
    Plugged = 1,
    Unplugged = 2,
};

struct HpdPortState {
    bool initialized {false};
    bool stableConnected {false};
    bool lastRawConnected {false};
    uint8_t debounceCount {0};
    uint32_t plugCount {0};
    uint32_t unplugCount {0};
};

inline HpdEvent hpdPollSample(HpdPortState &st, bool rawConnected, uint8_t threshold = 2u) {
    if (threshold == 0u) threshold = 1u;
    if (!st.initialized) {
        st.initialized = true;
        st.stableConnected = rawConnected;
        st.lastRawConnected = rawConnected;
        st.debounceCount = 0u;
        return HpdEvent::None;
    }
    if (rawConnected == st.stableConnected) {
        st.lastRawConnected = rawConnected;
        st.debounceCount = 0u;
        return HpdEvent::None;
    }
    if (rawConnected == st.lastRawConnected) {
        if (st.debounceCount < 255u) st.debounceCount++;
    } else {
        st.lastRawConnected = rawConnected;
        st.debounceCount = 1u;
    }
    if (st.debounceCount >= threshold) {
        st.stableConnected = rawConnected;
        st.debounceCount = 0u;
        if (rawConnected) {
            st.plugCount++;
            return HpdEvent::Plugged;
        }
        st.unplugCount++;
        return HpdEvent::Unplugged;
    }
    return HpdEvent::None;
}

// The I2C line of the connector, from what the GOP left: the line it selected last when that line has a
// prescale, else the only line that has one. 0xff when that does not name a line.
inline uint8_t pickDdcLine(uint32_t control, const uint32_t speed[5]) {
    const uint32_t sel = (control >> 8) & 7u;
    if (control != 0xffffffffu && sel < 5u && speed[sel] != 0xffffffffu && (speed[sel] >> 16)) return static_cast<uint8_t>(sel);
    uint8_t found = 0xff;
    for (uint8_t i = 0; i < 5; i++) {
        if (speed[i] == 0xffffffffu || !(speed[i] >> 16)) continue;
        if (found != 0xff) return 0xff;
        found = i;
    }
    return found;
}

// Why the mode change of this card is or is not available.
enum class Reason : uint32_t {
    Ok = 0,
    NotAsked = 1,        // boot-arg rednavi_navi33_modeset=1 is missing
    NoLink = 2,          // no lit output was found
    DisplayPort = 3,     // the output is DisplayPort
    TimingDisagrees = 4, // the timing of the pipe could not be decoded or the picture is scaled
    NoDmub = 5,          // the mailbox of the DMCUB was not found
    Guard = 6,           // the last attempt never finished: nvram rednavi-modeset-guard says armed
    NoDdc = 7,           // no I2C line could be told from the registers
    NoEdid = 8,          // the EDID could not be read or is not valid
    UnsupportedRoute = 9, // another transport or stream encoder, or no unique route
    RestoreFailed = 10,   // the last switch failed and the previous mode could not be restored
    NoDpAux = 11,         // no unique AUX route for the connected DP sink
    NoDpLink = 12,        // the DP link does not have a supported trained configuration
    NoDpClock = 13,       // the boot scanout does not use the supported DP DTO and SDR stream
};

// Pure DCN 3.2.1 10-bit wire output register values (OPP FMT + HDMI GCP/DeepColor + DP MSA MISC0).
struct DeepColorRegs {
    bool is10Bit {false};
    uint32_t surfacePixelFormat {8u}; // 8 = ARGB8888, 10 = ARGB2101010
    uint32_t fmtBitDepthControl {0u};
    uint32_t hdmiControl {0u};
    uint32_t hdmiVbiPacketControl {0u};
    uint32_t hdmiGc {0u};
    uint32_t dpMsaColorimetry {0u};
};

inline DeepColorRegs computeDeepColorRegs(bool enable10Bit,
                                          uint32_t curFmtBitDepth,
                                          uint32_t curHdmiControl,
                                          uint32_t curHdmiVbiPacketControl,
                                          uint32_t curHdmiGc,
                                          uint32_t curDpMsaColorimetry) {
    DeepColorRegs r {};
    r.is10Bit = enable10Bit;
    r.surfacePixelFormat = enable10Bit ? 10u : 8u;

    // FMT: keep clean truncation at target bpc (disable spatial/temporal dither when 10bpc).
    uint32_t fmt = curFmtBitDepth & ~(bit::kFmtTruncateEn | bit::kFmtTruncateDepthMask |
                                      bit::kFmtSpatialDitherEn | (1u << 16));
    fmt |= bit::kFmtTruncateEn | (enable10Bit ? bit::kFmtTruncateDepth10bpc : bit::kFmtTruncateDepth8bpc);
    r.fmtBitDepthControl = fmt;

    // HDMI: enable 30-bit Deep Color + General Control Packet (GCP) for 10bpc; clear for 8bpc.
    uint32_t hc = curHdmiControl & ~(bit::kHdmiDeepColorEnable | bit::kHdmiDeepColorDepthMask);
    if (enable10Bit) hc |= bit::kHdmiDeepColorEnable | bit::kHdmiDeepColorDepth30;
    else hc |= bit::kHdmiDeepColorDepth24;
    r.hdmiControl = hc;

    uint32_t vbi = curHdmiVbiPacketControl;
    if (enable10Bit) vbi |= bit::kHdmiGcSend | bit::kHdmiGcCont;
    else vbi &= ~(bit::kHdmiGcSend | bit::kHdmiGcCont);
    r.hdmiVbiPacketControl = vbi;
    r.hdmiGc = enable10Bit ? (curHdmiGc | bit::kHdmiGcDefaultPhase) : (curHdmiGc & ~bit::kHdmiGcDefaultPhase);

    // DisplayPort MSA MISC0 bits 7:5: 001 = 8bpc, 010 = 10bpc.
    r.dpMsaColorimetry = (curDpMsaColorimetry & ~bit::kDpMsaMisc0BpcMask) |
                         (enable10Bit ? bit::kDpMsaMisc0Bpc10 : bit::kDpMsaMisc0Bpc8);
    return r;
}

} // namespace modeset
} // namespace rn_navi33

#endif
