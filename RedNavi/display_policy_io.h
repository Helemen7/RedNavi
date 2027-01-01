// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Thin IOKit wrappers around RedNavi/display_policy.h shared by RedNaviFB and RedNaviAccel2.
#pragma once

#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "display_policy.h"
#include "rn_boot_args.h"

namespace rn_display {

inline bool propBool(IOService *svc, const char *key) {
    if (!svc || !key) return false;
    OSObject *obj = svc->copyProperty(key);
    const bool val = obj == kOSBooleanTrue;
    if (obj) obj->release();
    return val;
}

inline bool propU32(IOService *svc, const char *key, uint32_t *out) {
    if (!svc || !key || !out) return false;
    OSObject *obj = svc->copyProperty(key);
    OSNumber *n = OSDynamicCast(OSNumber, obj);
    const bool ok = n != nullptr;
    if (ok) *out = n->unsigned32BitValue();
    if (obj) obj->release();
    return ok;
}

// The table of boot-arg defaults the probe chose for this card (rn_boot_args.h), from the PCI device or the probe.
inline enum rn_boot_set bootSet(IOService *svc) {
    uint32_t set = RN_BOOT_NONE;
    return propBool(svc, kRNDefaultsKey) && propU32(svc, kRNBootSetKey, &set) ? static_cast<enum rn_boot_set>(set) : RN_BOOT_NONE;
}

inline bool propStringEq(IOService *svc, const char *key, const char *expected) {
    if (!svc || !key || !expected) return false;
    OSObject *obj = svc->copyProperty(key);
    OSString *s = OSDynamicCast(OSString, obj);
    const bool ok = s && s->isEqualTo(expected);
    if (obj) obj->release();
    return ok;
}

// Find a sibling client attached to the same parent PCI device so multi-GPU
// systems never cross-pair one GPU's probe with another GPU's accelerator.
// Caller must release the returned object.
inline IOService *findSiblingService(IOService *pci, const char *className) {
    if (!pci || !className) return nullptr;
    OSIterator *it = pci->getClientIterator();
    if (!it) return nullptr;
    IOService *found = nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOService *c = OSDynamicCast(IOService, o);
        if (c && !strcmp(c->getMetaClass()->getClassName(), className)) {
            c->retain();
            found = c;
            break;
        }
    }
    it->release();
    return found;
}

inline bool orderedInheritStart(IOService *probe, uint32_t stage) {
    uint32_t requested = 0, uapi = 0;
    rn_boot_arg(bootSet(probe), "rednavi_gop_ordered", &requested, sizeof(requested));   // the probe's defaults (rn_boot_args.h)
    if (!probe || requested != 1) return false;
    propU32(probe, "uapi-version", &uapi);
    return orderedInheritStart(true, stage,
                               propStringEq(probe, "display-mode", "inherit-gop"),
                               propBool(probe, "display-fixed-mode"),
                               propBool(probe, "rednavi-fb-ready"),
                               propBool(probe, "gfx-queue-ready"),
                               uapi);
}

inline bool orderedInheritStartFromBootArgs(IOService *probe) {
    uint32_t stage = 0;
    rn_boot_arg(bootSet(probe), "rednavi_accel2", &stage, sizeof(stage));
    return orderedInheritStart(probe, stage);
}

} // namespace rn_display
