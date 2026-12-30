// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The provider of the second desktop, its hardware pointer, and what RedNaviFB tells macOS about its screen (cut out by desktop_extract.py). Nothing meant for one screen may reach the other.
#undef NDEBUG
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include "hdmi_rates.h"
#include "rn_dsc.h"
#include "rn_scanout_layout.h"
#include "rn_stage.h"
#include "rn_uapi.h"

using IOReturn = int; using IOIndex = int; using UInt32 = uint32_t; using IOSelect = uint32_t; using IOOptionBits = uint32_t; using UInt8 = uint8_t; using IOByteCount = size_t;
enum { kIOReturnSuccess, kIOReturnNotReady, kIOReturnUnsupported, kIOReturnBadArgument, kIOReturnUnsupportedMode, kIODDCBlockTypeEDID, kIOReturnBusy, kIOReturnNotFound, kIOReturnNoResources };
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(x)
#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define IOLog(...) do { } while (0)
#define OSTypeAlloc(T) new T
#define OSSafeReleaseNULL(x) do { x = nullptr; } while (0)
struct OSObject { virtual ~OSObject() {} void release() {} void retain() {} };
struct OSSymbol { std::string s; bool isEqualTo(const char *c) const { return s == c; } const char *getCStringNoCopy() const { return s.c_str(); } };
struct OSNumber : OSObject { uint64_t v; explicit OSNumber(uint64_t n) : v(n) {} };
struct OSData : OSObject { std::vector<uint8_t> v; void release() {}
    static OSData *withBytes(const void *b, size_t n) { OSData *d = new OSData; d->v.assign(static_cast<const uint8_t *>(b), static_cast<const uint8_t *>(b) + n); return d; }
    size_t getLength() { return v.size(); } const void *getBytesNoCopy() { return v.data(); } };
static OSObject yes, no, *kOSBooleanTrue = &yes;
struct IOService : OSObject {
    IOService *up {nullptr};
    std::map<std::string, OSObject *> p;
    std::vector<IOService *> kids;
    bool registered {false};
    bool init() { return true; }
    bool attach(IOService *to) { up = to; to->kids.push_back(this); return true; }
    int times {0}; void registerService() { registered = true; times++; }
    uint64_t getRegistryEntryID() { return 0x1000002fb; }
    void setProperty(const char *k, OSObject *o) { p[k] = o; }
    void setProperty(const char *k, bool b) { p[k] = b ? &yes : &no; }
    void setProperty(const char *k, unsigned long long n, unsigned) { p[k] = new OSNumber(n); }
    IOService *getProvider() { return up; }
    OSObject *getProperty(const char *k) { return p.count(k) ? p[k] : nullptr; } OSObject *copyProperty(const char *k) { return getProperty(k); }
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return 77; }       // IOKit's own
};
struct IOLock { bool held; };
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
static constexpr uint64_t kRNVramMcBase = 0x8000000000ull;
static constexpr uint32_t kRNHwIdDmu = 0, B2 = 0x34c0;
static uint32_t image[2][64 * 64];
static constexpr const char *kRNDefaultsKey = "rednavi-defaults", *kRNBootSetKey = "rednavi-boot-set";
enum { kIOPCIConfigBaseAddress0 = 0x10, kRNVramBar = 0 };
struct IODeviceMemory { uint64_t len; uint64_t getLength() { return len; } uint64_t getPhysicalAddress() { return 0x840000000; } };
struct IOPCIDevice : IOService { IODeviceMemory bar {256u << 20}; IODeviceMemory *getDeviceMemoryWithRegister(int r) { return r == 0x10 ? &bar : nullptr; } };
static rn_mode baseMode;
#define rn_base_mode test_base_mode
#define rn_pitch_pixels test_pitch_pixels
static const rn_mode *rn_base_mode() { return &baseMode; }
static uint32_t rn_pitch_pixels(uint32_t width) { return width; }
static uint32_t dualFb;
static bool bootArg(const char *n, void *v, int) { assert(!strcmp(n, "rednavi_dual_fb")); if (dualFb) *static_cast<uint32_t *>(v) = dualFb; return dualFb; }
class RedNaviHead;
static constexpr uint64_t kRNCursor1VramOff = 0x0A210000;
using thread_call_param_t = void *;
using thread_call_t = void (*)(void *, void *);
static thread_call_t thread_call_allocate(thread_call_t f, void *self) { assert(self); return f; }
struct RedNaviProbe : IOService {
    rn_dual::Auto headAuto {}; thread_call_t headCall {nullptr}; void headWork() {}
    bool headOut {false}, rateList {false}; void headMake(); int bootDefaults {1};
    bool hdmiPipe {true}, dpActive {false}, dpFirst {false}; int selIndex {4}; unsigned firstModes(rn_dual::ListMode *) const; void firstScreenList(rn_dual::ListMode *, unsigned &);
    rn_edid_info edidInfo {}; RedNaviProbe() { edidInfo.mode_count = 6; edidInfo.modes[3] = rn_dual::mode_60; edidInfo.modes[4] = rn_dual::mode_144; edidInfo.modes[5] = rn_dual::mode_165; }
    int dpModeIndex(uint32_t hz) const { return hz == 60 ? 3 : hz == 144 ? 4 : hz == 165 && has165 ? 5 : -1; } bool has165 {false};
    uint32_t dpMaxRate {0x14}, dpDsc {0}; uint8_t dpLanes {4}; bool dpFast {false}; unsigned dpTries(const rn_mode &, rn_dp::Try out[3]) const;
    IOPCIDevice *pci {nullptr}; RedNaviHead *headObj {nullptr}; bool fbReady {true}, board {true};
    bool dualBoard(uint32_t *) { return board; }
    void headPublish(), headShowMode(IOService *), headList(IOService *), listPublish(IOService *, const void *, uint32_t);
    bool hdmiFast {false}, head2Tmds {false}; rn_dual::HdmiRates hdmiRates[2] {}; uint32_t headBootHz {60}, headRates {0};
    bool headMenu {false}, dark {false}; std::vector<uint32_t> asked;
    IOReturn headSetHz(uint32_t hz) { asked.push_back(hz); return kIOReturnBusy; }
    bool headDark(uint32_t head) const { return head && dark; }
    IOLock lock {false}, *modeLock = &lock;
    struct Map { uint32_t *at; uint64_t getVirtualAddress() { return reinterpret_cast<uint64_t>(at); } } map[2] {{image[0]}, {image[1]}};
    bool pipeReady {true};
    rn_stage::Pool stage;
    rn_mode selMode = rn_dual::mode_60, head2Mode = rn_dual::mode_60;
    const rn_dual::Capture *head2Capture {nullptr};
    struct CursorPlane { Map *map; bool have, attrsDone; uint32_t w, h; int32_t x, y; bool visible; uint32_t images, moves; } cursor[2] {{&map[0], false, false, 0, 0, 0, 0, false, 0, 0}, {&map[1], false, false, 0, 0, 0, 0, false, 0, 0}};
    static constexpr uint32_t kRNCursorBytes = 64 * 64 * 4;
    bool inheritPipe {false}, dcn321Pipe1Active {false}; rn_mode dcn321Pipe1Mode {};
#include "desktop_members.inc"
    bool cursorActive(uint32_t) const; void cursorSnapshot(uint32_t, uint32_t [13]); void cursorPublish(uint32_t, const uint32_t *) { assert(!lock.held); }
    uint32_t gpuDirect {0}; std::map<uint32_t, uint32_t> seen; void recordSurfHead(uint32_t id, uint32_t head) { seen[id] = head; }
    bool lookupSurfHead(uint32_t id, uint32_t *head) { if (!seen.count(id)) return false; *head = seen[id]; return true; }
    std::vector<std::array<uint32_t, 4>> asks;                       // what the client passed on: which function, head or surface, IOSurface
    IOReturn answer {kIOReturnSuccess};
    IOReturn leaseStaged(uint32_t id, uint32_t head, uint32_t *s) { asks.push_back({0, head, id, 0}); if (answer == kIOReturnSuccess) *s = head * 3 + 2; return answer; }
    IOReturn commitStaged(uint32_t s, uint32_t id) { asks.push_back({1, s, id, 0}); return kIOReturnSuccess; }
    IOReturn leaseStagedPipe1(uint32_t id, uint32_t *s) { asks.push_back({2, 1, id, 0}); *s = 1; return kIOReturnSuccess; }
    IOReturn commitStagedPipe1(uint32_t s, uint32_t id) { asks.push_back({3, s, id, 0}); return kIOReturnSuccess; }
    IOReturn presentStagedPipe1(uint32_t) { assert(false); return 0; }
    std::map<uint32_t, uint32_t> r;
    std::vector<std::pair<uint32_t, uint32_t>> presented;
    bool ipBase(uint32_t, uint32_t *b, int) const { *b = B2; return true; }
    uint32_t rd(uint32_t byte) { assert(lock.held); const uint32_t d = byte / 4 - B2; reads.push_back(d); return r.count(d) ? r[d] : 0; } std::vector<uint32_t> reads;
    void wr(uint32_t byte, uint32_t v) { assert(lock.held); r[byte / 4 - B2] = v; }
    IOReturn presentStaged(uint32_t id, uint32_t head) { presented.push_back({id, head}); return kIOReturnSuccess; }
    IOReturn cursorImage(uint32_t, const uint32_t *, uint32_t, uint32_t);
    IOReturn cursorState(uint32_t, int32_t, int32_t, bool);
    void cursorProgram(uint32_t, bool);
};
struct Client {                                                      // the user client's part for RN_UC_PRESENT
    RedNaviProbe *gpuOwner; uint32_t stageIdLo {0}, stageIdHi {0}; rn_uc_present_result out {};
    struct { void *structureOutput; } answer {&out}, *args = &answer;
    IOReturn present(const rn_uc_present *);
    IOReturn say(uint32_t surface) { const rn_uc_present in {surface, 0}; return present(&in); }
};
#include "desktop_body.inc"

static std::string nvram; static bool mapFails; static const int gIODTPlane = 0;
struct OSString : OSObject { std::string s; static OSString *withCString(const char *c) { OSString *o = new OSString; o->s = c; return o; } };
struct IORegistryEntry { static IORegistryEntry *fromPath(const char *, int) { static IORegistryEntry e; return &e; } void release() {} void setProperty(const char *k, OSString *v) { assert(!strcmp(k, "rednavi-trace-console")); nvram = v->s; } };
struct IOMemoryMap { uint64_t at; int refs {1}; uint64_t getVirtualAddress() { return at; } void release() { refs--; } };
struct IOMemoryDescriptor { uint64_t at; static IOMemoryDescriptor *withPhysicalAddress(uint64_t a, size_t, int) { return new IOMemoryDescriptor {a}; } IOMemoryMap *map(int) { return mapFails ? nullptr : new IOMemoryMap {at}; } void release() {} };
struct PE_Video { uint64_t v_baseAddr, v_rowBytes, v_width, v_height, v_depth; int v_scale, v_display; };
enum { kIODirectionInOut, kIOMapWriteCombineCache, kPEScaleFactor1x, kPEGraphicsMode, kPEEnableScreen };
struct IOPlatformExpert { PE_Video v {}; int sets {0}; void setConsoleInfo(PE_Video *x, int) { v = *x; sets++; } } machine;
static void bzero_(void *p, size_t n) { memset(p, 0, n); }
#define bzero bzero_
#define kRNFbMaxModes 64
struct IOFramebuffer { int closed {0}; virtual void close() { closed++; } virtual ~IOFramebuffer() {} };
struct AMDRedNaviFB : IOFramebuffer {
    IOService *up; IOService *getProvider() const { return up; } IOPlatformExpert *getPlatform() { return &machine; }
    uint32_t headIndex; uint64_t scanoutPhys {0}; uint32_t fbWidth {1920}, fbHeight {1080}, fbPitch {7680}, fbRefresh {60};
    struct ModeEntry { uint32_t w, h, refresh, probeIndex; }; ModeEntry modes[kRNFbMaxModes] {{1920, 1080, 60, 60}}; uint32_t modeCount {1}, curMode {0};
    AMDRedNaviFB(IOService *s, uint32_t h) : up(s), headIndex(h) { told = false; }
    static bool readNumber(IOService *s, const char *k, uint64_t *v) { OSNumber *n = dynamic_cast<OSNumber *>(s->getProperty(k)); if (n) *v = n->v; return n; }
    using Proc = void (*)(OSObject *, void *);
    Proc connProc {nullptr}; OSObject *connTarget {nullptr}; void *connRef {nullptr};
#undef APPLE_KEXT_OVERRIDE
#define APPLE_KEXT_OVERRIDE
#include "desktop_fb.inc"
};
AMDRedNaviFB *AMDRedNaviFB::screens[2];
static int changes;

static std::map<uint32_t, std::string> names() {                     // base 2 dword -> name
    std::map<uint32_t, std::string> n; std::ifstream in("tools/dcn32_reglist.txt"); std::string name, at;
    while (in >> name >> at) if (name[0] == 'C' || name[0] == 'H') n[static_cast<uint32_t>(std::stoul(at, nullptr, 16))] = name;
    return n;
}

int main() {
    RedNaviProbe p; RedNaviHead h; h.initWithOwner(&p, 1); h.probe = &p;
    const auto call = [&h](const char *f, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        const OSSymbol s {f};
        return h.callPlatformFunction(&s, true, reinterpret_cast<void *>(a), reinterpret_cast<void *>(b), reinterpret_cast<void *>(c), nullptr);
    };
    // Frames: always the second head's, and always "the card draws them", so that the accelerator never copies into memory that may be HDMI's.
    uint32_t direct = 0;
    assert(call("rednavi-gpu-frames", reinterpret_cast<uint64_t>(&direct)) == kIOReturnSuccess && direct == 1 && call("rednavi-gpu-present", 42) == kIOReturnSuccess);
    assert(p.presented == (std::vector<std::pair<uint32_t, uint32_t>> {{42, 1}}));
    assert(call("rednavi-record-surface", 43) == kIOReturnSuccess && p.seen.at(43) == 1);
    assert(call("rednavi-set-mode", 165) == kIOReturnBusy && p.asked == std::vector<uint32_t> {165});       // the rate, and the answer goes back
    assert(call("rednavi-head-publish") == kIOReturnUnsupported && call("rednavi-anything") == kIOReturnUnsupported && call("IOPlatform") == 77);      // nothing of the probe's own head
    { RedNaviHead alone; const OSSymbol s {"rednavi-gpu-present"}; assert(alone.callPlatformFunction(&s, true, nullptr, nullptr, nullptr, nullptr) == kIOReturnNotReady); }

    // The commands of the plug-in, as rn_uapi.h has them for two heads. The second head's surfaces are numbered from 0 there, and from 3 in the driver.
    for (const bool inherit : {false, true}) {
        RedNaviProbe q; q.inheritPipe = inherit; Client c {&q};
        const uint32_t id = 0x12345678; using Ask = std::array<uint32_t, 4>;
        assert(!c.say(RN_PRESENT_ID_LO | 0x5678) && !c.say(RN_PRESENT_ID_HI | 0x1234) && q.asks.empty());
        assert(c.say(RN_PRESENT_QUERY_HEAD) == kIOReturnNotFound); q.recordSurfHead(id, 1); assert(!c.say(RN_PRESENT_QUERY_HEAD) && c.out.status == 1);
        assert(!c.say(RN_PRESENT_LEASE) && c.out.status == 2 && q.asks.back() == (Ask {0, 0, id, 0}));
        assert(!c.say(RN_PRESENT_LEASE_P1) && c.out.status == (inherit ? 1 : 2) && q.asks.back() == (inherit ? Ask {2, 1, id, 0} : Ask {0, 1, id, 0}));
        assert(!c.say(RN_PRESENT_COMMIT | 1) && q.asks.back() == (Ask {1, 1, id, 0}));
        assert(!c.say(RN_PRESENT_COMMIT_P1 | 2) && q.asks.back() == (inherit ? Ask {3, 2, id, 0} : Ask {1, 5, id, 0}));
        q.answer = kIOReturnNoResources; assert(c.say(RN_PRESENT_LEASE) == kIOReturnNoResources && !c.out.status);
        if (!inherit) { assert(c.say(RN_PRESENT_LEASE_P1) == kIOReturnNoResources && !c.out.status); const size_t n = q.asks.size(); assert(c.say(RN_PRESENT_COMMIT_P1 | 3) == kIOReturnBadArgument && q.asks.size() == n); }
    }

    // The first screen's list with rednavi_dual_fb=1: only what ran beside another screen. Without it, or with a signal that cannot stay beside one: the monitor's list.
    for (int without = 0; without < 6; without++) {
        RedNaviProbe q; rn_dual::ListMode list[33] = {{1, 2, 3, 4}, {5, 6, 7, 8}}; unsigned n = 2;
        dualFb = without == 1 ? 0 : without == 2 ? 2 : 1; q.hdmiPipe = without != 3; q.dpActive = without == 4; if (without == 5) q.selMode.hactive = 1280;
        q.firstScreenList(list, n); dualFb = 0;
        assert(q.rateList == !without && (without ? n == 2 && list[1].w == 5 : n == 1 && list[0].w == 1920 && list[0].h == 1080 && list[0].refresh == 60 && list[0].index == 4));
    }
    {   // rednavi_dp_first: DisplayPort first, with the rates seen beside HDMI. A link that cannot carry another: the one that runs.
        for (const bool fast : {true, false}) for (const uint32_t now : {144u, 165u}) for (const bool has165 : {true, false}) {
            if (now == 165 && !has165) continue;
            RedNaviProbe q; dualFb = 1; q.dpActive = q.dpFirst = true; q.has165 = has165; q.dpLanes = fast ? 4 : 0; q.selMode = rn_dual::rate(now)->mode; q.selIndex = now == 144 ? 4 : 5;
            rn_dual::ListMode l[33]; unsigned k = 2; q.firstScreenList(l, k);
            assert(q.rateList && l[0].refresh == 144 && l[0].index == 4 && k == 1 + fast + (has165 && (fast || now == 165)));
            if (fast) assert(l[1].refresh == 60 && l[1].index == 3);
            if (k > 1 && has165) assert(l[k - 1].refresh == 165 && l[k - 1].index == 5);
        }
        {   // The real check of the link: above the HDMI limit only the exact timing Linux ran, only as the first screen, sent as Linux sent it.
            RedNaviProbe q; rn_dp::Try way[3] {}; rn_mode other = rn_dual::mode_165; other.vfp++; other.vtotal++;
            assert(!q.dpTries(rn_dual::mode_165, way) && q.dpTries(rn_dual::mode_144, way)); q.dpFirst = true;
            assert(q.dpTries(rn_dual::mode_165, way) && way[0].rate == 0x14 && way[0].bpc == 8 && !way[0].onePixel && !way[0].dsc && !q.dpTries(other, way));
            const rn_dp::Format f = rn_dp::format(rn_dual::mode_165, 8, false);
            assert(f.dtoPhase == 0xb5a7e80 && static_cast<uint64_t>(rn_dual::mode_165.pclk_khz) * 0x8000 / (0x14 * 27000) == 0x5a4d);     // s1_beside165 of 2026-12-28
            q.dpFast = true; q.dpFirst = false; assert(q.dpTries(other, way));
        }
        dualFb = 0;
    }

    // Publishing it. The family takes the framebuffers among the PCI device's children and their children, in that order and no deeper: HDMI's has to be the first, this one the second.
    baseMode.hactive = 1920; baseMode.vactive = 1080; baseMode.refresh_hz = 60; baseMode.htotal = 2200; baseMode.vtotal = 1125; baseMode.pclk_khz = 148500;
    for (int without = 0; without < 6; without++) {
        IOPCIDevice pci; RedNaviProbe q; IOService hdmi, dp; q.pci = &pci; q.attach(&pci); hdmi.attach(&q);
        const rn_mode keep = baseMode;
        dualFb = without == 1 ? 0 : without == 2 ? 2 : 1; q.board = without != 3; q.fbReady = without != 4;
        if (without == 5) baseMode.hactive = 1280;
        q.headPublish(); q.headPublish();
        baseMode = keep;
        assert(!q.headObj == !!without && pci.kids.size() == (without ? 1u : 2u) && !q.headCall == !!without && q.headAuto.want == !without);
        if (without) continue;
        IOService *head = pci.kids[1];
        assert(head->registered && head->p.at("fb-connected") == &no && head->p.at("rednavi-fb-ready") == &yes);
        assert(static_cast<OSNumber *>(head->p.at("fb-pitch"))->v == 7680 && static_cast<OSNumber *>(head->p.at("fb-scanout-phys"))->v == 0x840000000 + kRNHighVramOff);
        assert(static_cast<OSNumber *>(head->p.at("fb-refresh"))->v == 60 && !memcmp(static_cast<OSData *>(head->p.at("fb-timing"))->v.data(), &rn_dual::mode_60, sizeof(rn_mode)));
        assert(static_cast<OSData *>(head->p.at("fb-modes"))->v.size() == 16 && static_cast<OSNumber *>(head->p.at("fb-current-mode"))->v == 60);      // no menu without the boot-arg
        {   // Made early, with DP-1 on: nothing is registered before RedNaviFB asks, and then it is there with its screen, once.
            IOPCIDevice bus; RedNaviProbe f; f.pci = &bus; f.headMake(); IOService *early = bus.kids.at(0);
            assert(f.headObj && f.headAuto.want && !early->registered && !early->p.count("rednavi-fb-ready")); early->setProperty("fb-connected", true);
            f.headPublish(); f.headPublish(); assert(bus.kids.size() == 1 && early->times == 1 && early->p.at("rednavi-fb-ready") == &yes && early->p.at("fb-connected") == &yes);
        }
        {   // A monitor is known: only what it has, in the same order, and over HDMI its own list. The rate at boot stays in: a list without it would leave macOS on a mode that is gone.
            IOPCIDevice bus; RedNaviProbe f; f.pci = &bus; f.head2Mode = rn_dual::mode_144; f.headMenu = f.hdmiFast = true; f.headMake(); IOService *second = bus.kids.at(0);
            const auto shows = [&] { f.headList(second); const auto &d = static_cast<OSData *>(second->p.at("fb-modes"))->v; std::vector<rn_dual::ListMode> l(d.size() / sizeof(rn_dual::ListMode)); memcpy(l.data(), d.data(), d.size()); return l; };
            assert(shows().size() == 3); f.headRates = 3; auto l = shows(); assert(l.size() == 2 && l[0].refresh == 144 && l[1].refresh == 60); f.headRates = 1; assert(shows().size() == 2);
            f.head2Tmds = true; f.hdmiRates[1].count = 1; f.hdmiRates[1].mode[0] = rn_dual::mode_60; l = shows(); assert(l.size() == 1 && l[0].refresh == 60 && l[0].index == 60);
        }
        {   // rednavi_dual_hz=144: that rate first, which macOS takes for the default, then the others.
            IOPCIDevice bus; RedNaviProbe f; f.pci = &bus; f.head2Mode = rn_dual::mode_144; f.head2Capture = &rn_dual::rate(144)->capture; f.headMenu = true; f.headPublish();
            uint32_t list[12]; assert(static_cast<OSData *>(bus.kids.at(0)->p.at("fb-modes"))->v.size() == sizeof(list)); IOService *fast = bus.kids.at(0);
            memcpy(list, static_cast<OSData *>(fast->p.at("fb-modes"))->v.data(), sizeof(list));
            assert(list[0] == 1920 && list[1] == 1080 && list[2] == 144 && list[3] == 144 && static_cast<OSNumber *>(fast->p.at("fb-current-mode"))->v == 144 && static_cast<OSNumber *>(fast->p.at("fb-refresh"))->v == 144);
            for (int i : {1, 2}) assert(list[4 * i] == 1920 && list[4 * i + 1] == 1080 && list[4 * i + 2] == (i == 1 ? 60u : 165u) && list[4 * i + 3] == list[4 * i + 2]);
            assert(!memcmp(static_cast<OSData *>(fast->p.at("fb-timing"))->v.data(), &rn_dual::mode_144, sizeof(rn_mode)));
        }
        assert(static_cast<OSNumber *>(head->p.at("head-index"))->v == 1 && head->p.count("rednavi-boot-set") && static_cast<OSNumber *>(head->p.at("controller-registry-id"))->v == q.getRegistryEntryID());
        const OSSymbol s {"rednavi-gpu-present"};
        assert(head->callPlatformFunction(&s, true, reinterpret_cast<void *>(7), nullptr, nullptr, nullptr) == kIOReturnSuccess && q.presented.back() == std::make_pair(7u, 1u));
        dp.attach(head);
        std::vector<IOService *> found;
        for (IOService *kid : pci.kids) for (IOService *k : kid->kids) if (k == &hdmi || k == &dp) found.push_back(k);
        assert(found == (std::vector<IOService *> {&hdmi, &dp}));
    }

    // The pointer. Before the second screen is on, nothing of it reaches the card.
    std::vector<uint32_t> arrow(64 * 64, 0xff112233), hand(64 * 64, 0xff445566);
    const uint64_t size = 32u << 16 | 24;
    assert(call("rednavi-cursor-image", reinterpret_cast<uint64_t>(arrow.data()), size) == kIOReturnSuccess && call("rednavi-cursor-state", 100, 200, 1) == kIOReturnSuccess && p.r.empty() && p.reads.empty());
    assert(p.cursorImage(0, hand.data(), 16, 16) == kIOReturnSuccess && p.cursorState(0, -4, 30, true) == kIOReturnSuccess);
    assert(image[0][0] == hand[0] && image[0][4095] == hand[0] && image[1][0] == arrow[0] && image[1][4095] == arrow[0]);
    const auto first = p.r; p.r.clear();
    assert(rn_stage::head_on(p.stage, 0) && call("rednavi-cursor-state", 101, 201, 1) == kIOReturnSuccess);
    const auto second = p.r;
    // The same registers of the other pipe, by name.
    const auto n = names();
    assert(first.size() == second.size() && first.size() == 10);
    auto i = first.begin();
    for (const auto &x : second) {
        std::string a = n.at(i->first), b = n.at(x.first); i++;
        for (const char *digit : {"HUBPREQ0", "CURSOR0_0", "CNVC_CUR0"}) if (!a.compare(0, strlen(digit), digit)) a[strlen(digit) - 1] = '1';
        if (a != b) fprintf(stderr, "%s, wanted %s\n", b.c_str(), a.c_str());
        assert(a == b);
    }
    assert(second.at(0x755) == static_cast<uint32_t>(first.at(0x679) + 0x4000) && second.at(0x756) == 0x80 && second.at(0x758) == (101u << 16 | 201) && (second.at(0x754) & 1) && (second.at(0xe5c) & 1));
    assert(first.at(0x67c) == 30 && first.at(0x67d) == 4u << 16);
    // The pointer's offset is in 50 MHz cycles of its own screen's pixel clock.
    p.dark = true; p.r.clear(); assert(call("rednavi-cursor-state", 900, 5, 1) == kIOReturnSuccess && p.r.empty() && p.cursor[1].x == 900); p.dark = false;     // between two rates: noted, not written
    p.head2Mode = rn_dual::mode_144; p.r.clear(); assert(call("rednavi-cursor-state", 1000, 5, 1) == kIOReturnSuccess && p.r.at(0x75b) == 1000 * 50000 / 325670);
    p.head2Mode = rn_dual::mode_60;
    p.r.clear(); assert(call("rednavi-cursor-state", static_cast<uint64_t>(int64_t(-3)), 5, 1) == kIOReturnSuccess && p.r.at(0x758) == 5 && p.r.at(0x759) == 3u << 16);
    assert(call("rednavi-cursor-state", 1, 1, 0) == kIOReturnSuccess && !(p.r.at(0x754) & 1) && !(p.r.at(0xe5c) & 1) && !p.r.count(0x678) && !p.r.count(0xcf1) && p.cursor[0].x == -4);
    p.stage.heads[1] = {}; p.r.clear(); assert(call("rednavi-cursor-state", 9, 9, 1) == kIOReturnSuccess && p.r.empty());
    assert(call("rednavi-cursor-image", reinterpret_cast<uint64_t>(arrow.data()), 65u << 16 | 1) == kIOReturnBadArgument && !p.lock.held);

    // A board that inherits the firmware's pipe: its second pointer is its own pipe's, with the image where that driver keeps it.
    { RedNaviProbe q; q.inheritPipe = q.dcn321Pipe1Active = true; q.dcn321Pipe1Mode = rn_dual::mode_144; assert(!q.cursorImage(1, arrow.data(), 8, 8) && !q.cursorState(1, 1000, 5, true) && q.r.at(0x755) == static_cast<uint32_t>(kRNCursor1VramOff) && q.r.at(0x75b) == 1000 * 50000 / 325670); }

    // RedNaviFB. HDMI's provider says nothing about a connection: it has one, as before.
    OSData edid; edid.v.assign(256, 7); edid.v[128] = 9;
    uint8_t block[128]; size_t len = sizeof(block);
    AMDRedNaviFB fb0 {&p, 0}; p.p["edid"] = &edid;
    assert(fb0.connected() && fb0.hasDDCConnect(0) && !fb0.getDDCBlock(0, 2, kIODDCBlockTypeEDID, 0, block, &len) && block[0] == 9);
    for (uint32_t b : {0u, 3u, 0x02000000u, 0x02000001u, UINT32_MAX}) assert(fb0.getDDCBlock(0, b, kIODDCBlockTypeEDID, 0, block, &len) == kIOReturnUnsupported);
    AMDRedNaviFB fb {&h, 1}; h.p["fb-connected"] = &no; h.p["edid"] = &edid;
    assert(!fb.connected() && !fb.hasDDCConnect(0) && fb.getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, block, &len) == kIOReturnUnsupported);
    fb.followCard(); assert(!changes);
    // A change before macOS listens is told as soon as it does, and each one once.
    h.p["fb-connected"] = &yes; fb.followCard(); assert(!changes && fb.hasDDCConnect(0));
    fb.connTarget = &h; fb.connRef = &p;
    fb.connProc = [](OSObject *, void *) { changes++; };
    fb.followCard(); fb.followCard(); assert(changes == 1);
    h.p["fb-connected"] = &no; fb.followCard(); fb.followCard(); assert(changes == 2 && !fb.connected());
    // Another monitor on a framebuffer without a screen: told with the screen. On one that stays connected: once, so that macOS reads its name again.
    OSData other = edid; other.v[10] = 1; h.p["edid"] = &other; fb.followCard(); assert(changes == 2);
    h.p["fb-connected"] = &yes; fb.followCard(); fb.followCard(); assert(changes == 3);
    h.p["edid"] = &edid; fb.followCard(); fb.followCard(); assert(changes == 4);
    // Another list: the mode the card runs, and macOS is told. The same list again is nothing.
    using Mode = AMDRedNaviFB::ModeEntry; const Mode hdmi[] = {{1920, 1080, 60, 60}, {1920, 1080, 120, 120}, {1920, 1080, 144, 144}};
    h.p["fb-modes"] = OSData::withBytes(hdmi, sizeof(hdmi)); h.setProperty("fb-current-mode", 144ull, 32); h.setProperty("fb-refresh", 144ull, 32);
    fb.followCard(); fb.followCard(); assert(changes == 5 && fb.modeCount == 3 && fb.curMode == 2 && fb.fbRefresh == 144);
    h.setProperty("fb-current-mode", 60ull, 32); h.setProperty("fb-refresh", 60ull, 32); fb.followCard(); assert(changes == 5 && fb.fbRefresh == 60);      // a held request carried out: the blank clock follows
    h.p["edid"] = &other; fb.followCard(); assert(changes == 6 && fb.curMode == 0);
    // The kernel's text goes to the first screen, whichever of the two closes; to the second when it is the only one there. With one framebuffer nothing is touched.
    fb0.scanoutPhys = 0x8000000; fb.scanoutPhys = 0xd000000; fb0.close(); assert(fb0.closed == 1 && !machine.sets);
    AMDRedNaviFB::screens[0] = &fb0; fb0.close(); assert(fb0.closed == 2 && !machine.sets);
    AMDRedNaviFB::screens[0] = &fb0; AMDRedNaviFB::screens[1] = &fb;
    for (AMDRedNaviFB *closing : {&fb, &fb0}) { closing->close(); closing->keepNote(); assert(machine.v.v_baseAddr == 0x8000000 && machine.v.v_rowBytes == 7680 && machine.v.v_height == 1080); }
    assert(machine.sets == 2 && nvram == "from 0, to 0 1920x1080");
    p.p["fb-connected"] = &no; fb.close(); assert(machine.v.v_baseAddr == 0xd000000); fb.keepNote(); assert(nvram == "from 1, to 1 1920x1080");
    IOMemoryMap *const kept = fb.consoleMap; mapFails = true; fb.close(); assert(machine.sets == 3 && fb.consoleMap == kept && kept->refs == 1 && fb.closed == 3);
    puts("desktop_test: ok");
}
