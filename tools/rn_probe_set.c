// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// Sets one number property of the RedNaviProbe node (RedNaviProbe::setProperties), for example
//   rn_probe_set dp-unlock 1        the modes of rednavi_dp_modes=1 may be switched to
// Without arguments: the state of the last DisplayPort mode change.
//   clang -O2 -Wall tools/rn_probe_set.c -framework IOKit -framework CoreFoundation -o rn_probe_set
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>

static void show(io_service_t s, const char *name) {
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
    char text[2048];
    int64_t n = 0;
    if (v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, text, sizeof(text), kCFStringEncodingUTF8)) printf("%-12s %s\n", name, text);
    else if (v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberSInt64Type, &n)) printf("%-12s %lld\n", name, (long long)n);
    if (v) CFRelease(v);
    CFRelease(key);
}

int main(int argc, char **argv) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!s) { fprintf(stderr, "no RedNaviProbe\n"); return 1; }
    if (argc == 1) {
        static const char *const names[] = {"fb-width", "fb-height", "fb-refresh", "dp-unlock", "dp-max-rate", "disp-clock", "dp-relink", "dp-tries", "dp-live"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) show(s, names[i]);
        return 0;
    }
    char *end = NULL;
    const long v = argc == 3 ? strtol(argv[2], &end, 0) : 0;
    if (argc != 3 || end == argv[2] || *end) { fprintf(stderr, "usage: rn_probe_set [property number]\n"); return 1; }
    const int32_t n = (int32_t)v;
    CFStringRef key = CFStringCreateWithCString(NULL, argv[1], kCFStringEncodingUTF8);
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);
    CFDictionaryRef d = CFDictionaryCreate(NULL, (const void **)&key, (const void **)&value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const kern_return_t rc = IORegistryEntrySetCFProperties(s, d);
    printf("%s = %d: %s (%x)\n", argv[1], n, rc ? "refused" : "ok", rc);
    return rc != 0;
}
