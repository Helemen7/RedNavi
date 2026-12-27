// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The vertical blank clock of a framebuffer as every process sees it: the intervals between the vblTime values of its shared memory, read only, as CVDisplayLink does.
// WindowServer and the display links pace on them, so their spread is the spread of frame pacing. No root needed.
//
//   clang -arch x86_64 -O2 -framework IOKit -framework CoreFoundation tools/rn_vbl_probe.c -o rn_vbl_probe && ./rn_vbl_probe [seconds]
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOFramebufferShared.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int rn_order(const void *a, const void *b) {
    const double d = *(const double *)a - *(const double *)b;
    return d < 0 ? -1 : d > 0;
}

int main(int argc, char **argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 10;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(0, IOServiceMatching("IOFramebuffer"), &it)) return 1;
    for (io_service_t fb; (fb = IOIteratorNext(it)); IOObjectRelease(fb)) {
        io_name_t name;
        IOObjectGetClass(fb, name);
        io_connect_t c = 0;
        mach_vm_address_t at = 0;
        mach_vm_size_t size = 0;
        kern_return_t r = IOServiceOpen(fb, mach_task_self(), kIOFBSharedConnectType, &c);
        if (!r) r = IOConnectMapMemory64(c, kIOFBCursorMemory, mach_task_self(), &at, &size, kIOMapAnywhere | kIOMapReadOnly);
        if (r || size < sizeof(StdFBShmem_t)) { printf("%s: no shared memory (0x%x)\n", name, r); continue; }
        const volatile StdFBShmem_t *s = (const volatile StdFBShmem_t *)at;
        const size_t cap = (size_t)seconds * 1000;
        double *iv = malloc(cap * sizeof *iv);
        size_t n = 0;
        uint64_t count = s->vblCount, last = 0;
        const uint64_t end = mach_absolute_time() + (uint64_t)seconds * 1000000000ull * tb.denom / tb.numer;
        while (mach_absolute_time() < end && n < cap) {
            const uint64_t now_count = s->vblCount;
            if (now_count != count) {
                const uint64_t t = *(const volatile uint64_t *)&s->vblTime;
                if (last && now_count == count + 1) iv[n++] = (double)(t - last) * tb.numer / tb.denom / 1e6;
                last = t;
                count = now_count;
            }
            usleep(500);
        }
        if (n > 1) {
            double sum = 0;
            size_t far_ = 0;
            for (size_t i = 0; i < n; i++) sum += iv[i];
            const double mean = sum / (double)n;
            for (size_t i = 0; i < n; i++) far_ += iv[i] < mean - 0.25 || iv[i] > mean + 0.25;
            qsort(iv, n, sizeof *iv, rn_order);
            printf("%s: %zu intervals, mean %.4f ms (%.2f Hz), min %.3f p1 %.3f p50 %.3f p99 %.3f max %.3f, more than 0.25 ms off the mean: %.1f%%\n", name, n, mean, 1000 / mean,
                   iv[0], iv[n / 100], iv[n / 2], iv[n * 99 / 100], iv[n - 1], 100.0 * (double)far_ / (double)n);
        } else printf("%s: no vertical blanks\n", name);
        free(iv);
    }
    return 0;
}
