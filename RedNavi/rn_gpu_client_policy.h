// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace rn_gpu_client {

enum class Kind { Invalid, Work, Control };

// Native and accelerator routes carry different public type numbers but open
// the same two kernel client kinds.
constexpr Kind kind(uint32_t type, uint32_t workType, uint32_t controlType) {
    if (type == controlType) return Kind::Control;
    if (type == workType) return Kind::Work;
    return Kind::Invalid;
}

constexpr bool mayOpen(bool administrator, uint32_t allowAnyone) {
    return administrator || allowAnyone == 1u;
}

// Safe non-admin admission policy: once device-local VRAM zeroing and per-client
// VM/privilege isolation are active, standard users may open unprivileged GPU
// compute/render connections without requiring the legacy rednavi_uc_anyone=1
// override. Privileged display, scanout, SMU-write, and diagnostic selectors
// remain strictly gated below.
constexpr bool mayOpenSafe(bool administrator, uint32_t allowAnyone, bool vramZeroingActive) {
    return administrator || allowAnyone == 1u || vramZeroingActive;
}

// Mapping the global boot/diagnostic compute output buffer (RN_UC_MEMORY_COMPUTE_OUT)
// exposes a single shared page across connections; restrict it to administrators
// unless explicitly permitted for diagnostics.
constexpr bool mayMapComputeOut(bool administrator, bool diagOptIn = false) {
    return administrator || diagOptIn;
}

// Direct scanout lease acquisition requires a control client and kernel-verified
// display authority: the task owning the display pipe when registered, or an
// administrator when no display pipe owner has attached.
constexpr bool mayAcquireDisplayLease(bool controlOnly, bool administrator,
                                      bool hasDisplayOwner, bool matchesDisplayOwner) {
    if (!controlOnly) return false;
    return hasDisplayOwner ? matchesDisplayOwner : administrator;
}

// Mapping a live scanout framebuffer (RN_BO_SCANOUT) or performing a legacy
// display page flip (RN_UC_PRESENT) requires either administrator privileges
// or membership in the task owning the display pipe (such as WindowServer's
// RADV work connection). Unrelated unprivileged clients must be rejected.
constexpr bool mayAccessScanout(bool administrator, bool hasDisplayOwner,
                                bool matchesDisplayOwner) {
    return administrator || (hasDisplayOwner && matchesDisplayOwner);
}

// Diagnostic VRAM snooping (RN_UC_VRAM_PEEK), framebuffer attribute overrides
// (RN_UC_FB_OVERRIDE), and global VM fault latch clearing (RN_UC_DIAG_CLEAR_FAULT)
// require administrator privileges regardless of rednavi_uc_anyone.
constexpr bool mayUseAdminDiagnostic(bool administrator) {
    return administrator;
}

} // namespace rn_gpu_client
