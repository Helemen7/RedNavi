// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// SMU 13.0.x message interface (MP1 mailbox), written against the compat layer so it can move into a ported
// amdgpu smu_v13_0 later. Protocol and message numbers: Linux drivers/gpu/drm/amd/pm/swsmu (smu_cmn.c,
// pmfw_if/smu_v13_0_0_ppsmc.h; SMU 13.0.10 uses the smu_v13_0_0 tables).
#ifndef REDNAVI_SMU13_H
#define REDNAVI_SMU13_H

#include <amd/rn_device.h>

#define PPSMC_MSG_TestMessage 0x1
#define PPSMC_MSG_GetSmuVersion 0x2
#define PPSMC_MSG_GetDriverIfVersion 0x3
#define PPSMC_MSG_SetAllowedFeaturesMaskLow 0x4
#define PPSMC_MSG_SetAllowedFeaturesMaskHigh 0x5
#define PPSMC_MSG_EnableAllSmuFeatures 0x6
#define PPSMC_MSG_EnableSmuFeaturesLow 0x8
#define PPSMC_MSG_DisableSmuFeaturesLow 0xA
#define PPSMC_MSG_DisableSmuFeaturesHigh 0xB
#define PPSMC_MSG_SetDriverDramAddrHigh 0xE
#define PPSMC_MSG_SetDriverDramAddrLow 0xF
#define PPSMC_MSG_SetToolsDramAddrHigh 0x10
#define PPSMC_MSG_SetToolsDramAddrLow 0x11
#define PPSMC_MSG_RunDcBtc 0x36
#define PPSMC_MSG_TransferTableSmu2Dram 0x12
#define PPSMC_MSG_TransferTableDram2Smu 0x13
#define PPSMC_MSG_GetMinDpmFreq 0x1D          // smu_v13_0_7_ppsmc.h
#define PPSMC_MSG_GetMaxDpmFreq 0x1E
#define PPSMC_MSG_GetDpmFreqByIndex 0x1F
#define PPSMC_MSG_NotifyPowerSource 0x35
#define PPSMC_MSG_SetSoftMinByFreq 0x19      // smu_v13_0_0_ppsmc.h; argument (PPCLK_e << 16) | MHz
#define PPSMC_MSG_SetSoftMaxByFreq 0x1A
#define PPSMC_MSG_SetHardMinByFreq 0x1B
#define PPSMC_MSG_SetHardMaxByFreq 0x1C
#define PPSMC_MSG_AllowGfxOff 0x28
#define PPSMC_MSG_DisallowGfxOff 0x29
#define PPSMC_MSG_PowerUpVcn 0x2A
#define PPSMC_MSG_PowerDownVcn 0x2B
#define PPSMC_MSG_PrepareMp1ForUnload 0x2E
#define PPSMC_MSG_Mode1Reset 0x2F
#define PPSMC_MSG_SetPptLimit 0x32
#define PPSMC_MSG_GetPptLimit 0x33
#define PPSMC_MSG_GetRunningSmuFeaturesLow 0xC
#define PPSMC_MSG_GetRunningSmuFeaturesHigh 0xD

#define PPSMC_Result_OK 0x1
#define PPSMC_Result_Failed 0xFF
#define PPSMC_Result_UnknownCmd 0xFE
#define PPSMC_Result_CmdRejectedPrereq 0xFD
#define PPSMC_Result_CmdRejectedBusy 0xFC

// Register offsets from the Linux headers (dwords, MP1 base index 0).
#define mmMP1_SMN_C2PMSG_66 0x0282
#define mmMP1_SMN_C2PMSG_66_BASE_IDX 0
#define mmMP1_SMN_C2PMSG_82 0x0292
#define mmMP1_SMN_C2PMSG_82_BASE_IDX 0
#define mmMP1_SMN_C2PMSG_90 0x029a
#define mmMP1_SMN_C2PMSG_90_BASE_IDX 0

// THM 13.0.x fan duty registers (Linux thm_13_0_2_offset.h / thm_13_0_2_sh_mask.h, dwords, THM base index 0).
#define regCG_FDO_CTRL0 0x008b
#define regCG_FDO_CTRL0_BASE_IDX 0
#define regCG_FDO_CTRL1 0x008c
#define regCG_FDO_CTRL1_BASE_IDX 0
#define regCG_FDO_CTRL2 0x008d
#define regCG_FDO_CTRL2_BASE_IDX 0
#define CG_FDO_CTRL0__FDO_STATIC_DUTY__SHIFT 0x0
#define CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK 0x000000FFu
#define CG_FDO_CTRL1__FMAX_DUTY100__SHIFT 0x0
#define CG_FDO_CTRL1__FMAX_DUTY100_MASK 0x000000FFu
#define CG_FDO_CTRL2__TMIN__SHIFT 0x0
#define CG_FDO_CTRL2__TMIN_MASK 0x000000FFu
#define CG_FDO_CTRL2__FDO_PWM_MODE__SHIFT 0xb
#define CG_FDO_CTRL2__FDO_PWM_MODE_MASK 0x00003800u
#define RN_FDO_PWM_MODE_STATIC 1u

#define SMU13_TABLE_SMU_METRICS 5           // smu13_driver_if_v13_0_0.h and v13_0_7.h
#define RN_SMU_DRIVER_TABLE_OFF 0x0C300000ull  // VRAM reserved between GART and MES

// The head of SmuMetrics_t (smu13_driver_if_v13_0_0.h, SMU 13.0.0 and 13.0.10), up to the fan speed. Clocks in MHz, power in W, temperatures in C, activity in percent.
// "PostDs" is the clock after deep sleep. Not yet compared with Linux on this card.
struct rn_smu13_metrics {
    u32 currClock[13];                       // PPCLK_COUNT; 0 GFX, 1 SOC, 2 UCLK, 3 FCLK
    u16 gfxclkTarget, gfxclkPreDs, gfxclkPostDs, fclkPreDs, fclkPostDs, uclkPreDs, uclkPostDs, vclk0, dclk0, vclk1, dclk1;
    u16 pcieBusy, dgpuWMax, padding;
    u32 metricsCounter;
    u16 voltage[5], current[5];              // SVI_PLANE_COUNT
    u16 gfxActivity, uclkActivity, vcn0Activity, vcn1Activity;
    u32 energy;
    u16 socketPower, boardPower;
    u16 temperature[13];                     // TEMP_COUNT; 0 edge, 1 hotspot, 4 memory
    u16 fanIntake;
    u8 pcieRate, pcieWidth, fanPwm, padding0;
    u16 fanRpm;
};
static_assert(sizeof(struct rn_smu13_metrics) == 156, "layout of SmuMetrics_t");

#ifdef __cplusplus
extern "C" {
#endif

// Sends one message and waits for the answer. Returns 0 and the answer argument in *out, or a negative errno:
// -ETIMEDOUT (no answer, or the previous message never completed, nothing was sent in that case),
// -EREMOTEIO (SMU failed the message), -EOPNOTSUPP (unknown command), -EBUSY / -EAGAIN (rejected).
// *resp gets the raw response register value when it is not NULL.
int rn_smu13_send(struct rn_device *adev, u32 msg, u32 arg, u32 *out, u32 *resp, unsigned long timeout_us);

// Asks the SMU for its metrics table and reads it from the driver table address (table_vram_offset in VRAM, the one given with SetDriverDramAddr). Not safe against another
// sender of messages at the same time.
int rn_smu13_read_metrics(struct rn_device *adev, u64 table_vram_offset, struct rn_smu13_metrics *out);

#ifdef __cplusplus
}
#endif

#endif
