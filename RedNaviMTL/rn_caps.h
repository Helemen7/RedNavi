// rn_caps.h — the capability snapshot of the device (ADA-04, issue #10).
//
// One immutable, read-only snapshot per process feeds every capability,
// identity and limit query the plug-in answers. The snapshot owns the
// instance-only Vulkan probe (no VkDevice, no VMID, no GART pages) so
// that enumeration-only Metal processes never touch the card, and it
// annotates every answer with its provenance so an audit can tell a
// hardware fact from a static contract choice or a refusal.
//
// Migration slice 1: the snapshot owns the probe and the probe-derived
// capability answers; compute.m reads through it. The static limits and
// the family table migrate in later slices, unchanged in behaviour until
// then (docs/architecture/CAPABILITY_MATRIX.md maps every one of them).
#ifndef RN_CAPS_H
#define RN_CAPS_H

#include <stdio.h>
#include "rn_vk.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rn_caps_provenance {
    RN_CAPS_REFUSAL = 0,      // unconditional NO: the contract is not implemented
    RN_CAPS_STATIC = 1,       // static contract answer, never compared against this machine
    RN_CAPS_STATIC_VERIFIED = 2, // static answer with a contract test behind it
    RN_CAPS_PROBE = 3,        // hardware-probed fact of this machine
    RN_CAPS_PROBE_GATED = 4,  // probed fact held behind an experiment opt-in
} rn_caps_provenance;

typedef struct rn_caps_entry {
    const char *name;             // capability or limit name, after the Metal selector
    int answer;                   // what the device answers (capabilities)
    double value;                 // what the device answers (limits)
    int is_limit;                 // the entry is a numeric limit, not a capability
    rn_caps_provenance prov;
} rn_caps_entry;

// The plug-in binding-model constant: the most textures of one kind a pipeline
// binds. Contract choice of the binding model, not a hardware count.
#ifndef RN_MTL_MAX_TEXTURES
#define RN_MTL_MAX_TEXTURES 128
#endif

typedef struct rn_caps {
    rn_vk_probe_info probe;       // owned copy of the instance-only probe
    int probe_valid;              // the probe answered cleanly
    int d24s8_native;             // hardware exposes VK_FORMAT_D24_UNORM_S8_UINT (emulated otherwise)
    rn_caps_entry entries[160];
    unsigned count;
} rn_caps;

// The one snapshot of the process. Never NULL; probe_valid says whether the
// hardware facts are real. Initialised once, read-only afterwards.
const rn_caps *rn_caps_snapshot(void);

// What rn_vk_probe_shared() answered before the registry existed: the probe
// facts, or NULL when the probe failed. Same lifecycle, same ownership.
const rn_vk_probe_info *rn_caps_probe(void);

// One capability answer by name: 1/0 and the provenance through prov when given.
// Unknown names answer 0 with RN_CAPS_REFUSAL.
int rn_caps_answer(const char *name, rn_caps_provenance *prov);

// One numeric limit by name: the value and the provenance through prov when
// given. Unknown names answer 0 with RN_CAPS_REFUSAL.
double rn_caps_limit(const char *name, rn_caps_provenance *prov);

// Machine-readable dump for audits: one line per entry,
// "rn_caps name=<name> answer=<0|1> provenance=<class>". RN_CAPS_DUMP=1 at
// snapshot initialisation writes it to stderr.
void rn_caps_dump(FILE *out);

const char *rn_caps_provenance_name(rn_caps_provenance prov);

#ifdef __cplusplus
}
#endif

#endif
