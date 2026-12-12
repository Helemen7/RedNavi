// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Policy of the opt-in ASIC reset (boot-arg rednavi_reset=1), kept free of kernel types so that it runs in the host tests (tests/host/hang_recovery_test.cpp).
// The queue-level reset (rn_compute_queue_reset, rn_gfx_queue_reset) is tried first; this file decides what happens when it fails, and what a reset has to
// wait for before the card counts as back.
//
// What Linux does on this ASIC (drivers/gpu/drm/amd/amdgpu/soc21.c, amdgpu_device.c, pm/swsmu/smu13/smu_v13_0_0_ppt.c, checked against master on 2026-12-12):
//   soc21_asic_reset_method(): MP1 13.0.0, 13.0.7 and 13.0.10 always use AMD_RESET_METHOD_MODE1 (BACO is only the default for MP1 versions not listed there,
//   and soc21_asic_reset() never reaches it on these three). So there is no BACO path here.
//   amdgpu_device_mode1_reset(): clear bus master, ask the SMU (amdgpu_dpm_mode1_reset), restore the PCI config space, wait for the PSP bootloader, then
//   wait for RCC_CONFIG_MEMSIZE to stop reading 0xffffffff.
//   smu_v13_0_0_mode1_reset(): on MP1 13.0.0 and 13.0.10 the request goes through the SMU *debug* mailbox (DEBUGSMC_MSG_Mode1Reset = 2, parameter
//   0 or, with a RAS fatal error pending, 1 << 16), then 500 ms of waiting with no register access. Other 13.0.x versions use PPSMC_MSG_Mode1Reset through
//   the normal mailbox; that path is not ported (no card here to check it on), so those versions get no method.
#ifndef REDNAVI_HANG_RECOVERY_H
#define REDNAVI_HANG_RECOVERY_H

#include <stdint.h>

namespace rn_hang {

enum class Method : uint8_t {
    None = 0,
    Mode1Debug,      // DEBUGSMC_MSG_Mode1Reset through C2PMSG_53/75/54 (MP1 13.0.0, 13.0.10)
};

// soc21_asic_reset_method() restricted to the MP1 versions whose reset request is ported. Anything else gets no method: this is not a guess at other ASICs.
// Only 13.0.10 (the RX 7800 XT) is the card of this project; 13.0.0 is listed because Linux handles it in the same function.
inline Method pickMethod(uint8_t major, uint8_t minor, uint8_t rev) {
    if (major == 13 && minor == 0 && (rev == 0 || rev == 10)) return Method::Mode1Debug;
    return Method::None;
}

// SMU13_MODE1_RESET_WAIT_TIME_IN_MS (smu_v13_0.h): no register access for this long after the request.
constexpr uint32_t kMode1WaitMs = 500;
// How long the card gets to answer reads again and to bring the PSP bootloader back. 5 s is a margin chosen here, not a measurement and not Linux's value.
constexpr uint32_t kComeBackMs = 5000;

constexpr uint32_t kPspBootloaderReady = 0x80000000u;   // MP0 C2PMSG_35 once the bootloader waits for the next command (RedNavi's kRNPspBlReady)

// Dwords of the PCI configuration header that pci_save_state() keeps and the reset may clear, in the order they are written back (BARs, ROM and the
// interrupt line first, the command register last so that decoding is only switched on once the BARs are back).
constexpr uint8_t kCfgRestore[] = {0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x30, 0x3c};

// Where a reset is. Published as "reset-stage" so that a hang inside a stage is visible in ioreg.
enum class Stage : uint8_t {
    Idle = 0,
    Refused,         // not attempted: see the verdict
    SavePci,
    SmuRequest,
    Wait,            // the 500 ms with no register access
    RestorePci,
    WaitAsic,        // memory size and PSP bootloader
    ReloadFirmware,  // PSP chain, ring, TOC, TMR, SMU firmware, GC firmware and RLC autoload
    Done,            // firmware is back; engines, memory hub, rings and display are not (the card stays "lost" until reboot)
    Failed,
};

inline const char *stageName(Stage s) {
    switch (s) {
    case Stage::Idle: return "idle";
    case Stage::Refused: return "refused";
    case Stage::SavePci: return "save-pci";
    case Stage::SmuRequest: return "smu-request";
    case Stage::Wait: return "wait-no-mmio";
    case Stage::RestorePci: return "restore-pci";
    case Stage::WaitAsic: return "wait-asic";
    case Stage::ReloadFirmware: return "reload-firmware";
    case Stage::Done: return "done-engines-down";
    case Stage::Failed: return "failed";
    }
    return "?";
}

enum class Verdict : uint8_t {
    Escalate,        // go on with the ASIC reset
    QueueResetWorked,
    NotEnabled,      // rednavi_reset is not 1
    NoMethod,        // no reset method known for this MP1 version
    AlreadyLost,     // a reset ran before: the engines are down and nothing would be gained
    LimitReached,    // too many resets this boot
};

struct State {
    bool enabled;            // rednavi_reset=1
    Method method;
    bool lost;               // an ASIC reset already ran since boot
    uint32_t resetsDone;
    uint32_t maxResets;      // per boot; the engines are not brought back after a reset, so 1 is all that makes sense today
};

// Called with the result of a queue-level reset (0: the queue was reset and mapped again). Only a failed queue reset can lead to an ASIC reset, and only
// when asked for: with the boot-arg unset the verdict is never Escalate and the behaviour is the one without this file.
inline Verdict decide(const State &s, int queueResetRc) {
    if (queueResetRc == 0) return Verdict::QueueResetWorked;
    if (!s.enabled) return Verdict::NotEnabled;
    if (s.method == Method::None) return Verdict::NoMethod;
    if (s.lost) return Verdict::AlreadyLost;
    if (s.resetsDone >= s.maxResets) return Verdict::LimitReached;
    return Verdict::Escalate;
}

enum class Outcome : uint8_t {
    Back,
    MemsizeTimeout,  // reads keep returning 0xffffffff
    PspTimeout,      // the bootloader never reported ready
    NotReset,        // the card answers and the bootloader is ready, but the secure OS (MP0 C2PMSG_81) still reads nonzero: the request was ignored
};

// Waits for the card after the reset. rdMemsize reads RCC_CONFIG_MEMSIZE, rdPsp reads MP0 C2PMSG_35, rdSos reads MP0 C2PMSG_81 (the secure OS sign of life, nonzero
// while it runs; a caller that did not see it running before the reset passes a reader that returns 0), sleepMs sleeps one millisecond. Linux checks the
// bootloader first and the memory size second; reads of a card that is still in reset return 0xffffffff, which is not 0x80000000, so either order works.
// The secure OS check is not in Linux: it tells a card that went through a reset from one that never saw the request (the SMU message is posted and not answered).
template <class RdMem, class RdPsp, class RdSos, class Sleep>
inline Outcome waitForAsic(RdMem rdMemsize, RdPsp rdPsp, RdSos rdSos, Sleep sleepMs, uint32_t timeoutMs, uint32_t *waitedMs = nullptr) {
    uint32_t ms = 0;
    bool memOk = false, pspOk = false;
    for (; ms < timeoutMs; ms++) {
        if (!memOk && rdMemsize() != 0xffffffffu) memOk = true;
        pspOk = memOk && rdPsp() == kPspBootloaderReady;
        if (pspOk && rdSos() == 0) break;
        sleepMs();
    }
    if (waitedMs) *waitedMs = ms;
    if (ms < timeoutMs) return Outcome::Back;
    return !memOk ? Outcome::MemsizeTimeout : !pspOk ? Outcome::PspTimeout : Outcome::NotReset;
}

inline const char *outcomeName(Outcome o) {
    switch (o) {
    case Outcome::Back: return "back";
    case Outcome::MemsizeTimeout: return "no-answer";
    case Outcome::PspTimeout: return "no-psp-bootloader";
    case Outcome::NotReset: return "not-reset";
    }
    return "?";
}

}   // namespace rn_hang

#endif
