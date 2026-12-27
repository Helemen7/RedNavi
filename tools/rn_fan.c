// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The fan curve of the card's firmware (docs/FAN_CURVE.md). As root:
//   rn_fan read                                         what the card has, and its limits
//   rn_fan "50:25 65:35 75:45 85:60 95:100"             five points, hotspot in C : fan speed in percent
//   rn_fan "50:25 65:35 75:45 85:60 95:100 zero=0"      the same, and the fan never stops
//   rn_fan factory                                      the factory rules again
//   clang -O2 -Wall tools/rn_fan.c -framework IOKit -framework CoreFoundation -o rn_fan
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>

static void line(const void *key, const void *value, void *context) {
    (void)context;
    char k[64], v[160];
    long long n = 0;
    if (!CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8)) return;
    if (CFGetTypeID(value) == CFStringGetTypeID() && CFStringGetCString(value, v, sizeof(v), kCFStringEncodingUTF8)) printf("%s=%s\n", k, v);
    else if (CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue(value, kCFNumberSInt64Type, &n)) printf("%s=%lld\n", k, n);
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: rn_fan read | factory | \"T:P T:P T:P T:P T:P [zero=0|1]\"\n"); return 1; }
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!s) { fprintf(stderr, "no RedNaviProbe\n"); return 1; }
    CFStringRef value = CFStringCreateWithCString(NULL, argv[1], kCFStringEncodingUTF8);
    if (!value) return 1;
    const void *k = CFSTR("fan"), *v = value;
    CFDictionaryRef d = CFDictionaryCreate(NULL, &k, &v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const kern_return_t rc = IORegistryEntrySetCFProperties(s, d);
    if (rc == kIOReturnNotPrivileged) { printf("answer=needs root\n"); return 2; }
    if (rc == kIOReturnUnsupported || rc == kIOReturnBadArgument) printf("answer=refused\n");
    else printf("answer=%s\n", rc ? "failed" : "ok");
    CFTypeRef now = IORegistryEntryCreateCFProperty(s, CFSTR("fan"), NULL, 0);
    if (now && CFGetTypeID(now) == CFDictionaryGetTypeID()) CFDictionaryApplyFunction(now, line, NULL);
    else printf("state=this driver has no fan curve\n");
    return rc != 0;
}
