// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The low latency sessions of the Electron client of Discord.
//
// Its WebRTC asks for EnableLowLatencyRateControl. VideoToolbox refuses that with -12902 on a Mac without Apple's own encoder hardware, before it asks a registered encoder, and the
// client gives H.264 up and encodes VP8 on the CPU. The Rust client asks again without the key and gets the VCN. This does the same for the Electron one: its calls of
// VTCompressionSessionCreate go through rn_create, which asks a second time without the key, and only for a hardware encoder. When there is none, the client gets the answer it gets
// today. No other function is touched, and no other program: the import tables are written to only where the main bundle is Discord's.
//
// RN_VT_ENCODE_LOW_LATENCY=0 turns it off, =1 turns it on in any process (for tests).
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <stdatomic.h>

void rn_log(const char *fmt, ...);
void rn_vt_lowlatency_install(void);

typedef OSStatus (*rn_create_fn)(CFAllocatorRef, int32_t, int32_t, CMVideoCodecType, CFDictionaryRef, CFDictionaryRef, CFAllocatorRef, VTCompressionOutputCallback, void *,
                                 VTCompressionSessionRef *);
static rn_create_fn g_create;                                       // VideoToolbox's own

static OSStatus rn_create(CFAllocatorRef a, int32_t w, int32_t h, CMVideoCodecType codec, CFDictionaryRef spec, CFDictionaryRef source, CFAllocatorRef data, VTCompressionOutputCallback cb,
                          void *ref, VTCompressionSessionRef *out) {
    const OSStatus st = g_create(a, w, h, codec, spec, source, data, cb, ref, out);
    if (st != kVTParameterErr || !spec || CFDictionaryGetValue(spec, kVTVideoEncoderSpecification_EnableLowLatencyRateControl) != kCFBooleanTrue) return st;
    CFMutableDictionaryRef plain = CFDictionaryCreateMutableCopy(NULL, 0, spec);
    if (!plain) return st;
    CFDictionaryRemoveValue(plain, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    CFDictionarySetValue(plain, kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
    const OSStatus again = g_create(a, w, h, codec, plain, source, data, cb, ref, out);
    CFRelease(plain);
    rn_log("RedNaviVTEncoder: low latency session %dx%d refused, without the key: %d", w, h, (int)again);
    return again ? st : noErr;
}

// Points the slots of one image that are bound to VTCompressionSessionCreate to rn_create. By name, as a lazy slot does not hold the function before its first call.
static void rn_image(const struct mach_header *mh, intptr_t slide) {
    Dl_info at;
    if (mh->magic != MH_MAGIC_64 || !dladdr(mh, &at) || !at.dli_fname || !strncmp(at.dli_fname, "/System/", 8) || !strncmp(at.dli_fname, "/usr/lib/", 9)) return;
    const struct mach_header_64 *m = (const struct mach_header_64 *)mh;
    const struct symtab_command *sym = NULL;
    const struct dysymtab_command *dys = NULL;
    const struct segment_command_64 *link = NULL;
    const struct load_command *lc = (const struct load_command *)(m + 1);
    for (uint32_t i = 0; i < m->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd == LC_SYMTAB) sym = (const void *)lc;
        else if (lc->cmd == LC_DYSYMTAB) dys = (const void *)lc;
        else if (lc->cmd == LC_SEGMENT_64 && !strcmp(((const struct segment_command_64 *)lc)->segname, SEG_LINKEDIT)) link = (const void *)lc;
    }
    if (!sym || !dys || !link || !dys->nindirectsyms) return;
    const char *base = (const char *)(slide + link->vmaddr - link->fileoff);
    const struct nlist_64 *syms = (const void *)(base + sym->symoff);
    const uint32_t *indirect = (const void *)(base + dys->indirectsymoff);

    lc = (const struct load_command *)(m + 1);
    for (uint32_t i = 0; i < m->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
        const struct segment_command_64 *seg = (const void *)lc;
        if (lc->cmd != LC_SEGMENT_64 || strncmp(seg->segname, "__DATA", 6)) continue;
        const struct section_64 *sec = (const void *)(seg + 1);
        for (uint32_t s = 0; s < seg->nsects; s++) {
            const uint32_t type = sec[s].flags & SECTION_TYPE;
            if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
            _Atomic(uintptr_t) *slot = (void *)(slide + sec[s].addr);
            for (uint64_t k = 0; k < sec[s].size / sizeof(void *) && sec[s].reserved1 + k < dys->nindirectsyms; k++) {
                const uint32_t n = indirect[sec[s].reserved1 + k];
                if (n & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) || n >= sym->nsyms || syms[n].n_un.n_strx >= sym->strsize) continue;
                if (strcmp(base + sym->stroff + syms[n].n_un.n_strx, "_VTCompressionSessionCreate")) continue;
                const BOOL constant = (seg->flags & SG_READ_ONLY) != 0;      // __DATA_CONST: dyld made it read-only after binding
                const vm_address_t page = (vm_address_t)&slot[k] & ~(vm_address_t)(vm_page_size - 1);
                if (constant && vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) continue;
                atomic_store(&slot[k], (uintptr_t)rn_create);
                if (constant) vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
                rn_log("RedNaviVTEncoder: low latency sessions of %s", strrchr(at.dli_fname, '/') ? strrchr(at.dli_fname, '/') + 1 : at.dli_fname);
            }
        }
    }
}

void rn_vt_lowlatency_install(void) {
    const char *env = getenv("RN_VT_ENCODE_LOW_LATENCY");
    CFStringRef app = CFBundleGetMainBundle() ? CFBundleGetIdentifier(CFBundleGetMainBundle()) : NULL;
    if (env ? atoi(env) == 0 : !app || !CFStringHasPrefix(app, CFSTR("com.hnc.Discord"))) return;
    g_create = (rn_create_fn)dlsym(RTLD_DEFAULT, "VTCompressionSessionCreate");
    if (g_create) _dyld_register_func_for_add_image(rn_image);      // also calls it for every image that is loaded already
}
