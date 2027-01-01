// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "smu13.h"

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/ktime.h>

namespace {

// Waits for the response register to become non-zero. Returns 0 on timeout.
u32 pollResponse(struct rn_device *adev, unsigned long timeout_us) {
    ktime_t start = ktime_get();
    for (;;) {
        u32 r = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
        if (r) return r;
        if (ktime_us_delta(ktime_get(), start) >= (s64)timeout_us) return 0;
        udelay(2);
    }
}

int decode(u32 resp) {
    switch (resp) {
    case PPSMC_Result_OK: return 0;
    case PPSMC_Result_Failed: return -EREMOTEIO;
    case PPSMC_Result_UnknownCmd: return -EOPNOTSUPP;
    case PPSMC_Result_CmdRejectedPrereq: return -EAGAIN;
    case PPSMC_Result_CmdRejectedBusy: return -EBUSY;
    default: return -EREMOTEIO;
    }
}

}

extern "C" int rn_smu13_send(struct rn_device *adev, u32 msg, u32 arg, u32 *out, u32 *resp, unsigned long timeout_us) {
    // The previous message has to be finished before the response register can be reused.
    u32 r = pollResponse(adev, timeout_us);
    if (!r) { if (resp) *resp = 0; return -ETIMEDOUT; }

    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90, 0);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82, arg);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_66, msg);

    r = pollResponse(adev, timeout_us);
    if (resp) *resp = r;
    if (!r) return -ETIMEDOUT;
    int rc = decode(r);
    if (rc == 0 && out) *out = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82);
    return rc;
}

extern "C" int rn_smu13_dal_send(struct rn_device *adev, u32 msg, u32 arg, u32 *out, u32 *resp) {
    const auto wait = [adev](unsigned ms) {
        for (unsigned i = 0; i < 100; i++) { if (u32 r = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_52)) return r; udelay(2); }
        for (unsigned i = 0; i < ms; i++) { if (u32 r = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_52)) return r; msleep(1); }
        return (u32)RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_52);
    };
    wait(20);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_52, 0);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_51, arg);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_74, msg);
    const u32 r = wait(500);
    if (resp) *resp = r;
    if (!r) return -ETIMEDOUT;
    const int rc = decode(r);
    if (rc == 0 && out) *out = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_51);
    return rc;
}

extern "C" int rn_smu13_read_metrics(struct rn_device *adev, u64 tableVramOff, struct rn_smu13_metrics *out) {
    const int rc = rn_smu13_send(adev, PPSMC_MSG_TransferTableSmu2Dram, SMU13_TABLE_SMU_METRICS, nullptr, nullptr, 100000);
    if (rc) return rc;
    // Copy raw bytes instead of aliasing adjacent 16-bit fields through u32*.
    for (u32 off = 0; off < sizeof(*out); off += 4) {
        const u32 word = rn_vram_rd32(adev, tableVramOff + off);
        __builtin_memcpy(reinterpret_cast<u8 *>(out) + off, &word, sizeof(word));
    }
    return 0;
}

extern "C" int rn_smu13_read_od_table(struct rn_device *adev, u64 tableVramOff, struct rn_smu13_0_7_od_table *out) {
    if (!adev || !out) return -EINVAL;
    const int rc = rn_smu13_send(adev, PPSMC_MSG_TransferTableSmu2Dram, SMU13_TABLE_OVERDRIVE, nullptr, nullptr, 100000);
    if (rc) return rc;
    for (u32 off = 0; off < sizeof(*out); off += 4) {
        const u32 word = rn_vram_rd32(adev, tableVramOff + off);
        __builtin_memcpy(reinterpret_cast<u8 *>(out) + off, &word, sizeof(word));
    }
    return 0;
}

extern "C" int rn_smu13_write_od_table(struct rn_device *adev, u64 tableVramOff, const struct rn_smu13_0_7_od_table *in) {
    if (!adev || !in) return -EINVAL;
    for (u32 off = 0; off < sizeof(*in); off += 4) {
        u32 word = 0;
        __builtin_memcpy(&word, reinterpret_cast<const u8 *>(in) + off, sizeof(word));
        rn_vram_wr32(adev, tableVramOff + off, word);
    }
    (void)rn_vram_rd32(adev, tableVramOff);  // flush posted VRAM writes before SMU DMA read
    return rn_smu13_send(adev, PPSMC_MSG_TransferTableDram2Smu, SMU13_TABLE_OVERDRIVE, nullptr, nullptr, 100000);
}
