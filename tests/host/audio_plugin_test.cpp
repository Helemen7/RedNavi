// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The plug-in against a pretended driver: every property as CoreAudio asks for it, the clock, the samples in the ring.
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include "../../RedNavi/rn_audio.h"
extern int32_t gFakeRing[]; extern double gFakeNow, gFakeRate; extern bool gFakeStarted, gFakeMonitor; void gFakeLook();
extern "C" void *RedNaviAudioFactory(CFAllocatorRef, CFUUIDRef);
static int bad;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); bad++; } } while (0)
static int listChanged;
static OSStatus changed(AudioServerPlugInHostRef, AudioObjectID o, UInt32, const AudioObjectPropertyAddress *a) { if (o == kAudioObjectPlugInObject && a->mSelector == kAudioPlugInPropertyDeviceList) listChanged++; return 0; }
static OSStatus copyS(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *o) { *o = nullptr; return 0; }
static OSStatus writeS(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef) { return 0; }
static OSStatus delS(AudioServerPlugInHostRef, CFStringRef) { return 0; }
static OSStatus reqS(AudioServerPlugInHostRef, AudioObjectID, UInt64, void *) { return 0; }
int main() {
    const AudioServerPlugInHostInterface host = {changed, copyS, writeS, delS, reqS};
    void *u = RedNaviAudioFactory(nullptr, kAudioServerPlugInTypeUUID);
    CHECK(u);
    AudioServerPlugInDriverRef d = nullptr;
    CHECK(!(*static_cast<IUnknownVTbl **>(u))->QueryInterface(u, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), reinterpret_cast<void **>(&d)) && d);
    CHECK(!(*d)->Initialize(d, &host));
    const std::vector<AudioObjectPropertySelector> ask[5] = {
        {'bcls','clas','stdv','lmak','ownd','box#','dev#','uidd','rsrc'},
        {'bcls','clas','stdv','lnam','lmak','ownd','uid ','muid','tran','akin','clkd','livn','goin','ctrl','nsrt','nsr#','dflt','sflt','ltnc','stm#','saft','hidn','dch2','srnd','ring'},
        {'bcls','clas','stdv','ownd','sact','sdir','term','schn','ltnc','sfmt','pft ','sfma','pfta'},
        {'bcls','clas','stdv','ownd','cscp','celm','lcsv','lcdv','lcdr','lcsd','lcds'},
        {'bcls','clas','stdv','ownd','cscp','celm','bcvl'}};
    unsigned n = 0;
    for (AudioObjectID o = 1; o <= 5; o++) for (AudioObjectPropertySelector s : ask[o - 1]) {
        AudioObjectPropertyAddress a = {s, kAudioObjectPropertyScopeGlobal, 0};
        UInt32 size = 0, got = 0; Boolean set = 0;
        char name[5] = {char(s >> 24), char(s >> 16), char(s >> 8), char(s), 0};
        if (!(*d)->HasProperty(d, o, 0, &a) || (*d)->IsPropertySettable(d, o, 0, &a, &set) || (*d)->GetPropertyDataSize(d, o, 0, &a, 0, nullptr, &size)) { printf("FAIL object %u has no %s\n", o, name); bad++; continue; }
        std::vector<UInt8> buf(size + 8, 0xee);
        if ((*d)->GetPropertyData(d, o, 0, &a, 0, nullptr, size, &got, buf.data()) || got != size || buf[size] != 0xee) { printf("FAIL object %u data of %s\n", o, name); bad++; }
        n++;
    }
    AudioObjectPropertyAddress x = {'xxxx', kAudioObjectPropertyScopeGlobal, 0};
    CHECK(!(*d)->HasProperty(d, 2, 0, &x) && !(*d)->HasProperty(d, 9, 0, &x));
    // no monitor on DisplayPort: the output goes after the third check and comes back with the first
    AudioObjectPropertyAddress dev = {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0};
    const auto outputs = [&] { UInt32 b = 99; CHECK(!(*d)->GetPropertyDataSize(d, 1, 0, &dev, 0, nullptr, &b)); return b / 4; };
    CHECK(outputs() == 1);
    gFakeMonitor = false;
    gFakeLook(); gFakeLook(); CHECK(outputs() == 1 && !listChanged);
    gFakeLook(); CHECK(!outputs() && listChanged == 1);
    gFakeLook(); CHECK(!outputs() && listChanged == 1);
    AudioObjectPropertyAddress byUid = {kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0};
    CFStringRef uid = CFSTR("RedNaviDisplayPortAudio"); AudioObjectID found = 9; UInt32 n4 = 0;
    CHECK(!(*d)->GetPropertyData(d, 1, 0, &byUid, sizeof(uid), &uid, 4, &n4, &found) && found == kAudioObjectUnknown);
    gFakeMonitor = true;
    gFakeLook(); CHECK(outputs() == 1 && listChanged == 2);
    CHECK(!(*d)->GetPropertyData(d, 1, 0, &byUid, sizeof(uid), &uid, 4, &n4, &found) && found == 2);
    AudioObjectPropertyAddress vol = {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0};
    Float32 full = 1; CHECK(!(*d)->SetPropertyData(d, 4, 0, &vol, 0, nullptr, 4, &full));
    UInt32 got; Float32 back = 0; CHECK(!(*d)->GetPropertyData(d, 4, 0, &vol, 0, nullptr, 4, &got, &back) && back == 1);
    // the clock: a card 80 ppm fast, asked every 512 frames with jitter
    gFakeRate = 48000 * 1.00008; gFakeNow = 1000.3;
    CHECK(!(*d)->StartIO(d, 2, 0) && gFakeStarted && !(*d)->StartIO(d, 2, 1));
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    const double tick = double(tb.numer) / tb.denom / 1e9;
    Float64 s0 = -1; UInt64 h0 = 0; double worst = 0, frameErr = 0; int stamps = 0; const double first = floor(gFakeNow * gFakeRate / 8192) * 8192;
    srand(1);
    for (double end = gFakeNow + 60; gFakeNow < end; gFakeNow += 0.0107 + (rand() % 100) * 1e-6 + (rand() % 500 == 0 ? 0.4 : 0)) {      // now and then a long pause
        Float64 s; UInt64 h, seed; (*d)->GetZeroTimeStamp(d, 2, 0, &s, &h, &seed);
        if (s != s0) {
            if (s0 >= 0) { CHECK(s > s0 && h > h0); }
            s0 = s; h0 = h; stamps++;
            if (stamps > 60) {
                const double truth = (first + s) / gFakeRate, e = fabs(h * tick - truth); if (e > worst) worst = e;
                frameErr = e * 48000;
            }
        } else CHECK(h == h0);
        CHECK(h * tick <= gFakeNow + 0.0005);
    }
    printf("audio_plugin_test: %d time stamps, worst error %.3f ms (the last one %.1f frames)\n", stamps, worst * 1e3, frameErr);
    CHECK(stamps > 300 && worst < 0.0006);
    float mix[1024]; for (int i = 0; i < 512; i++) { mix[2 * i] = 0.5f; mix[2 * i + 1] = -2.0f; }
    AudioServerPlugInIOCycleInfo c {};
    for (int k = 0; k < 2; k++) { c.mOutputTime.mSampleTime = 8192.0 * 7 - 100 + k * 512; (*d)->DoIOOperation(d, 2, 3, 0, kAudioServerPlugInIOOperationWriteMix, 512, &c, mix, nullptr); }
    CHECK(gFakeRing[(8092) * 2] > 0 && gFakeRing[8092 * 2] < 0x00200000 * 10);          // starts quietly
    CHECK(gFakeRing[(412 + 511) * 2] == 0x40000000 && gFakeRing[(412 + 511) * 2 + 1] == int32_t(0x80000100));
    CHECK(!(*d)->StopIO(d, 2, 1) && gFakeStarted && !(*d)->StopIO(d, 2, 0) && !gFakeStarted);
    printf("audio_plugin_test: %u properties, %d failures\n", n, bad);
    return bad != 0;
}
