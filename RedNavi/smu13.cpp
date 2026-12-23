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
    u32 *w = reinterpret_cast<u32 *>(out);
    for (u32 i = 0; i < sizeof(*out) / 4; i++) w[i] = rn_vram_rd32(adev, tableVramOff + i * 4);
    return 0;
}
