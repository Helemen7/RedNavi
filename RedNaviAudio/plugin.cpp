// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// CoreAudio plug-in (AudioServerPlugIn) for the speakers of a DisplayPort monitor: one output, two channels, 48 kHz. It writes the mixed sound
// into the ring buffer of RedNaviAudio (RedNavi.kext, kern_audio.cpp) and takes the time from the position the controller reads at.
#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <atomic>
#include <string.h>
#include "clock.h"
#include "../RedNavi/rn_audio.h"

enum : AudioObjectID { kPlugIn = kAudioObjectPlugInObject, kDevice = 2, kStream = 3, kVolume = 4, kMute = 5 };
static constexpr UInt32 kFrameBytes = 8, kPeriod = kRNAudioRing / kFrameBytes;
static constexpr float kMinDb = -64.0f;
static os_log_t gLog = OS_LOG_DEFAULT;
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<UInt32> gRunning {0};
static std::atomic<float> gVolume {0.5f};        // the slider, 0 to 1
static std::atomic<bool> gMuted {false};
static std::atomic<bool> gShown {false};         // the output is in the list: a monitor on DisplayPort takes sound
static unsigned gMissing;                        // checks in a row without one
static float gGain = 0;                          // what the last sample was multiplied with (IO thread)
static RingClock gClock;
static UInt64 gSeed = 1;

// ---- the driver. RN_FAKE: a pretended one for tests/host/audio_plugin_test.cpp.
#ifdef RN_FAKE
int32_t gFakeRing[kRNAudioRing / 4];
double gFakeNow, gFakeRate = 48000;              // seconds, frames a second
bool gFakeStarted, gFakeMonitor = true;
static int32_t *gRing = gFakeRing;
static bool driverMonitor() { return gFakeMonitor; }
static bool driverOpen() { return true; }
static bool driverStart() { gFakeStarted = true; return true; }
static void driverStop() { gFakeStarted = false; }
static bool driverPosition(uint64_t *bytes, uint64_t *ticks) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    *bytes = (static_cast<uint64_t>(gFakeNow * gFakeRate) * kFrameBytes & ~127ull) % kRNAudioRing;      // the counter moves in bursts
    *ticks = static_cast<uint64_t>(gFakeNow * 1e9 * tb.denom / tb.numer);
    return true;
}
#else
static io_connect_t gConnect;
static int32_t *gRing;
// gLock held.
static bool driverConnect() {
    if (gConnect) return true;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAudio"));
    if (!s) return false;
    const kern_return_t rc = IOServiceOpen(s, mach_task_self(), 0, &gConnect);
    IOObjectRelease(s);
    if (rc) gConnect = 0;
    return !rc;
}
// Asked every two seconds, so nothing is logged and nothing of the card is touched: the driver looks into the EDID it has.
static bool driverMonitor() {
    uint64_t info[6] = {};
    uint32_t n = 6;
    pthread_mutex_lock(&gLock);
    const bool ok = driverConnect() && !IOConnectCallScalarMethod(gConnect, kRNAudioInfo, nullptr, 0, info, &n) && info[0] == kRNAudioVersion && (info[4] & 0xff);
    pthread_mutex_unlock(&gLock);
    return ok;
}
static bool driverOpen() {
    if (gConnect && gRing) return true;
    if (!driverConnect()) { os_log_error(gLog, "RedNavi audio: no driver"); return false; }
    uint64_t info[6] = {};
    uint32_t n = 6;
    kern_return_t rc = IOConnectCallScalarMethod(gConnect, kRNAudioInfo, nullptr, 0, info, &n);
    if (rc || info[0] != kRNAudioVersion || info[1] != kRNAudioRing) { os_log_error(gLog, "RedNavi audio: info %x, version %llu", rc, info[0]); return false; }
    mach_vm_address_t at = 0;
    mach_vm_size_t size = 0;
    rc = IOConnectMapMemory64(gConnect, 0, mach_task_self(), &at, &size, kIOMapAnywhere);
    if (rc || size < kRNAudioRing) { os_log_error(gLog, "RedNavi audio: map %x, %llu bytes", rc, size); return false; }
    gRing = reinterpret_cast<int32_t *>(at);
    return true;
}
static bool driverStart() {
    const uint64_t bits = 24;
    const kern_return_t rc = IOConnectCallScalarMethod(gConnect, kRNAudioStart, &bits, 1, nullptr, nullptr);
    if (rc) os_log_error(gLog, "RedNavi audio: start %x", rc);
    return !rc;
}
static void driverStop() { IOConnectCallScalarMethod(gConnect, kRNAudioStop, nullptr, 0, nullptr, nullptr); }
static bool driverPosition(uint64_t *bytes, uint64_t *ticks) {
    uint64_t v[4] = {};
    uint32_t n = 4;
    if (IOConnectCallScalarMethod(gConnect, kRNAudioPosition, nullptr, 0, v, &n) || !v[2]) return false;
    *bytes = v[0];
    *ticks = v[1];
    return true;
}
#endif

static float toDb(float scalar) { return scalar <= 0 ? kMinDb : fmaxf(kMinDb, 40.0f * log10f(scalar)); }      // the gain is the square of the slider
static float fromDb(float db) { return db <= kMinDb ? 0 : fminf(1.0f, powf(10.0f, db / 40.0f)); }

static AudioStreamBasicDescription format() {
    return {static_cast<Float64>(kRNAudioRate), kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0};
}

// ---- properties: every question is answered into one small buffer, from which size, presence and data come.
struct Answer {
    alignas(8) UInt8 data[256];
    UInt32 size {0};
    template <typename T> OSStatus put(T v) { memcpy(data + size, &v, sizeof(v)); size += sizeof(v); return 0; }
    OSStatus text(CFStringRef s) { return put(s); }         // constant strings; retained when handed out
};

static OSStatus answer(AudioObjectID o, const AudioObjectPropertyAddress &a, UInt32 qsize, const void *q, UInt32 insize, const void *in, Answer &r) {
    const bool out = a.mScope != kAudioObjectPropertyScopeInput;
    switch (a.mSelector) {                                   // the same for every object
        case kAudioObjectPropertyOwner: return r.put<AudioObjectID>(o == kPlugIn ? kAudioObjectUnknown : o == kDevice ? kPlugIn : kDevice);
        case kAudioObjectPropertyClass: return r.put<AudioClassID>(o == kPlugIn ? kAudioPlugInClassID : o == kDevice ? kAudioDeviceClassID : o == kStream ? kAudioStreamClassID : o == kVolume ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
        case kAudioObjectPropertyBaseClass: return r.put<AudioClassID>(o == kVolume ? kAudioLevelControlClassID : o == kMute ? kAudioBooleanControlClassID : kAudioObjectClassID);
        default: break;
    }
    if (o == kPlugIn) switch (a.mSelector) {
        case kAudioObjectPropertyManufacturer: return r.text(CFSTR("RedNavi"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: return gShown ? r.put<AudioObjectID>(kDevice) : 0;
        case kAudioPlugInPropertyBoxList: return 0;
        case kAudioPlugInPropertyTranslateUIDToBox: return r.put<AudioObjectID>(kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = nullptr;
            if (qsize == sizeof(uid) && q) memcpy(&uid, q, sizeof(uid));
            return r.put<AudioObjectID>(gShown && uid && CFEqual(uid, CFSTR("RedNaviDisplayPortAudio")) ? static_cast<AudioObjectID>(kDevice) : kAudioObjectUnknown);
        }
        case kAudioPlugInPropertyResourceBundle: return r.text(CFSTR(""));
        default: return kAudioHardwareUnknownPropertyError;
    }
    if (o == kDevice) switch (a.mSelector) {
        case kAudioObjectPropertyName: return r.text(CFSTR("Monitor DisplayPort"));
        case kAudioObjectPropertyManufacturer: return r.text(CFSTR("RedNavi"));
        case kAudioDevicePropertyDeviceUID: return r.text(CFSTR("RedNaviDisplayPortAudio"));
        case kAudioDevicePropertyModelUID: return r.text(CFSTR("RedNaviDisplayPortAudioModel"));
        case kAudioObjectPropertyOwnedObjects:
            if (out) { r.put<AudioObjectID>(kStream); r.put<AudioObjectID>(kVolume); r.put<AudioObjectID>(kMute); }
            return 0;
        case kAudioDevicePropertyTransportType: return r.put<UInt32>(kAudioDeviceTransportTypeDisplayPort);
        case kAudioDevicePropertyRelatedDevices: return r.put<AudioObjectID>(kDevice);
        case kAudioDevicePropertyClockDomain: return r.put<UInt32>(0);
        case kAudioDevicePropertyDeviceIsAlive: return r.put<UInt32>(1);
        case kAudioDevicePropertyDeviceIsRunning: return r.put<UInt32>(gRunning > 0);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return r.put<UInt32>(out);
        case kAudioDevicePropertyLatency: return r.put<UInt32>(out ? 64 : 0);
        case kAudioDevicePropertySafetyOffset: return r.put<UInt32>(out ? 192 : 0);
        case kAudioDevicePropertyStreams: return out ? r.put<AudioObjectID>(kStream) : 0;
        case kAudioObjectPropertyControlList: r.put<AudioObjectID>(kVolume); return r.put<AudioObjectID>(kMute);
        case kAudioDevicePropertyNominalSampleRate: return r.put<Float64>(kRNAudioRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: return r.put(AudioValueRange {static_cast<Float64>(kRNAudioRate), static_cast<Float64>(kRNAudioRate)});
        case kAudioDevicePropertyIsHidden: return r.put<UInt32>(0);
        case kAudioDevicePropertyPreferredChannelsForStereo: r.put<UInt32>(1); return r.put<UInt32>(2);
        case kAudioDevicePropertyPreferredChannelLayout: {
            struct { AudioChannelLayoutTag tag; UInt32 map, n; AudioChannelDescription d[2]; } l {};
            static_assert(sizeof(l) == offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription), "layout");
            l.tag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l.n = 2;
            l.d[0].mChannelLabel = kAudioChannelLabel_Left;
            l.d[1].mChannelLabel = kAudioChannelLabel_Right;
            return r.put(l);
        }
        case kAudioDevicePropertyZeroTimeStampPeriod: return r.put<UInt32>(kPeriod);
        default: return kAudioHardwareUnknownPropertyError;
    }
    if (o == kStream) switch (a.mSelector) {
        case kAudioObjectPropertyOwnedObjects: return 0;
        case kAudioObjectPropertyName: return r.text(CFSTR("Monitor DisplayPort"));
        case kAudioStreamPropertyIsActive: return r.put<UInt32>(1);
        case kAudioStreamPropertyDirection: return r.put<UInt32>(0);
        case kAudioStreamPropertyTerminalType: return r.put<UInt32>(kAudioStreamTerminalTypeDisplayPort);
        case kAudioStreamPropertyStartingChannel: return r.put<UInt32>(1);
        case kAudioStreamPropertyLatency: return r.put<UInt32>(0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: return r.put(format());
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: return r.put(AudioStreamRangedDescription {format(), {static_cast<Float64>(kRNAudioRate), static_cast<Float64>(kRNAudioRate)}});
        default: return kAudioHardwareUnknownPropertyError;
    }
    if (o == kVolume || o == kMute) switch (a.mSelector) {
        case kAudioObjectPropertyOwnedObjects: return 0;
        case kAudioControlPropertyScope: return r.put<UInt32>(kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: return r.put<UInt32>(kAudioObjectPropertyElementMain);
        default: break;
    }
    Float32 v = 0;
    if (insize >= sizeof(v) && in) memcpy(&v, in, sizeof(v));
    if (o == kVolume) switch (a.mSelector) {
        case kAudioLevelControlPropertyScalarValue: return r.put<Float32>(gVolume);
        case kAudioLevelControlPropertyDecibelValue: return r.put<Float32>(toDb(gVolume));
        case kAudioLevelControlPropertyDecibelRange: return r.put(AudioValueRange {kMinDb, 0});
        case kAudioLevelControlPropertyConvertScalarToDecibels: return r.put<Float32>(toDb(fminf(1, fmaxf(0, v))));
        case kAudioLevelControlPropertyConvertDecibelsToScalar: return r.put<Float32>(fromDb(v));
        default: return kAudioHardwareUnknownPropertyError;
    }
    if (o == kMute && a.mSelector == kAudioBooleanControlPropertyValue) return r.put<UInt32>(gMuted);
    return o >= kPlugIn && o <= kMute ? kAudioHardwareUnknownPropertyError : kAudioHardwareBadObjectError;
}

static bool isText(AudioObjectID o, AudioObjectPropertySelector s) {
    return s == kAudioObjectPropertyName || s == kAudioObjectPropertyManufacturer || (o == kDevice && (s == kAudioDevicePropertyDeviceUID || s == kAudioDevicePropertyModelUID)) ||
        (o == kPlugIn && s == kAudioPlugInPropertyResourceBundle);
}
static bool settable(AudioObjectID o, AudioObjectPropertySelector s) {
    return (o == kDevice && s == kAudioDevicePropertyNominalSampleRate) || (o == kStream && (s == kAudioStreamPropertyVirtualFormat || s == kAudioStreamPropertyPhysicalFormat || s == kAudioStreamPropertyIsActive)) ||
        (o == kVolume && (s == kAudioLevelControlPropertyScalarValue || s == kAudioLevelControlPropertyDecibelValue)) || (o == kMute && s == kAudioBooleanControlPropertyValue);
}

static HRESULT queryInterface(void *, REFIID, LPVOID *);
static ULONG addRef(void *) { return 1; }                    // one object for the life of the host process
static ULONG release(void *) { return 1; }

// The output comes at once and goes after three checks without a monitor.
static void look() {
    const bool there = driverMonitor();
    gMissing = there ? 0 : gMissing + 1;
    const bool show = there || (gShown && gMissing < 3);
    if (gShown.exchange(show) == show || !gHost) return;
    os_log(gLog, "RedNavi audio: %{public}s", show ? "a monitor on DisplayPort takes sound" : "no monitor on DisplayPort");
    const AudioObjectPropertyAddress changed[2] = {{kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0}, {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0}};
    gHost->PropertiesChanged(gHost, kPlugIn, 2, changed);
}
#ifdef RN_FAKE
void gFakeLook() { look(); }
#endif

static OSStatus initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef host) {
    gLog = os_log_create("org.rednavi.audio", "plugin");
    look();                                                  // before gHost is set: CoreAudio asks for the list after this call
    gHost = host;
#ifndef RN_FAKE
    if (dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0))) {
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
        dispatch_source_set_event_handler_f(t, [](void *) { look(); });
        dispatch_resume(t);
    }
#endif
    CFPropertyListRef v = nullptr;
    if (!host->CopyFromStorage(host, CFSTR("volume"), &v) && v) {
        float f = 0;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberFloatType, &f) && f >= 0 && f <= 1) gVolume = f;
        CFRelease(v);
    }
    os_log(gLog, "RedNavi audio: loaded");
    return 0;
}
static OSStatus createDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus destroyDevice(AudioServerPlugInDriverRef, AudioObjectID) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus client(AudioServerPlugInDriverRef, AudioObjectID o, const AudioServerPlugInClientInfo *) { return o == kDevice ? 0 : kAudioHardwareBadObjectError; }
static OSStatus change(AudioServerPlugInDriverRef, AudioObjectID o, UInt64, void *) { return o == kDevice ? 0 : kAudioHardwareBadObjectError; }

static Boolean hasProperty(AudioServerPlugInDriverRef, AudioObjectID o, pid_t, const AudioObjectPropertyAddress *a) {
    Answer r;
    return a && !answer(o, *a, 0, nullptr, 0, nullptr, r);
}
static OSStatus isSettable(AudioServerPlugInDriverRef, AudioObjectID o, pid_t, const AudioObjectPropertyAddress *a, Boolean *out) {
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    Answer r;
    const OSStatus rc = answer(o, *a, 0, nullptr, 0, nullptr, r);
    if (!rc) *out = settable(o, a->mSelector);
    return rc;
}
static OSStatus getSize(AudioServerPlugInDriverRef, AudioObjectID o, pid_t, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 *out) {
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    Answer r;
    const OSStatus rc = answer(o, *a, qs, q, 0, nullptr, r);
    if (!rc) *out = r.size;
    return rc;
}
static OSStatus getData(AudioServerPlugInDriverRef, AudioObjectID o, pid_t, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 size, UInt32 *outSize, void *out) {
    if (!a || !out || !outSize) return kAudioHardwareIllegalOperationError;
    Answer r;
    const OSStatus rc = answer(o, *a, qs, q, size, out, r);
    if (rc) return rc;
    const bool list = a->mSelector == kAudioObjectPropertyOwnedObjects || a->mSelector == kAudioObjectPropertyControlList;       // may be asked for in part
    if (size < r.size && !list) return kAudioHardwareBadPropertySizeError;
    *outSize = r.size < size ? r.size : size & ~3u;
    memcpy(out, r.data, *outSize);
    if (isText(o, a->mSelector)) { CFStringRef s; memcpy(&s, r.data, sizeof(s)); CFRetain(s); }
    return 0;
}
static OSStatus setData(AudioServerPlugInDriverRef, AudioObjectID o, pid_t, const AudioObjectPropertyAddress *a, UInt32, const void *, UInt32 size, const void *data) {
    if (!a || !data) return kAudioHardwareIllegalOperationError;
    if (!settable(o, a->mSelector)) return kAudioHardwareUnsupportedOperationError;
    if (o == kDevice) {
        Float64 rate = 0;
        if (size != sizeof(rate)) return kAudioHardwareBadPropertySizeError;
        memcpy(&rate, data, sizeof(rate));
        return rate == kRNAudioRate ? 0 : kAudioHardwareIllegalOperationError;
    }
    if (o == kStream) {
        if (a->mSelector == kAudioStreamPropertyIsActive) return 0;
        AudioStreamBasicDescription f, want = format();
        if (size != sizeof(f)) return kAudioHardwareBadPropertySizeError;
        memcpy(&f, data, sizeof(f));
        return f.mSampleRate == want.mSampleRate && f.mFormatID == want.mFormatID && f.mChannelsPerFrame == 2 && f.mBitsPerChannel == 32 ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (size != 4) return kAudioHardwareBadPropertySizeError;
    AudioObjectPropertyAddress changed[2] = {{kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0}, {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, 0}};
    if (o == kMute) {
        UInt32 v;
        memcpy(&v, data, 4);
        if (gMuted.exchange(v != 0) != (v != 0) && gHost) { changed[0].mSelector = kAudioBooleanControlPropertyValue; gHost->PropertiesChanged(gHost, o, 1, changed); }
        return 0;
    }
    Float32 v;
    memcpy(&v, data, 4);
    if (!isfinite(v)) return kAudioHardwareIllegalOperationError;
    if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = fromDb(v);
    v = fminf(1, fmaxf(0, v));
    if (gVolume.exchange(v) != v && gHost) {
        gHost->PropertiesChanged(gHost, o, 2, changed);
        if (CFNumberRef n = CFNumberCreate(nullptr, kCFNumberFloatType, &v)) { gHost->WriteToStorage(gHost, CFSTR("volume"), n); CFRelease(n); }
    }
    return 0;
}

static OSStatus startIO(AudioServerPlugInDriverRef, AudioObjectID o, UInt32) {
    if (o != kDevice) return kAudioHardwareBadObjectError;
    OSStatus rc = 0;
    pthread_mutex_lock(&gLock);
    if (gRunning == 0) {
        gGain = 0;
        uint64_t bytes = 0, ticks = 0;
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        if (driverOpen() && driverStart() && driverPosition(&bytes, &ticks)) {
            gClock.start(1e9 * tb.denom / tb.numer / kRNAudioRate, kPeriod, bytes / kFrameBytes, ticks);
            gSeed++;
            gRunning = 1;
        } else rc = kAudioHardwareNotRunningError;
    } else gRunning++;
    pthread_mutex_unlock(&gLock);
    return rc;
}
static OSStatus stopIO(AudioServerPlugInDriverRef, AudioObjectID o, UInt32) {
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gRunning > 0 && --gRunning == 0) driverStop();
    pthread_mutex_unlock(&gLock);
    return 0;
}
static OSStatus zeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID o, UInt32, Float64 *sample, UInt64 *host, UInt64 *seed) {
    if (o != kDevice) return kAudioHardwareBadObjectError;
    uint64_t bytes = 0, ticks = 0;
    pthread_mutex_lock(&gLock);
    if (driverPosition(&bytes, &ticks)) gClock.update(bytes / kFrameBytes, ticks);
    *sample = gClock.sample;
    *host = static_cast<UInt64>(gClock.host);
    *seed = gSeed;
    pthread_mutex_unlock(&gLock);
    return 0;
}
static OSStatus willDo(AudioServerPlugInDriverRef, AudioObjectID o, UInt32, UInt32 op, Boolean *will, Boolean *inPlace) {
    if (o != kDevice) return kAudioHardwareBadObjectError;
    if (will) *will = op == kAudioServerPlugInIOOperationWriteMix;
    if (inPlace) *inPlace = true;
    return 0;
}
static OSStatus nothing(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *) { return 0; }

static OSStatus doIO(AudioServerPlugInDriverRef, AudioObjectID o, AudioObjectID, UInt32, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main, void *) {
    if (o != kDevice) return kAudioHardwareBadObjectError;
    if (op != kAudioServerPlugInIOOperationWriteMix || !main || !gRing || !frames) return 0;
    const float *in = static_cast<const float *>(main);
    const float v = gMuted ? 0.0f : gVolume.load(), target = v * v, step = (target - gGain) / static_cast<float>(frames);      // no clicks when the slider moves
    const uint64_t first = static_cast<uint64_t>(cycle->mOutputTime.mSampleTime);
    for (UInt32 i = 0; i < frames; i++) {
        gGain += step;
        const uint32_t at = static_cast<uint32_t>((first + i) % kPeriod) * 2;
        for (UInt32 c = 0; c < 2; c++) {
            const float x = fminf(1, fmaxf(-1, in[i * 2 + c] * gGain));
            gRing[at + c] = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(lrintf(x * 8388607.0f))) << 8);      // 24 bits at the top of 32
        }
    }
    gGain = target;
    return 0;
}

static AudioServerPlugInDriverInterface gInterface = {nullptr, queryInterface, addRef, release, initialize, createDevice, destroyDevice, client, client, change, change,
    hasProperty, isSettable, getSize, getData, setData, startIO, stopIO, zeroTimeStamp, willDo, nothing, doIO, nothing};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT queryInterface(void *, REFIID id, LPVOID *out) {
    CFUUIDRef u = CFUUIDCreateFromUUIDBytes(nullptr, id);
    const bool ok = u && (CFEqual(u, IUnknownUUID) || CFEqual(u, kAudioServerPlugInDriverInterfaceUUID));
    if (u) CFRelease(u);
    if (!ok || !out) return E_NOINTERFACE;
    *out = &gInterfacePtr;
    return 0;
}

extern "C" __attribute__((visibility("default"))) void *RedNaviAudioFactory(CFAllocatorRef, CFUUIDRef type) {
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &gInterfacePtr : nullptr;
}
