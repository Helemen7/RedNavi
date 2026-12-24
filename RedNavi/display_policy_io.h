// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Thin IOKit wrappers around RedNavi/display_policy.h shared by RedNaviFB and RedNaviAccel2.
// Boot arguments are read by callers via rn_boot_arg() / bootArg() so direct PE_parse_boot_argn
// calls stay confined to rn_boot_args.h.
#pragma once

#include <IOKit/IOService.h>
#include <string.h>
#include "display_policy.h"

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

inline bool orderedInheritStart(IOService *probe, uint32_t orderedRequested, uint32_t stage) {
    uint32_t uapi = 0;
    if (!probe || orderedRequested != 1) return false;
    propU32(probe, "uapi-version", &uapi);
    return orderedInheritStart(true, stage,
                               propStringEq(probe, "display-mode", "inherit-gop"),
                               propBool(probe, "display-fixed-mode"),
                               propBool(probe, "rednavi-fb-ready"),
                               propBool(probe, "gfx-queue-ready"),
                               uapi);
}

} // namespace rn_display
