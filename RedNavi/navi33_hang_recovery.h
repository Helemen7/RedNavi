// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host-testable Navi 33 GPU hang recovery policy, MES reset frame contract,
// and per-client guilty/innocent reset accounting (for AMDGPU_CTX_OP_QUERY_STATE2
// and Metal/Vulkan VK_ERROR_DEVICE_LOST recovery).
#ifndef REDNAVI_NAVI33_HANG_RECOVERY_H
#define REDNAVI_NAVI33_HANG_RECOVERY_H

#include <stdint.h>

namespace rn_navi33 { namespace hang_recovery {

enum class QueueKind : uint8_t {
    Compute = 0,
    Gfx = 1,
    Vcn = 2,
    Sdma = 3,
};

// Matches DRM AMDGPU_CTX_*_RESET values in amdgpu_drm.h.
constexpr uint32_t kResetNone = 0u;
constexpr uint32_t kResetGuilty = 1u;
constexpr uint32_t kResetInnocent = 2u;
constexpr uint32_t kResetUnknown = 3u;

enum class Step : uint8_t {
    Idle = 0,
    QuiesceSubmits,
    MesResetQueue,
    RemoveQueue,
    RebuildRingAndMqd,
    AddQueue,
    VerifyAlive,
    FlushTlbAndUntaint,
    SettleClientFences,
    Recovered,
    Failed,
};

struct ResetPlan {
    bool allowed = false;
    bool useMesReset = false;      // MES_SCH_API_RESET before REMOVE_QUEUE
    bool useVcnSoftReset = false;  // VCN4 FW_QUEUE_RING_RESET
    bool useSdmaReset = false;     // MES REMOVE_QUEUE + MQD rebuild + ADD_QUEUE for SDMA 6.0.2
    bool untaintVmids = false;     // untaint HW VMIDs + reclaim quarantined PT pages once verified alive
};

inline ResetPlan planReset(QueueKind kind, bool optInHangReset, bool mesAvailable,
                           bool vcnAvailable, bool sdmaAvailable = false) {
    ResetPlan p{};
    if (!optInHangReset) return p;
    if (kind == QueueKind::Vcn) {
        if (!vcnAvailable) return p;
        p.allowed = true;
        p.useVcnSoftReset = true;
        p.untaintVmids = false;
        return p;
    }
    if (kind == QueueKind::Sdma) {
        if (!mesAvailable || !sdmaAvailable) return p;
        p.allowed = true;
        p.useSdmaReset = true;
        p.untaintVmids = true;
        return p;
    }
    if (!mesAvailable) return p;
    p.allowed = true;
    p.useMesReset = true;
    p.untaintVmids = true;
    return p;
}

// SMU 13.0.7 ASIC reset message IDs (upstream smu_v13_0_7_ppsmc.h / RedNavi/smu13.h).
constexpr uint32_t kSmuMsgEnterBaco = 0x15u;
constexpr uint32_t kSmuMsgExitBaco = 0x16u;
constexpr uint32_t kSmuMsgMode1Reset = 0x2Fu;

enum class AsicResetMethod : uint8_t {
    None = 0,
    Mode1 = 1,
    Baco = 2,
};

struct AsicResetPlan {
    bool allowed = false;
    AsicResetMethod method = AsicResetMethod::None;
    bool requiresReinit = false;
    uint32_t smuEnterMsg = 0u;
    uint32_t smuExitMsg = 0u;
    uint32_t settleDelayMs = 0u;
};

// Opt-in full ASIC fallback reset (rednavi_navi33_asic_reset=1) when MES queue
// reset fails to unstick the GPU. Prefers Mode1 unless BACO is explicitly chosen.
inline AsicResetPlan planAsicFallback(bool optInAsicReset, bool mesFailed,
                                      bool smuReady, bool preferBaco) {
    AsicResetPlan p{};
    if (!optInAsicReset || !mesFailed || !smuReady) return p;
    p.allowed = true;
    p.requiresReinit = true;
    if (preferBaco) {
        p.method = AsicResetMethod::Baco;
        p.smuEnterMsg = kSmuMsgEnterBaco;
        p.smuExitMsg = kSmuMsgExitBaco;
        p.settleDelayMs = 20u;
    } else {
        p.method = AsicResetMethod::Mode1;
        p.smuEnterMsg = kSmuMsgMode1Reset;
        p.smuExitMsg = 0u;
        p.settleDelayMs = 500u; // Mode1 reset PCIe settle per amdgpu_asic_reset
    }
    return p;
}

// Per-client reset status bookkeeping across Compute/GFX/VCN/SDMA resets.
struct ClientResetState {
    uint32_t guiltyCount = 0u;
    uint32_t innocentCount = 0u;
    uint32_t lastResetFlags = kResetNone;
    uint64_t lastResetGeneration = 0ull;

    void recordReset(bool hadInFlightWork, uint64_t resetGen) {
        lastResetGeneration = resetGen;
        if (hadInFlightWork) {
            guiltyCount++;
            lastResetFlags = kResetGuilty;
        } else {
            innocentCount++;
            if (lastResetFlags != kResetGuilty) lastResetFlags = kResetInnocent;
        }
    }

    // Consume pending reset status once reported to userland (DRM QUERY_STATE2 semantics).
    uint32_t consumeResetStatus() {
        const uint32_t st = lastResetFlags;
        lastResetFlags = kResetNone;
        return st;
    }
};

// Bounded storm limiter: prevents infinite reset loops if hardware is permanently wedged.
struct StormGuard {
    static constexpr uint32_t kMaxConsecutiveFailures = 3u;
    static constexpr uint64_t kCooldownNs = 500ull * 1000000ull; // 500 ms minimum between resets

    uint32_t consecutiveFailures = 0u;
    uint32_t totalResets = 0u;
    uint64_t lastResetNs = 0ull;
    bool permanentlyWedged = false;

    bool canAttempt(uint64_t nowNs) const {
        if (permanentlyWedged) return false;
        if (lastResetNs != 0ull && nowNs >= lastResetNs && (nowNs - lastResetNs) < kCooldownNs)
            return false;
        return true;
    }

    void recordOutcome(bool succeeded, uint64_t nowNs) {
        lastResetNs = nowNs;
        if (succeeded) {
            consecutiveFailures = 0u;
            totalResets++;
        } else {
            consecutiveFailures++;
            if (consecutiveFailures >= kMaxConsecutiveFailures)
                permanentlyWedged = true;
        }
    }
};

}} // namespace rn_navi33::hang_recovery
#endif
