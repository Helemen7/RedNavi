// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 insideee
//
// 5-Codec VideoToolbox hardware decode verification tool for RedNavi VCN 4.0.4.
// Checks VTIsHardwareDecodeSupported before and after MTLCreateSystemDefaultDevice()
// and tests VTDecompressionSessionCreate readiness (RequireHW + EnableHW) across:
//   avc1 (H.264), hvc1 (HEVC), hev1 (HEVC in-band), vp09 (VP9), av01 (AV1).
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Genuine 1920x1080 8-bit 4:2:0 codec configuration payloads:
static const uint8_t k_h264_sps[] = {
    0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0,
    0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0, 0x3c,
    0x60, 0xc6, 0x58
};
static const uint8_t k_h264_pps[] = {
    0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0
};

static const uint8_t k_hevc_vps[] = {
    0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
    0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x95, 0x98, 0x09
};
static const uint8_t k_hevc_sps[] = {
    0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03, 0xc0, 0x80, 0x10, 0xe5,
    0x96, 0x56, 0x69, 0x24, 0xca, 0xf0, 0x16, 0x80, 0x80, 0x00, 0x00, 0x03,
    0x00, 0x80, 0x00, 0x00, 0x0f, 0x04
};
static const uint8_t k_hevc_pps[] = {
    0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40
};

// VP9 vpcC FullBox payload (version 1, profile 0, level 4.0, 8-bit 4:2:0):
static const uint8_t k_vpcC[] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x28, 0x82, 0x02, 0x02, 0x02, 0x00, 0x00
};

// AV1 av1C configuration record + 1920x1080 Main Profile OBU_SEQUENCE_HEADER:
static const uint8_t k_av1C[] = {
    0x81, 0x08, 0x0c, 0x00, 0x0a, 0x0c, 0x02, 0x00, 0x00, 0x42, 0x95, 0x5d,
    0xfe, 0x1b, 0x80, 0x5f, 0x00, 0x08
};

static void dummy_vt_cb(void *decompressionOutputRefCon,
                        void *sourceFrameRefCon,
                        OSStatus status,
                        VTDecodeInfoFlags infoFlags,
                        CVImageBufferRef imageBuffer,
                        CMTime presentationTimeStamp,
                        CMTime presentationDuration) {
    (void)decompressionOutputRefCon;
    (void)sourceFrameRefCon;
    (void)status;
    (void)infoFlags;
    (void)imageBuffer;
    (void)presentationTimeStamp;
    (void)presentationDuration;
}

static CMVideoFormatDescriptionRef make_format_desc(CMVideoCodecType codec, OSStatus *outSt) {
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st = noErr;
    if (codec == kCMVideoCodecType_H264) {
        const uint8_t *sets[2] = { k_h264_sps, k_h264_pps };
        const size_t sizes[2] = { sizeof(k_h264_sps), sizeof(k_h264_pps) };
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &fmt);
    } else if (codec == kCMVideoCodecType_HEVC || codec == (CMVideoCodecType)'hev1') {
        const uint8_t *sets[3] = { k_hevc_vps, k_hevc_sps, k_hevc_pps };
        const size_t sizes[3] = { sizeof(k_hevc_vps), sizeof(k_hevc_sps), sizeof(k_hevc_pps) };
        CMVideoFormatDescriptionRef hvc1Fmt = NULL;
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, sets, sizes, 4, NULL, &hvc1Fmt);
        if (st == noErr && hvc1Fmt) {
            if (codec == kCMVideoCodecType_HEVC) {
                fmt = hvc1Fmt;
            } else {
                CFDictionaryRef exts = CMFormatDescriptionGetExtensions(hvc1Fmt);
                st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, 1920, 1080, exts, &fmt);
                CFRelease(hvc1Fmt);
            }
        }
    } else if (codec == kCMVideoCodecType_VP9) {
        NSData *vpcc = [NSData dataWithBytes:k_vpcC length:sizeof(k_vpcC)];
        NSDictionary *exts = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{ @"vpcC": vpcc },
        };
        st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, 1920, 1080, (__bridge CFDictionaryRef)exts, &fmt);
    } else if (codec == kCMVideoCodecType_AV1) {
        NSData *av1c = [NSData dataWithBytes:k_av1C length:sizeof(k_av1C)];
        NSDictionary *exts = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{ @"av1C": av1c },
        };
        st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, 1920, 1080, (__bridge CFDictionaryRef)exts, &fmt);
    } else {
        st = kVTParameterErr;
    }
    if (outSt) *outSt = st;
    return fmt;
}

static OSStatus probe_vt_session(CMVideoFormatDescriptionRef fmt, BOOL requireHw, int *outUsingHw) {
    if (outUsingHw) *outUsingHw = -1;
    if (!fmt) return kVTParameterErr;

    NSDictionary *spec = requireHw
        ? @{ (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES }
        : nil;
    NSDictionary *dest = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    VTDecompressionOutputCallbackRecord cb = { dummy_vt_cb, NULL };
    VTDecompressionSessionRef sess = NULL;
    OSStatus st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)dest,
                                               &cb, &sess);
    if (st == noErr && sess) {
        CFBooleanRef hw = NULL;
        OSStatus pst = VTSessionCopyProperty(sess,
                                             kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                             kCFAllocatorDefault, &hw);
        if (pst == noErr && hw) {
            if (outUsingHw) *outUsingHw = (hw == kCFBooleanTrue) ? 1 : 0;
            CFRelease(hw);
        }
        VTDecompressionSessionInvalidate(sess);
        CFRelease(sess);
    }
    return st;
}

static void query_probe_status(int *outVcnReady, int *outUapiVer) {
    if (outVcnReady) *outVcnReady = -1;
    if (outUapiVer) *outUapiVer = -1;
    io_service_t probe = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("RedNaviProbe"));
    if (!probe) return;
    CFTypeRef vcn = IORegistryEntryCreateCFProperty(probe, CFSTR("vcn-ready"), kCFAllocatorDefault, 0);
    if (vcn) {
        if (outVcnReady) *outVcnReady = (vcn == kCFBooleanTrue) ? 1 : 0;
        CFRelease(vcn);
    }
    CFTypeRef uapi = IORegistryEntryCreateCFProperty(probe, CFSTR("uapi-version"), kCFAllocatorDefault, 0);
    if (uapi) {
        int val = -1;
        if (CFGetTypeID(uapi) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)uapi, kCFNumberIntType, &val)) {
            if (outUapiVer) *outUapiVer = val;
        }
        CFRelease(uapi);
    }
    IOObjectRelease(probe);
}

typedef struct {
    const char *tag;
    const char *desc;
    CMVideoCodecType fourcc;
} codec_entry_t;

int main(int argc, char **argv) {
    @autoreleasepool {
        int requireAll = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--require-all") == 0) requireAll = 1;
            else {
                fprintf(stderr, "usage: %s [--require-all]\n", argv[0]);
                return 2;
            }
        }

        static const codec_entry_t kCodecs[5] = {
            { "avc1", "H.264 / AVC1", kCMVideoCodecType_H264 },
            { "hvc1", "HEVC  / HVC1", kCMVideoCodecType_HEVC },
            { "hev1", "HEVC  / HEV1", (CMVideoCodecType)'hev1' },
            { "vp09", "VP9   / VP09", kCMVideoCodecType_VP9 },
            { "av01", "AV1   / AV01", kCMVideoCodecType_AV1 },
        };

        int vcnReady = -1, uapiVer = -1;
        query_probe_status(&vcnReady, &uapiVer);
        const int vtdecOff = (access("/Users/Shared/rednavi-vtdec-off", F_OK) == 0);

        Boolean hwBefore[5];
        for (int i = 0; i < 5; i++) {
            hwBefore[i] = VTIsHardwareDecodeSupported(kCodecs[i].fourcc);
        }

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();

        Boolean hwAfter[5];
        for (int i = 0; i < 5; i++) {
            hwAfter[i] = VTIsHardwareDecodeSupported(kCodecs[i].fourcc);
        }

        printf("RedNavi VCN 5-Codec Hardware Decode Verification\n");
        printf("  RedNaviProbe: uapi-version=%d, vcn-ready=%s, vtdec-off=%s\n",
               uapiVer,
               vcnReady == 1 ? "YES" : (vcnReady == 0 ? "NO" : "N/A"),
               vtdecOff ? "YES" : "NO");
        printf("  MTLDevice   : %s\n\n", dev ? dev.name.UTF8String : "(nil)");

        printf("+-------+--------------+-----------+----------+------------------+---------+------------------+--------+\n");
        printf("| Codec | Description  | HW Before | HW After | RequireHW Create | UsingHW | Default Create   | Result |\n");
        printf("+-------+--------------+-----------+----------+------------------+---------+------------------+--------+\n");

        int passCount = 0;
        for (int i = 0; i < 5; i++) {
            OSStatus fmtSt = noErr;
            CMVideoFormatDescriptionRef fmt = make_format_desc(kCodecs[i].fourcc, &fmtSt);
            int reqUsingHw = -1;
            int enUsingHw = -1;
            OSStatus reqSt = fmt ? probe_vt_session(fmt, YES, &reqUsingHw) : fmtSt;
            OSStatus enSt  = fmt ? probe_vt_session(fmt, NO,  &enUsingHw)  : fmtSt;
            if (fmt) CFRelease(fmt);

            char reqBuf[24];
            if (reqSt == noErr) snprintf(reqBuf, sizeof(reqBuf), "0 (OK)");
            else snprintf(reqBuf, sizeof(reqBuf), "%d", (int)reqSt);

            const char *usingStr = (reqSt == noErr)
                ? (reqUsingHw == 1 ? "YES" : (reqUsingHw == 0 ? "NO" : "REQ-OK"))
                : "-";

            char enBuf[24];
            if (enSt == noErr) {
                snprintf(enBuf, sizeof(enBuf), "0 (HW=%s)",
                         enUsingHw == 1 ? "YES" : (enUsingHw == 0 ? "NO" : "n/a"));
            } else {
                snprintf(enBuf, sizeof(enBuf), "%d", (int)enSt);
            }

            // RequireHardwareAcceleratedVideoDecoder=YES only returns noErr when a HW-registered
            // decoder accepted the session (RedNaviVTDecoder leaves copySupportedPropertyDictionary
            // empty so VTSessionCopyProperty returns -12900 -> reqUsingHw == -1 -> REQ-OK).
            const int ok = (hwAfter[i] && reqSt == noErr && reqUsingHw != 0);
            if (ok) passCount++;

            printf("| %-5s | %-12s | %-9s | %-8s | %-16s | %-7s | %-16s | %-6s |\n",
                   kCodecs[i].tag,
                   kCodecs[i].desc,
                   hwBefore[i] ? "YES" : "NO",
                   hwAfter[i] ? "YES" : "NO",
                   reqBuf,
                   usingStr,
                   enBuf,
                   ok ? "PASS" : "FAIL");
        }
        printf("+-------+--------------+-----------+----------+------------------+---------+------------------+--------+\n");
        printf("Summary: %d/5 codecs HW-decode ready (PASS=%d, FAIL=%d)\n",
               passCount, passCount, 5 - passCount);

        return (requireAll && passCount < 5) ? 1 : 0;
    }
}
