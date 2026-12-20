// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 DPMS sleep/wake state machine (host-testable, pure C++).
// Coordinates opt-in display blanking / OTG stop / transmitter disable on sleep
// and ordered wake restoration (transmitter -> OTG -> HUBP unblank -> cursor/gamma/VBL).
#ifndef REDNAVI_NAVI33_DCN_DPMS_H
#define REDNAVI_NAVI33_DCN_DPMS_H

#include <stdint.h>

namespace rn_navi33 {
namespace dcn_dpms {

enum class State : uint8_t {
    Awake = 0,
    Blanked = 1,   // HUBP blanked only (fallback when modeset/DMUB unavailable)
    Sleeping = 2,  // HUBP blanked + OTG stopped + transmitter/DP stream disabled
};

enum class Action : uint8_t {
    NoOp = 0,
    SleepBlankOnly = 1,
    SleepFull = 2,
    WakeBlankOnly = 3,
    WakeFull = 4,
};

struct Policy {
    bool optIn {false};           // rednavi_navi33_dpms=1
    bool hasLivePipe {false};
    bool canControlLink {false};  // DMUB or DP stream available and guard not armed
    bool isDisplayPort {false};
};

struct Plan {
    Action action {Action::NoOp};
    State targetState {State::Awake};
    bool disableVblIrq {false};
    bool enableVblIrq {false};
    bool restoreCursor {false};
    bool restoreGamma {false};
};

struct Controller {
    State state {State::Awake};
    uint32_t sleepCount {0};
    uint32_t wakeCount {0};
    uint32_t failCount {0};
    uint32_t savedHubpCntl {0};
    uint32_t savedOtgCntl {0};
    uint32_t savedVtgCntl {0};
    uint32_t savedDpStreamCntl {0};
    uint8_t savedFrlRate {0};
    bool savedValid {false};

    Plan planTransition(bool wantAwake, const Policy &pol) const {
        Plan p {};
        p.targetState = state;
        if (!pol.optIn || !pol.hasLivePipe) return p;

        if (!wantAwake) {
            if (state == State::Sleeping) return p;
            if (state == State::Blanked && !pol.canControlLink) return p;
            p.action = pol.canControlLink ? Action::SleepFull : Action::SleepBlankOnly;
            p.targetState = pol.canControlLink ? State::Sleeping : State::Blanked;
            p.disableVblIrq = true;
            return p;
        }

        // wantAwake == true
        if (state == State::Awake) return p;
        p.action = (state == State::Sleeping) ? Action::WakeFull : Action::WakeBlankOnly;
        p.targetState = State::Awake;
        p.enableVblIrq = true;
        p.restoreCursor = true;
        p.restoreGamma = true;
        return p;
    }

    void recordResult(const Plan &p, bool ok) {
        if (p.action == Action::NoOp) return;
        if (!ok) {
            failCount++;
            return;
        }
        state = p.targetState;
        if (p.action == Action::SleepFull || p.action == Action::SleepBlankOnly)
            sleepCount++;
        else if (p.action == Action::WakeFull || p.action == Action::WakeBlankOnly)
            wakeCount++;
    }

    bool isAsleep() const { return state != State::Awake; }
};

} // namespace dcn_dpms
} // namespace rn_navi33

#endif
