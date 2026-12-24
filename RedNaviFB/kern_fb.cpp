// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// RedNaviFB: IOFramebuffer on top of the DCN scanout the probe brings up.
//
// The display hardware is lit by RedNaviProbe (linear XRGB8888). This class tells WindowServer where the surface
// is: an aperture over BAR0, which macOS maps as 256 MB, so the surface lives in the first 256 MB of VRAM. It lists
// the modes of the monitor's EDID (fb-modes, published by the probe) and a mode change is a platform function call
// to the probe ("rednavi-set-mode"), which reprograms the pipe. The cursor is the DCN cursor plane (the probe's platform functions "rednavi-cursor-image" and "rednavi-cursor-state"; boot-arg rednavi_hwcursor=0 keeps the software cursor). There is no gamma and no vertical
// blank interrupt yet. The firmware boot framebuffer (IONDRVFramebuffer) on the same PCI device would be listed by macOS as a
// second display (see docs/DP_BRINGUP.md); it is removed by default (rednavi_kill_boot_fb, mode 4 below; =0 keeps it). IOFramebuffer::terminate panics
// inside Apple's AppleUpstreamUserClient, so the removal bypasses it.
//
// This is a separate kext because IOGraphicsFamily sits in the system kernel collection and OpenCore can only
// link injected kexts against the boot collection. It matches the property RedNaviProbe sets after the replay
// (rednavi-fb-ready, only with the boot-arg rednavi_fb=1) and reads the surface location from the same node.

#include <stdarg.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include "../RedNavi/display_policy_io.h"
#include "../RedNavi/navi33_cursor.h"
#include "../RedNavi/navi33_dcn_vbl_irq.h"
#include "../RedNavi/rn_fb_interrupts.h"
#include "rn_fb_attr_policy.h"

#define kRNFbMaxModes 64

// Bit 4: vertical blank interrupts driven by a refresh-matched timer (with DCN phase correction when supported),
// bit 5: getVRAMRange gives the whole aperture and setApertureEnable succeeds,
// bit 6: ignore kDisabledInterruptState on VBL registrations (for display-link testing).
static uint32_t fbExp() {
    static uint32_t v, read;
    if (!read) { read = 1; PE_parse_boot_argn("rednavi_fb_exp", &v, sizeof(v)); }
    return v;
}
// The class name has to contain "AMD": CoreDisplay classifies the GPU of a framebuffer by substrings of its class name (Intel, AMD, AppleParavirt, NVDA); any other name counts as an unknown
// vendor, GetSystemGPUVendors then finds no GPU it knows and CoreDisplay does not use IOPresentment (the display surface has no IOSurface and WindowServer composes in software).
class AMDRedNaviFB : public IOFramebuffer {
    OSDeclareDefaultStructors(AMDRedNaviFB)

    uint64_t scanoutPhys {0};          // CPU physical address of the surface (BAR0 + offset)
    uint32_t fbWidth {1920}, fbHeight {1080}, fbPitch {7680}, fbRefresh {60};   // the mode on the wire

    struct ModeEntry { uint32_t w, h, refresh, probeIndex; };
    rn_mode fixedTiming {};            // validated wire timing of an inherited fixed-mode pipe
    bool fixedModeQueryAlias {false};  // true only on a verified single-mode inherited display
    bool hasModeTimings {false};       // true when the probe published per-mode fb-mode-timings
    ModeEntry modes[kRNFbMaxModes] {};
    uint32_t modeCount {0};
    uint32_t defaultMode {0};          // 0-based index of the preferred mode
    uint32_t ghostTries {0};
    uint32_t pmTries {0};
    rn_fb_attr::State attrState {};
    bool ghostGone {false};
    uint32_t curMode {0};              // index into modes[]; the mode id WindowServer sees is index + 1
    IOIndex curDepth {0};
    uint32_t gammaUpdates {0};
    char modeLog[16][64] {};
    uint32_t modeLogCount {0};

    void logMode(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(modeLog[modeLogCount % 16], sizeof(modeLog[0]), fmt, ap);
        va_end(ap);
        modeLogCount++;
        OSArray *a = OSArray::withCapacity(16);
        if (!a) return;
        for (uint32_t i = modeLogCount > 16 ? modeLogCount - 16 : 0; i < modeLogCount; i++) {
            if (OSString *s = OSString::withCString(modeLog[i % 16])) { a->setObject(s); s->release(); }
        }
        setProperty("fb-mode-log", a);
        a->release();
    }

    static bool hidpiOn() {
        static uint32_t v = 0, rd = 0;
        if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_hidpi", &v, sizeof(v)); }
        return v != 0;
    }

    static uint32_t pitchBytes(uint32_t w) { return ((w + 63u) & ~63u) * 4u; }       // matches rn_pitch_pixels in the probe

    // Diagnostics, published as the fb-diag property: what WindowServer asks and whether the surface changes.
    IOTimerEventSource *diagTimer {nullptr};
    IOTimerEventSource *vblTimer {nullptr};                          // at the mode's exact refresh rate while a vertical blank procedure is registered (bit 4)
    uint64_t vblNext {0};                                            // absolute time of its next tick
    uint64_t vblDeadline {0};                                        // 0 forces re-sync with DCN phase on next tick
    uint64_t vblPeriodNs {0};
    uint32_t vblTicks {0};
    bool vblPhaseUsed {false};
    // Seqlock-protected (vblLast, vblPeriod) pair read by getVBLTime() without blocking or tearing.
    volatile uint32_t vblSeq {0};
    volatile uint64_t vblLast {0}, vblPeriod {0};
    IOLock *interruptLock {nullptr};
    using VblTable = rn_fb::InterruptTable<IOFBInterruptProc, OSObject *>;
    VblTable interruptTable {};
    bool displayConnected {true};      // defaults true so RX 7800 XT stays connected
    uint32_t lastHpdGen {0};
    bool vrrEnabled {false};
    bool hwVblActive {false};
    rn_navi33::dcn_vbl_irq::TimestampSlot vblTimeSlot {};
    rn_navi33::dcn_vbl_irq::Watchdog vblWatchdog {};
    IOMemoryMap *diagMap {nullptr};
    volatile bool diagDirty {false};
    uint32_t calls[8] {};              // 0 aperture, 1 setAttr, 2 getAttr, 3 setConnAttr, 4 getConnAttr, 5 setMode, 6 cursor, 7 other
    uint32_t attrLog[16] {};           // ring of "kind << 28 | low 28 bits of selector"; selectors are fourcc, see attrRaw
    uint32_t attrRaw[16] {};
    uint32_t attrPos {0};

    void note(unsigned kind, uint32_t sel) {
        calls[kind]++;
        attrLog[attrPos & 15] = kind;
        attrRaw[attrPos & 15] = sel;
        attrPos++;
        // Defer BAR0 reads and IORegistry writes to the 1 Hz diagTimer so high-rate setCursorState() calls never stall vblTimer.
        diagDirty = true;
    }

    uint64_t activeModePeriodNs() {
        const ModeEntry &m = modes[curMode < modeCount ? curMode : 0];
        if (fixedTiming.pclk_khz && fixedTiming.htotal && fixedTiming.vtotal && curMode == 0)
            return (static_cast<uint64_t>(fixedTiming.htotal) * fixedTiming.vtotal * 1000000ull + fixedTiming.pclk_khz / 2) / fixedTiming.pclk_khz;
        if (hasModeTimings) {
            if (IOService *probe = getProvider()) {
                OSObject *property = probe->copyProperty("fb-mode-timings");
                if (OSData *mt = OSDynamicCast(OSData, property)) {
                    const size_t nTimings = mt->getLength() / sizeof(rn_mode);
                    if (m.probeIndex < nTimings) {
                        rn_mode rm {};
                        memcpy(&rm, static_cast<const uint8_t *>(mt->getBytesNoCopy()) +
                                    static_cast<size_t>(m.probeIndex) * sizeof(rn_mode), sizeof(rm));
                        if (rm.pclk_khz && rm.htotal && rm.vtotal) {
                            const uint64_t ns = (static_cast<uint64_t>(rm.htotal) * rm.vtotal * 1000000ull + rm.pclk_khz / 2) / rm.pclk_khz;
                            if (property) property->release();
                            if (ns >= 2000000ull && ns <= 50000000ull) return ns;
                            return 1000000000ull / (fbRefresh ? fbRefresh : 60u);
                        }
                    }
                }
                if (property) property->release();
            }
        }
        return 1000000000ull / (fbRefresh ? fbRefresh : 60u);
    }

    void publishVblStats() {
        setProperty("vbl-ticks", static_cast<uint64_t>(vblTicks), 32);
        setProperty("vbl-period-ns", vblPeriodNs, 64);
        setProperty("vbl-phase-used", vblPhaseUsed ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("fb-refresh", static_cast<uint64_t>(fbRefresh), 32);
    }

    void scheduleVBlank() {
        if (!vblTimer) return;
        uint64_t now = 0;
        clock_get_uptime(&now);
        uint64_t delayNs = 0, periodNs = activeModePeriodNs();
        bool phaseOk = false;
        if (IOService *probe = getProvider()) {
            uint64_t pd = 0, pp = 0;
            if (probe->callPlatformFunction("rednavi-dcn-vblank-phase", false, &pd, &pp, nullptr, nullptr) == kIOReturnSuccess &&
                pd > 0 && pp >= 2000000ull && pp <= 50000000ull) {
                delayNs = pd;
                periodNs = pp;
                phaseOk = true;
            }
        }
        vblPeriodNs = periodNs;
        vblPhaseUsed = phaseOk;
        uint64_t perAbs = 0;
        nanoseconds_to_absolutetime(periodNs, &perAbs);
        if (phaseOk) {
            uint64_t delayAbs = 0;
            nanoseconds_to_absolutetime(delayNs, &delayAbs);
            vblNext = now + delayAbs;
        } else if (vblDeadline == 0 || vblDeadline <= now) {
            vblNext = now + perAbs;
        } else {
            vblNext = vblDeadline;
        }
        vblDeadline = vblNext;
        vblTimer->wakeAtTime(vblNext);
    }

    void publishDiag() {
        uint32_t px[16] = {};
        uint32_t sum = 0;
        if (diagMap) {
            volatile uint32_t *fb = reinterpret_cast<volatile uint32_t *>(diagMap->getVirtualAddress());
            for (unsigned i = 0; i < 16; i++) {
                unsigned y = (8 + i * 64) % fbHeight, x = (100 + i * 100) % fbWidth;
                px[i] = fb[y * (fbPitch / 4) + x];
                sum = sum * 31 + px[i];
            }
        }
        OSDictionary *d = OSDictionary::withCapacity(8);
        if (!d) return;
        OSData *c = OSData::withBytes(calls, sizeof(calls));
        OSData *a = OSData::withBytes(attrRaw, sizeof(attrRaw));
        OSData *k = OSData::withBytes(attrLog, sizeof(attrLog));
        OSData *p = OSData::withBytes(px, sizeof(px));
        OSNumber *h = OSNumber::withNumber(sum, 32);
        OSNumber *n = OSNumber::withNumber(attrPos, 32);
        if (c && a && k && p && h && n) {
            d->setObject("calls", c); d->setObject("attr-sel", a); d->setObject("attr-kind", k);
            d->setObject("pixels", p); d->setObject("hash", h); d->setObject("count", n);
            setProperty("fb-diag", d);
        }
        if (c) c->release();
        if (a) a->release();
        if (k) k->release();
        if (p) p->release();
        if (h) h->release();
        if (n) n->release();
        d->release();
    }

    static bool readNumber(IOService *svc, const char *key, uint64_t *out) {
        OSNumber *n = OSDynamicCast(OSNumber, svc->getProperty(key));
        if (!n) return false;
        *out = n->unsigned64BitValue();
        return true;
    }

    // The firmware's framebuffer (GOP/VESA) sits on the same PCI device as an IONDRVFramebuffer. Left alone, macOS lists it as
    // a second display, makes it the main one and puts the desktop on it, where the monitor does not show it.
    // Returns how many it asked to terminate. The boot framebuffer is registered a little after this kext starts, so the timer
    // calls this again every second until it has been found.
    // rednavi_kill_boot_fb=2: leave the stock framebuffer alone (terminating it panics) and terminate only the IODisplayConnect
    // it published for its one mode, which is what macOS turns into the second display. Same-provider framebuffers other than
    // this one are the stock one.
    unsigned removeBootDisplayConnect(IOService *pci) {
        OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        unsigned fbs = 0, asked = 0;
        if (it) {
            OSObject *o;
            while ((o = it->getNextObject())) {
                IOService *fb = OSDynamicCast(IOService, o);
                if (!fb || fb == this || fb->getProvider() != pci) continue;
                fbs++;
                OSIterator *kids = fb->getChildIterator(gIOServicePlane);
                if (!kids) continue;
                OSObject *k;
                while ((k = kids->getNextObject())) {
                    IOService *kid = OSDynamicCast(IOService, k);
                    if (kid && kid->metaCast("IODisplayConnect")) {
                        IOLog("RedNaviFB: terminating the display connect of the stock framebuffer\n");
                        if (kid->terminate()) asked++;
                    }
                }
                kids->release();
            }
            it->release();
        }
        if (match) match->release();
        char msg[64];
        snprintf(msg, sizeof(msg), "try %u: stock framebuffers %u, display connects terminated %u", ghostTries, fbs, asked);
        OSString *str = OSString::withCString(msg);
        if (str && (asked || ghostTries % 30 == 0)) setProperty("boot-fb-removal", str);
        if (str) str->release();
        return asked;
    }

    // What the panic report of 2026-10-29 and 2026-11-05 show, and what IOGraphics' source says (IOFramebuffer::terminate): the override calls IOService::terminate first, which
    // starts tearing down the framebuffer's children (among them its AppleUpstreamUserClientDriver), and only then delivers kIOFBNotifyTerminated to the registered notifiers. The
    // notifier of that driver is still registered, its target is gone, and fbNotificationOccurred dereferences null. Terminating the child first (mode 3) did not help: the same crash,
    // so the registration outlives the driver. Modes 4 to 6 call IOService::terminate directly, which skips the override and with it the notification:
    //   4 = IOService::terminate(kIOServiceRequired)   5 = the AppleUpstreamUserClientDriver first, then 4   6 = 4 with kIOServiceSynchronous
    // The panic report of 2026-10-29 (earlier, mode 1):: IOFramebuffer::terminate delivers kIOFBNotifyTerminated, and AppleUpstreamUserClientDriver::fbNotificationOccurred
    // of the stock framebuffer's own AppleUpstreamUserClientDriver child dereferences a null pointer (CR2 0, 0x1e bytes into the function). It is the termination notification
    // that crashes, not the removal of the display. rednavi_kill_boot_fb=3 terminates that child first, so that nothing is registered for the notification when the framebuffer goes.
    unsigned terminateUpstreamClients(IOService *fb) {
        OSArray *victims = OSArray::withCapacity(2);
        OSIterator *kids = fb->getChildIterator(gIOServicePlane);
        if (kids && victims) {
            OSObject *k;
            while ((k = kids->getNextObject())) {
                IOService *kid = OSDynamicCast(IOService, k);
                if (kid && strcmp(kid->getMetaClass()->getClassName(), "AppleUpstreamUserClientDriver") == 0) victims->setObject(kid);
            }
        }
        if (kids) kids->release();
        unsigned done = 0;
        for (unsigned i = 0; victims && i < victims->getCount(); i++) {
            IOService *kid = OSDynamicCast(IOService, victims->getObject(i));
            if (!kid) continue;
            IOLog("RedNaviFB: terminating the stock framebuffer's AppleUpstreamUserClientDriver first\n");
            if (kid->terminate(kIOServiceRequired | kIOServiceSynchronous)) done++;
        }
        if (victims) victims->release();
        return done;
    }

    unsigned removeBootFramebuffer(IOService *probe) {
        // On by default, in mode 4 (verified on macOS 15.8.2: one display, no panic, the accelerator registers as before). Terminating the stock IOFramebuffer through
        // IOFramebuffer::terminate (mode 1, also 3) makes IOGraphics notify AppleUpstreamUserClient, which dereferences a null pointer in fbNotificationOccurred and panics.
        // rednavi_kill_boot_fb=0 keeps the firmware framebuffer (it is then a second display); 2 = only its display connect (the second display stays), 3 = its
        // AppleUpstreamUserClientDriver first and then IOFramebuffer::terminate (panics too), 4 = IOService::terminate (the default), 5 = 3's first step and then 4, 6 = 4 synchronous.
        uint32_t kill = 4;
        PE_parse_boot_argn("rednavi_kill_boot_fb", &kill, sizeof(kill));
        if (!kill) return 0;
        IOService *pci = probe ? probe->getProvider() : nullptr;
        if (!pci) return 0;
        if (kill == 2) return removeBootDisplayConnect(pci);
        OSDictionary *match = IOService::serviceMatching("IONDRVFramebuffer");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        unsigned found = 0, asked = 0, other = 0;
        if (it) {
            OSObject *o;
            while ((o = it->getNextObject())) {
                IOService *svc = OSDynamicCast(IOService, o);
                if (!svc) continue;
                found++;
                if (svc->getProvider() == pci) {
                    if (kill == 3) {
                        const unsigned n = terminateUpstreamClients(svc);
                        OSNumber *cn = OSNumber::withNumber(n, 32);
                        if (cn) { setProperty("boot-fb-upstream-clients-terminated", cn); cn->release(); }
                    }
                    if (kill == 5) terminateUpstreamClients(svc);
                    IOLog("RedNaviFB: terminating the firmware boot framebuffer (mode %u)\n", kill);
                    bool ok;
                    if (kill == 4 || kill == 5) ok = svc->IOService::terminate(kIOServiceRequired);                      // not IOFramebuffer::terminate: no kIOFBNotifyTerminated
                    else if (kill == 6) ok = svc->IOService::terminate(kIOServiceRequired | kIOServiceSynchronous);
                    else ok = svc->terminate(kIOServiceRequired);
                    if (ok) asked++;     // required: the clients (WindowServer) must let go
                } else {
                    other++;
                }
            }
            it->release();
        }
        if (match) match->release();
        char msg[64];
        snprintf(msg, sizeof(msg), "try %u: found %u, terminate accepted for %u, other provider %u", ghostTries, found, asked, other);
        OSString *str = OSString::withCString(msg);
        if (str && (asked || ghostTries % 30 == 0)) setProperty("boot-fb-removal", str);
        if (str) str->release();
        return asked;
    }

    thread_call_t deferCall {nullptr};
    static rn_display::MatchGate matchGate;
    static void matchAfterAccelerator(thread_call_param_t instance, thread_call_param_t arg) {
        auto *self = static_cast<AMDRedNaviFB *>(instance);
        auto *provider = static_cast<IOService *>(arg);
        const uint64_t provId = provider->getRegistryEntryID();
        IOService *pci = provider->getProvider();
        IOService *accel = nullptr;
        uint64_t deadline = 0, now = 0;
        clock_interval_to_deadline(3000, NSEC_PER_MSEC, &deadline);
        do {
            if (pci) accel = rn_display::findSiblingService(pci, "RedNaviAccel2");
            if (accel) break;
            OSDictionary *match = IOService::serviceMatching("RedNaviAccel2");
            IOService *any = match ? IOService::waitForMatchingService(match, 200000000ULL) : nullptr;
            if (match) match->release();
            if (any) {
                if (pci && any->getProvider() == pci) { accel = any; break; }
                any->release();
            }
            IOSleep(20);
            clock_get_uptime(&now);
        } while (now < deadline);
        const bool paired = accel && pci && accel->getProvider() == pci &&
                            rn_display::propStringEq(accel, "display-bringup-mode", "ordered-inherit");
        if (accel) accel->release();
        provider->setProperty("rednavi-fb-match", paired ? "accelerator registered" : (pci ? "fallback" : "no pci parent"));
        matchGate.release(provId);
        if (!(provider->getState() & kIOServiceInactiveState)) provider->registerService();
        thread_call_free(self->deferCall);
        provider->release();
        self->release();
    }

public:
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE {
        // Defer only when ordered inherited-display bring-up is explicitly enabled
        // and the provider reports a verified fixed-mode pipe and ready queue.
        const bool ordered = rn_display::orderedInheritStartFromBootArgs(provider);
        const uint64_t provId = provider ? provider->getRegistryEntryID() : 0;
        const auto action = matchGate.claim(provId, ordered);
        if (action == rn_display::MatchAction::Start) return IOFramebuffer::probe(provider, score);
        if (action == rn_display::MatchAction::Wait) return nullptr;
        deferCall = thread_call_allocate(matchAfterAccelerator, this);
        if (!deferCall) {
            matchGate.release(provId);
            if (provider) provider->setProperty("rednavi-fb-match", "no worker");
            return IOFramebuffer::probe(provider, score);
        }
        retain();
        provider->retain();
        thread_call_enter1(deferCall, provider);
        return nullptr;
    }

    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!readNumber(provider, "fb-scanout-phys", &scanoutPhys)) {
            IOLog("RedNaviFB: provider has no fb-scanout-phys\n");
            return false;
        }
        uint64_t v;
        if (readNumber(provider, "fb-width", &v)) fbWidth = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-height", &v)) fbHeight = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-pitch", &v)) fbPitch = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-refresh", &v)) fbRefresh = static_cast<uint32_t>(v);
        uint64_t curIndex = 0;
        readNumber(provider, "fb-current-mode", &curIndex);
        OSData *list = OSDynamicCast(OSData, provider->getProperty("fb-modes"));
        if (list) {
            modeCount = static_cast<uint32_t>(list->getLength() / sizeof(ModeEntry));
            if (modeCount > kRNFbMaxModes) modeCount = kRNFbMaxModes;
            memcpy(modes, list->getBytesNoCopy(), modeCount * sizeof(ModeEntry));
            for (uint32_t i = 0; i < modeCount; i++) if (modes[i].probeIndex == curIndex) curMode = i;
        }
        if (modeCount == 0) {                                    // old probe: the one mode it lit
            modes[0] = {fbWidth, fbHeight, fbRefresh, 0};
            modeCount = 1;
        }
        defaultMode = curMode;
        OSObject *mtProp = provider->copyProperty("fb-mode-timings");
        if (OSData *mt = OSDynamicCast(OSData, mtProp)) {
            hasModeTimings = (mt->getLength() >= sizeof(rn_mode));
            const size_t nTimings = mt->getLength() / sizeof(rn_mode);
            for (uint32_t i = 0; i < modeCount; i++) {
                if (modes[i].probeIndex >= nTimings) continue;
                rn_mode rm {};
                memcpy(&rm, static_cast<const uint8_t *>(mt->getBytesNoCopy()) +
                            static_cast<size_t>(modes[i].probeIndex) * sizeof(rn_mode), sizeof(rm));
                if (rm.preferred && rm.hactive == modes[i].w && rm.vactive == modes[i].h) { defaultMode = i; break; }
            }
        }
        if (mtProp) mtProp->release();
        if (hidpiOn() && modeCount > 1) {
            const uint32_t baseCount = modeCount;
            for (uint32_t i = 0; i < baseCount && modeCount < kRNFbMaxModes; i++) {
                if (modes[i].w >= 2560u && modes[i].h >= 1440u) {
                    const uint32_t lw = modes[i].w / 2u, lh = modes[i].h / 2u;
                    bool dup = false;
                    for (uint32_t j = 0; j < modeCount; j++)
                        if (modes[j].w == lw && modes[j].h == lh && modes[j].refresh == modes[i].refresh && modes[j].probeIndex == modes[i].probeIndex)
                            dup = true;
                    if (!dup) modes[modeCount++] = {lw, lh, modes[i].refresh, modes[i].probeIndex};
                }
            }
        }
        fixedTiming = {};
        const rn_navi33::fb::Mode firstMode = {modes[0].w, modes[0].h, modes[0].refresh, modes[0].probeIndex};
        fixedModeQueryAlias = rn_display::propBool(provider, "display-fixed-mode") &&
                              rn_display::propBool(provider, "rednavi-fb-ready") &&
                              modeCount == 1 && curMode == 0 &&
                              rn_display::validFixedMode(firstMode, fbWidth, fbHeight, fbRefresh, fbPitch);
        if (fixedModeQueryAlias) {
            OSObject *property = provider->copyProperty("fb-timing");
            if (OSData *wire = OSDynamicCast(OSData, property))
                rn_display::wireTiming(wire->getBytesNoCopy(), wire->getLength(), firstMode, fixedTiming);
            if (property) property->release();
        }
        interruptLock = IOLockAlloc();
        if (!interruptLock) return false;
        removeBootFramebuffer(provider);
        {   // CoreDisplay maps a framebuffer to a GPU pipe by this property (a real AppleIntelFramebuffer has 0 here for its first display; 0xffff for an offline one): without it WindowServer logs
            // "Unable to find display pipe for IOFB service" and its Metal compositor has no destination for the display ("Unsupported sw composite destination").
            const uint32_t pipe = 0;
            OSData *pd = OSData::withBytes(&pipe, sizeof(pipe));
            if (pd) { setProperty("AAPL,DisplayPipe", pd); pd->release(); }
        }
        {   // A real framebuffer names the controller it depends on and its head: AppleIntelFramebuffer@0..2 all have the registry ID of one AppleIntelFramebufferController as IOFBDependentID and
            // 0, 1, 2 as IOFBDependentIndex (dev Mac, 2026-11-07). Here the object above is the probe. Boot-arg rednavi_fb_dependent=1.
            uint32_t dep = 0;
            PE_parse_boot_argn("rednavi_fb_dependent", &dep, sizeof(dep));
            if (provider) {    // always, like the reference driver (rednavi_fb_dependent and bit 2 are no longer needed)
                OSNumber *di = OSNumber::withNumber(static_cast<uint64_t>(0), 32);
                OSNumber *dn = OSNumber::withNumber(provider->getRegistryEntryID(), 64);
                if (di) { setProperty("IOFBDependentIndex", di); di->release(); }
                if (dn) { setProperty("IOFBDependentID", dn); dn->release(); }
            }
        }
        if (!IOFramebuffer::start(provider)) return false;
        if (pmregOn()) {
            // No power driver is registered for this framebuffer (IOPowerManagement has no MaxPowerState, CurrentPowerState stays 0, changePowerStateTo does nothing), so the accelerator's
            // display machine never sees it powered on. Two states: off, and on (usable, powered). Boot-arg rednavi_fb_pmreg=1.
            static IOPMPowerState states[2] = {
                {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                {kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
            };
            IOReturn pr = registerPowerDriver(this, states, 2);
            OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(pr)), 32);
            if (rn) { setProperty("pm-register-result", rn); rn->release(); }
        }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(scanoutPhys, fbPitch * fbHeight, kIODirectionInOut);
        if (md) { diagMap = md->map(kIOMapInhibitCache); md->release(); }
        return true;
    }

    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (hwVblActive) {
            if (IOService *probe = getProvider())
                probe->callPlatformFunction("rednavi-dcn-vbl-unregister", false, this, nullptr, nullptr, nullptr);
            hwVblActive = false;
            vblWatchdog.disarm();
        }
        if (diagTimer) { diagTimer->cancelTimeout(); getWorkLoop()->removeEventSource(diagTimer); diagTimer->release(); diagTimer = nullptr; }
        if (vblTimer) { vblTimer->cancelTimeout(); getWorkLoop()->removeEventSource(vblTimer); vblTimer->release(); vblTimer = nullptr; }
        if (diagMap) { diagMap->release(); diagMap = nullptr; }
        IOFramebuffer::stop(provider);
    }

    void free() APPLE_KEXT_OVERRIDE {
        if (cursorBuf) { IOFree(cursorBuf, cursorBufBytes); cursorBuf = nullptr; cursorBufBytes = 0; }
        if (interruptLock) { IOLockFree(interruptLock); interruptLock = nullptr; }
        IOFramebuffer::free();
    }

    // Every distinct (kind, selector) WindowServer uses on the framebuffer with the last answer and value, published as attr-table (24 bytes each: kind, selector, result, count, value):
    // the 16-entry ring of fb-diag only keeps the last calls. Selectors are four characters, read in memory order (the bytes "dpac" are the number 0x63617064).
    struct AttrRec { uint32_t kind, sel; int32_t result; uint32_t count; uint64_t value; };
    AttrRec attrTable[48] {};
    uint32_t attrTableN {0};
    void record(uint32_t kind, uint32_t sel, IOReturn r, uint64_t value) {
        AttrRec *e = nullptr;
        for (uint32_t i = 0; i < attrTableN; i++) if (attrTable[i].kind == kind && attrTable[i].sel == sel) { e = &attrTable[i]; break; }
        if (!e) {   // the slot is reserved atomically: two threads that both saw 47 entries must not both take the 48th
            SInt32 slot = OSIncrementAtomic(reinterpret_cast<volatile SInt32 *>(&attrTableN));
            if (slot >= 48) { OSDecrementAtomic(reinterpret_cast<volatile SInt32 *>(&attrTableN)); return; }
            e = &attrTable[slot]; e->kind = kind; e->sel = sel;
        }
        e->result = static_cast<int32_t>(r); OSIncrementAtomic(reinterpret_cast<volatile SInt32 *>(&e->count)); e->value = value;
        uint32_t n = attrTableN > 48 ? 48 : attrTableN;
        OSData *d = OSData::withBytes(attrTable, sizeof(AttrRec) * n);
        if (d) { setProperty("attr-table", d); d->release(); }
    }

    // Experiments without a reboot: the property "attr-override" (OSData, 24-byte entries: kind, selector, result, unused, value as in attr-table) set from user space replaces the answer of
    // that (kind, selector); an empty OSData clears them. tools/rn_fbknob.c writes it.
    AttrRec overrides[16] {};
    uint32_t overrideN {0};
    const AttrRec *overrideFor(uint32_t kind, uint32_t sel) const {
        for (uint32_t i = 0; i < overrideN; i++) if (overrides[i].kind == kind && overrides[i].sel == sel) return &overrides[i];
        return nullptr;
    }
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        OSData *o = d ? OSDynamicCast(OSData, d->getObject("attr-override")) : nullptr;
        if (!o) return IOFramebuffer::setProperties(properties);
        const uint32_t n = static_cast<uint32_t>(o->getLength() / sizeof(AttrRec));
        overrideN = n > 16 ? 16 : n;
        if (overrideN) memcpy(overrides, o->getBytesNoCopy(), overrideN * sizeof(AttrRec));
        setProperty("attr-override", o);
        return kIOReturnSuccess;
    }

    // IOFramebuffer.h: a subclass calls handleEvent when it changes power state, kIOFBNotifyWillPowerOff before it leaves the maximum state and kIOFBNotifyDidPowerOn after it enters it; that is
    // what tells the accelerator's display machine the framebuffer is on. Boot-arg rednavi_fb_notify=1.
    // What the base class does about power (boot-arg rednavi_fb_pmtrace=1): the IOService power virtuals are redefined only to note each call, with arguments, in the property pm-trace (the
    // newest 24), and then call IOFramebuffer. docs 2026-11-07: IOPowerManagement of this node has no MaxPowerState, so registerPowerDriver is suspected never to be called.
    static bool pmtraceOn() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_pmtrace", &v, sizeof(v)); } return v != 0; }
    char pmLines[24][72] {};
    uint32_t pmCount {0};
    void pmNote(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!pmtraceOn()) return;
        va_list ap; va_start(ap, fmt);
        char *dst = pmLines[pmCount % 24];
        vsnprintf(dst, 72, fmt, ap);
        va_end(ap);
        pmCount++;
        OSArray *a = OSArray::withCapacity(24);
        if (!a) return;
        for (uint32_t i = pmCount > 24 ? pmCount - 24 : 0; i < pmCount; i++) { OSString *l = OSString::withCString(pmLines[i % 24]); if (l) { a->setObject(l); l->release(); } }
        setProperty("pm-trace", a);
        a->release();
    }
    void PMinit() APPLE_KEXT_OVERRIDE { pmNote("%u PMinit", pmCount); IOFramebuffer::PMinit(); }
    void PMstop() APPLE_KEXT_OVERRIDE { pmNote("%u PMstop", pmCount); IOFramebuffer::PMstop(); }
    void joinPMtree(IOService *driver) APPLE_KEXT_OVERRIDE { pmNote("%u joinPMtree(%p)", pmCount, (void *)driver); IOFramebuffer::joinPMtree(driver); }
    IOReturn registerPowerDriver(IOService *controllingDriver, IOPMPowerState *powerStates, unsigned long numberOfStates) APPLE_KEXT_OVERRIDE {
        IOReturn r = IOFramebuffer::registerPowerDriver(controllingDriver, powerStates, numberOfStates);
        pmNote("%u registerPowerDriver(%p, %lu states) -> 0x%x", pmCount, (void *)controllingDriver, numberOfStates, (unsigned)r);
        return r;
    }
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags f) APPLE_KEXT_OVERRIDE { unsigned long r = IOFramebuffer::initialPowerStateForDomainState(f); pmNote("%u initialPowerStateForDomainState(0x%lx) -> %lu", pmCount, (unsigned long)f, r); return r; }
    unsigned long powerStateForDomainState(IOPMPowerFlags f) APPLE_KEXT_OVERRIDE { unsigned long r = IOFramebuffer::powerStateForDomainState(f); pmNote("%u powerStateForDomainState(0x%lx) -> %lu", pmCount, (unsigned long)f, r); return r; }
    IOReturn powerStateWillChangeTo(IOPMPowerFlags c, unsigned long o, IOService *w) APPLE_KEXT_OVERRIDE { IOReturn r = 0; /* base derefs its controller (null here, CR2 0x120): panic */ pmNote("%u powerStateWillChangeTo(0x%lx, %lu) -> %d", pmCount, (unsigned long)c, o, (int)r); return r; }
    IOReturn powerStateDidChangeTo(IOPMPowerFlags c, unsigned long o, IOService *w) APPLE_KEXT_OVERRIDE { IOReturn r = 0; /* same: base needs the controller */ pmNote("%u powerStateDidChangeTo(0x%lx, %lu) -> %d", pmCount, (unsigned long)c, o, (int)r); return r; }

    static uint32_t pmregMode() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_pmreg", &v, sizeof(v)); } return v; }
    static bool pmregOn() { return pmregMode() != 0; }
    volatile int32_t pmPending {-1};      // -1 nothing, else the power state setPowerState was asked for, to be announced from the timer (handleEvent from the power thread hung the boot: mode 1)
    IOReturn setPowerState(unsigned long ordinal, IOService *device) APPLE_KEXT_OVERRIDE {
        if (!pmregOn()) { pmNote("%u setPowerState(%lu)", pmCount, ordinal); return IOFramebuffer::setPowerState(ordinal, device); }
        // IOFramebuffer.h: call handleEvent on power state changes (WillPowerOff before leaving the maximum state, DidPowerOn after entering it). Mode 1 does it here (the first try: the boot
        // stopped at the splash); mode 2 only notes the state and lets the timer do it.
        pmNote("%u setPowerState(%lu), mode %u", pmCount, ordinal, pmregMode());
        if (pmregMode() == 1) {
            if (ordinal > 0) handleEvent(kIOFBNotifyDidPowerOn);
            else handleEvent(kIOFBNotifyWillPowerOff);
        } else pmPending = static_cast<int32_t>(ordinal);
        OSNumber *on = OSNumber::withNumber(static_cast<uint64_t>(ordinal), 32);
        if (on) { setProperty("pm-set-state", on); on->release(); }
        return kIOPMAckImplied;
    }
    static bool notifyOn() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_notify", &v, sizeof(v)); } return v != 0; }
    uint32_t notifySent {0};
    void notePower(const char *what, IOReturn r) {
        OSString *str = OSString::withCString(what);
        OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(r)), 32);
        char key[24]; snprintf(key, sizeof(key), "notify-%u", notifySent++);
        if (str && notifySent < 8) setProperty(key, str);
        if (rn) setProperty("notify-last-result", rn);
        if (str) str->release();
        if (rn) rn->release();
    }

    void deliverConnectInterrupt() {
        VblTable::Entry entries[VblTable::kCapacity];
        unsigned count = 0;
        if (interruptLock) {
            IOLockLock(interruptLock);
            count = interruptTable.snapshot(kIOFBConnectInterruptType, entries);
            IOLockUnlock(interruptLock);
        }
        for (unsigned i = 0; i < count; i++) {
            if (entries[i].proc && entries[i].enabled) entries[i].proc(entries[i].target, entries[i].ref);
        }
        setProperty("rednavi-hpd-connected", displayConnected ? kOSBooleanTrue : kOSBooleanFalse);
    }

    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE {
        if (name && name->isEqualTo("rednavi-hpd-changed")) {
            const uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1));
            lastHpdGen = gen;
            displayConnected = (p2 != nullptr);
            deliverConnectInterrupt();
            return kIOReturnSuccess;
        }
        return IOFramebuffer::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
    }

    void notifyDpmsPower(bool awake) {
        if (IOService *probe = getProvider()) {
            (void)probe->callPlatformFunction("rednavi-dcn-dpms", false,
                                              awake ? reinterpret_cast<void *>(1) : nullptr, nullptr, nullptr, nullptr);
        }
    }

    void notifyHardwareVblPower(bool awake) {
        if (!hwVblActive) return;
        if (IOService *probe = getProvider()) {
            uint32_t activeMode = 0;
            uint64_t periodNs = 0;
            (void)probe->callPlatformFunction("rednavi-dcn-vbl-power", false,
                                              awake ? reinterpret_cast<void *>(1) : nullptr,
                                              &activeMode, &periodNs, nullptr);
        }
    }

    static void hardwareVBlankTrampoline(void *ctx, uint64_t tsAbs, uint64_t tsNs, uint64_t periodNs) {
        AMDRedNaviFB *self = static_cast<AMDRedNaviFB *>(ctx);
        if (!self) return;
        const uint64_t nomNs = periodNs ? periodNs : self->activeModePeriodNs();
        uint64_t perAbs = 0;
        nanoseconds_to_absolutetime(nomNs, &perAbs);
        self->vblTimeSlot.store(tsAbs, perAbs);
        if (self->vblWatchdog.onHardwareVBlank(tsNs, nomNs) != rn_navi33::dcn_vbl_irq::HwAction::Deliver) return;
        VblTable::Entry entries[VblTable::kCapacity];
        unsigned count = 0;
        if (self->interruptLock) {
            IOLockLock(self->interruptLock);
            count = self->interruptTable.snapshot(kIOFBVBLInterruptType, entries);
            IOLockUnlock(self->interruptLock);
        }
        for (unsigned i = 0; i < count; i++) {
            if (entries[i].proc && (entries[i].enabled || (fbExp() & 64))) entries[i].proc(entries[i].target, entries[i].ref);
        }
    }

    void registerHardwareVBlank() {
        IOService *probe = getProvider();
        if (!probe || hwVblActive) return;
        rn_navi33::dcn_vbl_irq::Registration reg {};
        reg.callback = &AMDRedNaviFB::hardwareVBlankTrampoline;
        reg.context = this;
        if (probe->callPlatformFunction("rednavi-dcn-vbl-register", false, &reg, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
            reg.activeMode != 0u) {
            hwVblActive = true;
            if (reg.framePeriodNs) vblPeriodNs = reg.framePeriodNs;
            uint64_t nowAbs = 0, nowNs = 0;
            clock_get_uptime(&nowAbs);
            absolutetime_to_nanoseconds(nowAbs, &nowNs);
            vblWatchdog.arm(nowNs, vblPeriodNs ? vblPeriodNs : activeModePeriodNs());
        }
    }

    IOReturn setAttribute(IOSelect attr, uintptr_t value) APPLE_KEXT_OVERRIDE {
        note(1, attr);
        if (attr == 'vrr ') {
            IOService *probe = getProvider();
            IOReturn vr = probe ? probe->callPlatformFunction("rednavi-set-vrr", true,
                                                              value ? reinterpret_cast<void *>(1) : nullptr,
                                                              nullptr, nullptr, nullptr)
                                : kIOReturnUnsupported;
            if (vr == kIOReturnSuccess) {
                vrrEnabled = (value != 0);
                setProperty("fb-vrr-enabled", vrrEnabled ? kOSBooleanTrue : kOSBooleanFalse);
            }
            record(1, attr, vr, value);
            return vr;
        }
        if (attr == kIOPowerAttribute && value == 0) { notifyHardwareVblPower(false); notifyDpmsPower(false); }
        if (attr == kIOPowerAttribute && notifyOn() && value == 0 && !(fbExp() & 8)) notePower("WillPowerOff (powr 0)", handleEvent(kIOFBNotifyWillPowerOff));
        const AttrRec *ov = overrideFor(1, attr);
        IOReturn r;
        if (ov) r = static_cast<IOReturn>(ov->result);
        else if ((fbExp() & 8) && attr == kIOWindowServerActiveAttribute) r = attrState.setWindowServerActive(value) ? kIOReturnSuccess : kIOReturnBadArgument;
        else if ((fbExp() & 8) && attr == kIOPowerAttribute) {                                             // power: the base first, then the event, and the base's "unsupported" is success
            attrState.setPower(value != 0);
            if (value != 0) { r = IOFramebuffer::setAttribute(attr, value); notePower("DidPowerOn (powr, rednavi_fb_exp 8)", handleEvent(kIOFBNotifyDidPowerOn)); }
            else { notePower("WillPowerOff (powr 0, rednavi_fb_exp 8)", handleEvent(kIOFBNotifyWillPowerOff)); r = IOFramebuffer::setAttribute(attr, value); }
            if (r == kIOReturnUnsupported) r = kIOReturnSuccess;
        }
        else r = IOFramebuffer::setAttribute(attr, value);
        if (attr == kIOPowerAttribute && value != 0 && (r == kIOReturnSuccess || r == kIOReturnUnsupported)) {
            notifyDpmsPower(true);
            notifyHardwareVblPower(true);
        }
        if (attr == kIOPowerAttribute && notifyOn() && value != 0 && !(fbExp() & 8)) notePower("DidPowerOn (powr)", handleEvent(kIOFBNotifyDidPowerOn));
        record(1, attr, r, value);
        return r;
    }
    // Hardware cursor: the probe publishes cursor-hw (and cursor-hw-256 for 256x256 HiDPI cursors); boot-arg rednavi_hwcursor=0 turns it off.
    bool hwCursor() {
        static uint32_t on = 1, read;
        if (!read) { read = 1; uint32_t v; if (PE_parse_boot_argn("rednavi_hwcursor", &v, sizeof(v))) on = v != 0; }
        IOService *probe = getProvider();
        const bool have = on && probe && probe->getProperty("cursor-hw") == kOSBooleanTrue;
        if (have) {
            const bool allow256 = probe->getProperty("cursor-hw-256") == kOSBooleanTrue;
            setProperty("cursor-hw", kOSBooleanTrue);
            setProperty("cursor-max-px", static_cast<uint64_t>(allow256 ? rn_navi33::cursor::kMaxDimension : 64u), 32);
        }
        return have;
    }
    uint32_t *cursorBuf {nullptr};                                   // up to 256 x 256 ARGB, freed in free()
    size_t cursorBufBytes {0};
    IOReturn setCursorImage(void *cursorImage) APPLE_KEXT_OVERRIDE {
        note(6, 1);
        IOService *probe = getProvider();
        if (!hwCursor()) return kIOReturnUnsupported;
        const bool allow256 = probe && probe->getProperty("cursor-hw-256") == kOSBooleanTrue;
        const uint32_t maxDim = allow256 ? rn_navi33::cursor::kMaxDimension : 64u;
        const size_t needBytes = static_cast<size_t>(maxDim) * maxDim * 4u;
        if (!cursorBuf || cursorBufBytes < needBytes) {
            if (cursorBuf) { IOFree(cursorBuf, cursorBufBytes); cursorBuf = nullptr; cursorBufBytes = 0; }
            cursorBuf = static_cast<uint32_t *>(IOMalloc(needBytes));
            if (!cursorBuf) return kIOReturnNoMemory;
            cursorBufBytes = needBytes;
        }
        memset(cursorBuf, 0, needBytes);
        IOHardwareCursorDescriptor desc;
        memset(&desc, 0, sizeof(desc));
        desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
        desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
        desc.height = maxDim; desc.width = maxDim;
        desc.bitDepth = kIO32ARGBPixelFormat;
        IOHardwareCursorInfo info;
        memset(&info, 0, sizeof(info));
        info.majorVersion = kHardwareCursorInfoMajorVersion;
        info.minorVersion = kHardwareCursorInfoMinorVersion;
        info.hardwareCursorData = reinterpret_cast<UInt8 *>(cursorBuf);
        if (!convertCursorImage(cursorImage, &desc, &info) || info.cursorWidth == 0 || info.cursorHeight == 0 || info.cursorWidth > maxDim || info.cursorHeight > maxDim) {
            probe->callPlatformFunction("rednavi-cursor-state", true, nullptr, nullptr, nullptr, nullptr);          // hide the plane, the software cursor takes over
            return kIOReturnUnsupported;
        }
        const rn_navi33::cursor::Geometry geom = rn_navi33::cursor::selectGeometry(info.cursorWidth, info.cursorHeight);
        if (!geom.valid || geom.pitchPixels > maxDim) {
            probe->callPlatformFunction("rednavi-cursor-state", true, nullptr, nullptr, nullptr, nullptr);
            return kIOReturnUnsupported;
        }
        const uint32_t pitchPx = geom.pitchPixels;
        // The converter packs the rows with info.cursorWidth; spread them out to pitchPx (last row first).
        if (info.cursorWidth < pitchPx) {
            for (int y = static_cast<int>(info.cursorHeight) - 1; y >= 0; y--) {
                memmove(cursorBuf + static_cast<size_t>(y) * pitchPx,
                        cursorBuf + static_cast<size_t>(y) * info.cursorWidth,
                        static_cast<size_t>(info.cursorWidth) * 4u);
                memset(cursorBuf + static_cast<size_t>(y) * pitchPx + info.cursorWidth,
                       0, static_cast<size_t>(pitchPx - info.cursorWidth) * 4u);
            }
        }
        if (info.cursorHeight < pitchPx) {
            memset(cursorBuf + static_cast<size_t>(info.cursorHeight) * pitchPx,
                   0, static_cast<size_t>(pitchPx - info.cursorHeight) * pitchPx * 4u);
        }
        return probe->callPlatformFunction("rednavi-cursor-image", true, cursorBuf,
                                           reinterpret_cast<void *>(static_cast<uintptr_t>((info.cursorWidth << 16) | info.cursorHeight)),
                                           reinterpret_cast<void *>(static_cast<uintptr_t>(pitchPx)), nullptr);
    }

    struct GammaTableReq {
        uint32_t channelCount;
        uint32_t dataCount;
        uint32_t dataWidth;
        const void *data;
    };

    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                           UInt32 dataWidth, void *data, bool syncToVBL) APPLE_KEXT_OVERRIDE {
        note(7, 'gama');
        if (!data || dataCount < 2u) return kIOReturnBadArgument;
        IOService *probe = getProvider();
        if (!probe) return kIOReturnNotReady;
        GammaTableReq req { channelCount, dataCount, dataWidth, data };
        const IOReturn r = probe->callPlatformFunction("rednavi-set-gamma", true, &req, nullptr, nullptr, nullptr);
        if (r == kIOReturnUnsupported)
            return IOFramebuffer::setGammaTable(channelCount, dataCount, dataWidth, data, syncToVBL);
        if (r == kIOReturnSuccess) {
            gammaUpdates++;
            setProperty("fb-gamma-updates", gammaUpdates, 32);
        }
        return r;
    }

    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                           UInt32 dataWidth, void *data) APPLE_KEXT_OVERRIDE {
        return setGammaTable(channelCount, dataCount, dataWidth, data, true);
    }

    IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                UInt32 numEntries, IOOptionBits options) APPLE_KEXT_OVERRIDE {
        note(7, 'clut');
        if (!colors || numEntries == 0u || index + numEntries > 256u) return kIOReturnBadArgument;
        if (index == 0u && numEntries >= 2u) {
            const size_t bytes = static_cast<size_t>(numEntries) * 3u * sizeof(uint16_t);
            uint16_t *tbl = static_cast<uint16_t *>(IOMalloc(bytes));
            if (!tbl) return kIOReturnNoMemory;
            for (uint32_t i = 0; i < numEntries; i++) {
                tbl[i] = colors[i].red;
                tbl[numEntries + i] = colors[i].green;
                tbl[2u * numEntries + i] = colors[i].blue;
            }
            const IOReturn r = setGammaTable(3u, numEntries, 16u, tbl, (options & kSetCLUTImmediately) == 0u);
            IOFree(tbl, bytes);
            if (r != kIOReturnUnsupported) return r;
        }
        return IOFramebuffer::setCLUTWithEntries(colors, index, numEntries, options);
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) APPLE_KEXT_OVERRIDE {
        note(6, 2);
        if (!hwCursor()) return kIOReturnUnsupported;
        return getProvider()->callPlatformFunction("rednavi-cursor-state", true, reinterpret_cast<void *>(static_cast<intptr_t>(x)), reinterpret_cast<void *>(static_cast<intptr_t>(y)), visible ? reinterpret_cast<void *>(1) : nullptr, nullptr);
    }
    IOReturn getAttribute(IOSelect attr, uintptr_t *value) APPLE_KEXT_OVERRIDE {
        note(2, attr);
        const AttrRec *ov = overrideFor(2, attr);
        IOReturn r;
        if (!ov && attr == kIOHardwareCursorAttribute) { if (value) *value = hwCursor() ? 1 : 0; r = kIOReturnSuccess; }
        else if (!ov && attr == 'vrr ') { if (value) *value = vrrEnabled ? 1 : 0; r = kIOReturnSuccess; }
        else if (ov) { if (value) *value = static_cast<uintptr_t>(ov->value); r = static_cast<IOReturn>(ov->result); }
        else if ((fbExp() & 8) && attr == kIOWindowServerActiveAttribute) { if (value) *value = attrState.wsActiveSet ? attrState.windowServerActiveValue() : 1u; r = kIOReturnSuccess; }     // as the reference driver does
        else r = IOFramebuffer::getAttribute(attr, value);
        record(2, attr, r, value ? *value : 0);
        return r;
    }
    IOReturn setAttributeForConnection(IOIndex c, IOSelect attr, uintptr_t value) APPLE_KEXT_OVERRIDE {
        note(3, attr);
        if (attr == kConnectionPower) notifyDpmsPower(value != 0);
        const AttrRec *ov3 = overrideFor(3, attr);
        IOReturn r = ov3 ? static_cast<IOReturn>(ov3->result) : (fbExp() & 8) && attr == kConnectionPower ? kIOReturnSuccess : IOFramebuffer::setAttributeForConnection(c, attr, value);
        record(3, attr, r, value);
        return r;
    }
    IOReturn getAttributeForConnection(IOIndex c, IOSelect attr, uintptr_t *value) APPLE_KEXT_OVERRIDE {
        note(4, attr);
        // IODisplay::readFramebufferEDID passes a null value pointer to ask only whether the attribute is supported.
        uintptr_t scratch;
        if (!value) value = &scratch;
        IOReturn r;
        const AttrRec *ov4 = overrideFor(4, attr);
        if (ov4) { *value = static_cast<uintptr_t>(ov4->value); r = static_cast<IOReturn>(ov4->result); record(4, attr, r, *value); return r; }
        if (fbExp() & 8) {      // the answers of the reference driver; the base's for the rest
            switch (attr) {
            case kConnectionColorModesSupported:       *value = 1; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionColorDepthsSupported:      *value = 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionControllerColorDepth:      *value = 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionControllerDepthsSupported: *value = 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionColorMode:                 *value = 1; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionCheckEnable:               *value = displayConnected ? 1 : 0; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionDisplayFlags:              *value = 0; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionSupportsHLDDCSense:        r = hasDDCConnect(c) ? kIOReturnSuccess : kIOReturnUnsupported; *value = 1; record(4, attr, r, *value); return r;
            case kConnectionSupportsLLDDCSense:
            case kConnectionSupportsAppleSense:
            case kConnectionDisplayParameterCount:
            case kConnectionDisplayParameters:         record(4, attr, kIOReturnUnsupported, 0); return kIOReturnUnsupported;
            default: break;
            }
        }
        switch (attr) {
        case kConnectionFlags:             *value = 0; r = kIOReturnSuccess; break;
        case kConnectionEnable:            *value = displayConnected ? 1 : 0; r = kIOReturnSuccess; break;
        case kConnectionSupportsHLDDCSense:
        case kConnectionSupportsLLDDCSense: *value = 1; r = kIOReturnSuccess; break;
        case kConnectionSupportsAppleSense: r = kIOReturnUnsupported; break;
        default: r = IOFramebuffer::getAttributeForConnection(c, attr, value); break;
        }
        record(4, attr, r, *value);
        return r;
    }

    // The EDID the probe read through AUX is a property of the probe node ("edid", 128-byte blocks).
    bool hasDDCConnect(IOIndex) APPLE_KEXT_OVERRIDE {
        if (!displayConnected) return false;
        OSData *e = OSDynamicCast(OSData, getProvider() ? getProvider()->getProperty("edid") : nullptr);
        return e && e->getLength() >= 128;
    }

    IOReturn getDDCBlock(IOIndex, UInt32 block, IOSelect type, IOOptionBits, UInt8 *data, IOByteCount *length) APPLE_KEXT_OVERRIDE {
        OSData *e = OSDynamicCast(OSData, getProvider() ? getProvider()->getProperty("edid") : nullptr);
        if (!e || !data || !length || type != kIODDCBlockTypeEDID || block == 0 || e->getLength() < block * 128u) return kIOReturnUnsupported;
        if (*length > 128) *length = 128;
        memcpy(data, static_cast<const uint8_t *>(e->getBytesNoCopy()) + (block - 1) * 128, *length);
        return kIOReturnSuccess;
    }

    IOReturn enableController() APPLE_KEXT_OVERRIDE {
        calls[7]++;
        IOWorkLoop *wl = getWorkLoop();
        if (wl) {
            diagTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *t) {
                AMDRedNaviFB *self = static_cast<AMDRedNaviFB *>(o);
                if (!self->ghostGone && self->ghostTries < 300) {
                    self->ghostTries++;
                    if (self->removeBootFramebuffer(self->getProvider())) self->ghostGone = true;
                }
                if (self->diagDirty) { self->diagDirty = false; self->publishDiag(); }
                self->publishVblStats();
                if (IOService *prov = self->getProvider()) {
                    uint64_t gen = 0, conn = 1;
                    if (readNumber(prov, "navi33-hpd-gen", &gen) && static_cast<uint32_t>(gen) != self->lastHpdGen) {
                        self->lastHpdGen = static_cast<uint32_t>(gen);
                        if (readNumber(prov, "navi33-hpd-connected", &conn)) self->displayConnected = (conn != 0);
                        self->deliverConnectInterrupt();
                    }
                }
                // Power: a framebuffer at power state 0 never tells the accelerator's display machine it is on ("isFramebufferActive" false: the display pipe is inactive and
                // WindowServer's request for it, client type 4, is refused). A real framebuffer sits at its top state (2). The state is published and, while it is not 2, raised
                // (rednavi_fb_pm=0 leaves it alone).
                if (self->pmPending >= 0) {
                    const int32_t st = self->pmPending;
                    self->pmPending = -1;
                    self->notePower(st > 0 ? "DidPowerOn (setPowerState, timer)" : "WillPowerOff (setPowerState, timer)", self->handleEvent(st > 0 ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff));
                }
                if (notifyOn()) {
                    static uint32_t ticks = 0;
                    ticks++;
                    if (ticks == 45 || ticks == 130) {     // after the accelerator's display machine has started (about 20 s after boot); the second one after its registration (90 s later)
                        self->notePower("WillPowerOn (timer)", self->handleEvent(kIOFBNotifyWillPowerOn));
                        self->notePower("DidPowerOn (timer)", self->handleEvent(kIOFBNotifyDidPowerOn));
                    }
                }
                const uint32_t pm = static_cast<uint32_t>(self->getPowerState());
                OSNumber *pn = OSNumber::withNumber(pm, 32);
                if (pn) { self->setProperty("pm-state", pn); pn->release(); }
                static uint32_t pmArg = 1, pmRead;
                if (!pmRead) { pmRead = 1; PE_parse_boot_argn("rednavi_fb_pm", &pmArg, sizeof(pmArg)); }
                if (pmArg && pm < 2 && self->pmTries < 30) {
                    self->pmTries++;
                    IOReturn pr = self->changePowerStateTo(2);
                    OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(pr)), 32);
                    if (rn) { self->setProperty("pm-raise-result", rn); rn->release(); }
                }
                t->setTimeoutMS(1000);
            });
            if (fbExp() & 16) {
                vblTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *t) {
                    AMDRedNaviFB *self = static_cast<AMDRedNaviFB *>(o);
                    uint64_t now = 0;
                    clock_get_uptime(&now);
                    const uint64_t periodNs = self->vblPeriodNs ? self->vblPeriodNs : self->activeModePeriodNs();
                    uint64_t per = 0;
                    nanoseconds_to_absolutetime(periodNs, &per);
                    // Snapshot registrations under interruptLock, then invoke outside the lock.
                    VblTable::Entry entries[VblTable::kCapacity];
                    unsigned count = 0;
                    if (self->interruptLock) {
                        IOLockLock(self->interruptLock);
                        count = self->interruptTable.snapshot(kIOFBVBLInterruptType, entries);
                        IOLockUnlock(self->interruptLock);
                    }
                    const uint64_t stamp = self->vblNext ? self->vblNext : now;
                    __atomic_fetch_add(&self->vblSeq, 1u, __ATOMIC_RELEASE);
                    self->vblPeriod = per;
                    self->vblLast = stamp;
                    __atomic_fetch_add(&self->vblSeq, 1u, __ATOMIC_RELEASE);
                    bool any = false;
                    for (unsigned i = 0; i < count; i++) {
                        if (entries[i].proc && (entries[i].enabled || (fbExp() & 64))) {
                            any = true;
                            entries[i].proc(entries[i].target, entries[i].ref);
                        }
                    }
                    if (any) {
                        self->vblTicks++;
                        if (self->vblTicks == 1 || self->vblTicks % 3600 == 0)
                            IOLog("RedNaviFB: vertical blank tick %u (period %llu ns, phase %d)\n",
                                  self->vblTicks, static_cast<unsigned long long>(periodNs), self->vblPhaseUsed ? 1 : 0);
                    }
                    self->vblDeadline = (self->vblNext ? self->vblNext : now) + per;
                    if (self->vblDeadline <= now) self->vblDeadline = now + per;
                    self->vblNext = self->vblDeadline;
                    self->scheduleVBlank();
                    (void)t;
                });
                if (vblTimer) {
                    wl->addEventSource(vblTimer);
                    vblDeadline = 0;
                    scheduleVBlank();
                }
                registerHardwareVBlank();
            }
            if (diagTimer && wl->addEventSource(diagTimer) == kIOReturnSuccess) diagTimer->setTimeoutMS(1000);
        }
        publishDiag();
        publishVblStats();
        (void)hwCursor();
        IOLog("RedNaviFB: enabled, %ux%u@%u at physical 0x%llx\n", fbWidth, fbHeight, fbRefresh, scanoutPhys);
        return kIOReturnSuccess;
    }

    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::registerForInterruptType(type, proc, target, ref, interruptRef);
        IOLog("RedNaviFB: registerForInterruptType('%c%c%c%c')\n", (char)(type >> 24), (char)(type >> 16), (char)(type >> 8), (char)type);
        if (type != kIOFBVBLInterruptType && type != kIOFBConnectInterruptType) return kIOReturnUnsupported;
        if (!interruptLock) return kIOReturnNotReady;
        IOLockLock(interruptLock);
        void *handle = interruptTable.add(type, proc, target, ref);
        IOLockUnlock(interruptLock);
        if (!handle) return proc ? kIOReturnNoResources : kIOReturnBadArgument;
        if (interruptRef) *interruptRef = handle;
        if (type == kIOFBVBLInterruptType && vblTimer) { vblDeadline = 0; scheduleVBlank(); }
        return kIOReturnSuccess;
    }
    void getVBLTime(AbsoluteTime *time, AbsoluteTime *delta) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) { IOFramebuffer::getVBLTime(time, delta); return; }
        uint64_t last = 0, per = 0;
        for (int tries = 0; tries < 8; tries++) {
            const uint32_t s0 = __atomic_load_n(&vblSeq, __ATOMIC_ACQUIRE);
            if (s0 & 1u) continue;
            last = vblLast;
            per = vblPeriod;
            const uint32_t s1 = __atomic_load_n(&vblSeq, __ATOMIC_ACQUIRE);
            if (s0 == s1) break;
        }
        if (!last) { IOFramebuffer::getVBLTime(time, delta); return; }
        if (time) AbsoluteTime_to_scalar(time) = last;
        if (delta) AbsoluteTime_to_scalar(delta) = per;
    }
    IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::unregisterInterrupt(interruptRef);
        if (!interruptLock) return kIOReturnNotReady;
        IOLockLock(interruptLock);
        const bool ok = interruptTable.remove(interruptRef);
        IOLockUnlock(interruptLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::setInterruptState(interruptRef, state);
        if (!interruptLock) return kIOReturnNotReady;
        IOLockLock(interruptLock);
        const bool ok = interruptTable.setEnabled(interruptRef, state == kEnabledInterruptState);
        IOLockUnlock(interruptLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn setApertureEnable(IOPixelAperture aperture, IOOptionBits enable) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 32)) return IOFramebuffer::setApertureEnable(aperture, enable);
        return kIOReturnSuccess;
    }

    IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE {
        calls[0]++;
        diagDirty = true;
        if (aperture != kIOFBSystemAperture) return nullptr;
        IODeviceMemory *m = IODeviceMemory::withRange(scanoutPhys, static_cast<IOPhysicalLength>(fbPitch) * fbHeight);
        if (m) m->setTag(kIOMapWriteCombineCache);    // VRAM through the BAR: write-combined, never plain cached
        return m;
    }

    IODeviceMemory *getVRAMRange() APPLE_KEXT_OVERRIDE {
        if (fbExp() & 32) {      // the reference returns the whole BAR that holds the scanout, not the sub-range of it (the 256 MB the machine maps; the scanout sits at the start of the visible VRAM)
            IODeviceMemory *m = IODeviceMemory::withRange(scanoutPhys & ~0x0fffffffULL, 0x10000000);
            if (m) m->setTag(kIOMapWriteCombineCache);
            return m;
        }
        return getApertureRange(kIOFBSystemAperture);
    }

    const char *getPixelFormats() APPLE_KEXT_OVERRIDE { return IO32BitDirectPixels; }

    IOItemCount getDisplayModeCount() APPLE_KEXT_OVERRIDE { return modeCount; }

    IOReturn getDisplayModes(IODisplayModeID *ids) APPLE_KEXT_OVERRIDE {
        if (!ids) return kIOReturnBadArgument;
        for (uint32_t i = 0; i < modeCount; i++) ids[i] = static_cast<IODisplayModeID>(i + 1);
        return kIOReturnSuccess;
    }

    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE {
        if (!info) return kIOReturnBadArgument;
        if (mode == 0) {
            if (fixedModeQueryAlias) mode = static_cast<IODisplayModeID>(rn_display::fixedModeQueryAlias(0, true, modeCount, curMode));
            else if (hasModeTimings) mode = static_cast<IODisplayModeID>(curMode + 1);
        }
        if (mode < 1 || static_cast<uint32_t>(mode) > modeCount) return kIOReturnUnsupportedMode;
        const ModeEntry &m = modes[mode - 1];
        bzero(info, sizeof(*info));
        info->nominalWidth = m.w;
        info->nominalHeight = m.h;
        info->refreshRate = m.refresh << 16;
        if (fixedTiming.pclk_khz && static_cast<uint32_t>(mode - 1) == curMode) {
            info->refreshRate = rn_navi33::fb::refreshFixed1616(fixedTiming);
        } else if (hasModeTimings) {
            if (IOService *probe = getProvider()) {
                OSObject *property = probe->copyProperty("fb-mode-timings");
                if (OSData *mt = OSDynamicCast(OSData, property)) {
                    const size_t nTimings = mt->getLength() / sizeof(rn_mode);
                    if (m.probeIndex < nTimings) {
                        rn_mode rm;
                        memcpy(&rm, static_cast<const uint8_t *>(mt->getBytesNoCopy()) +
                                    static_cast<size_t>(m.probeIndex) * sizeof(rn_mode), sizeof(rm));
                        if (rm.hactive == m.w && rm.vactive == m.h)
                            info->refreshRate = rn_navi33::fb::refreshFixed1616(rm);
                    }
                }
                if (property) property->release();
            }
        }
        info->maxDepthIndex = 0;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                      (static_cast<uint32_t>(mode - 1) == defaultMode ? kDisplayModeDefaultFlag : 0);
        if (hasModeTimings && m.w < fbWidth && m.h < fbHeight && m.w * 2u == fbWidth && m.h * 2u == fbHeight)
            info->flags |= kDisplayModeValidForHiResFlag;
        // Experiment (boot-arg rednavi_fb_accbacked=1): a mode the accelerator scans out carries kDisplayModeAcceleratorBackedFlag (IOGraphicsTypes.h); the accelerator's display machine
        // says "framebuffer active" (and its pipe accepts transactions) only for such a mode, if the guess of 2026-11-07 holds. Neither Intel's registry entry nor ours had it.
        static uint32_t accBacked = 0, accRead = 0;
        if (!accRead) { accRead = 1; PE_parse_boot_argn("rednavi_fb_accbacked", &accBacked, sizeof(accBacked)); }
        if (accBacked) info->flags |= kDisplayModeAcceleratorBackedFlag;
        return kIOReturnSuccess;
    }

    // The shipped framebuffer drivers answer these two; the base says unsupported. WindowServer asks getTimingInfoForDisplayMode twice while it starts (dtrace, 2026-11-07). The
    // answer is a zeroed structure with kIOTimingIDInvalid and no flags (the timing itself is in the EDID and the mode list, not here); connectFlags gives the same flags as
    // getInformationForDisplayMode. Unverified on hardware until the log shows what WindowServer does next.
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) APPLE_KEXT_OVERRIDE {
        if (!fixedModeQueryAlias && !hasModeTimings && !(fbExp() & 1)) return IOFramebuffer::getTimingInfoForDisplayMode(mode, info);
        if (mode == 0) {
            if (fixedModeQueryAlias) mode = static_cast<IODisplayModeID>(rn_display::fixedModeQueryAlias(0, true, modeCount, curMode));
            else if (hasModeTimings) mode = static_cast<IODisplayModeID>(curMode + 1);
        }
        if (!info || mode < 1 || static_cast<uint32_t>(mode) > modeCount) return kIOReturnUnsupportedMode;
        const uint32_t index = static_cast<uint32_t>(mode - 1);
        const ModeEntry &m = modes[index];
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        rn_navi33::fb::DetailedTiming dt;
        bool have = fixedTiming.pclk_khz && index == curMode &&
            rn_navi33::fb::detailedTimingFromMode(fixedTiming, m.w, m.h, &dt);
        if (!have && hasModeTimings) {
            if (IOService *probe = getProvider()) {
                OSObject *property = probe->copyProperty("fb-mode-timings");
                if (OSData *mt = OSDynamicCast(OSData, property))
                    have = rn_navi33::fb::detailedTimingAt(mt->getBytesNoCopy(), mt->getLength(),
                                                           m.probeIndex, m.w, m.h, &dt);
                if (property) property->release();
            }
        }
        if (!have) {
            if (IOService *probe = getProvider()) {
                OSObject *property = probe->copyProperty("fb-timing");
                if (OSData *wire = OSDynamicCast(OSData, property))
                    have = rn_navi33::fb::detailedTiming(wire->getBytesNoCopy(), wire->getLength(), m.w, m.h, &dt);
                if (property) property->release();
            }
        }
        if (have) {
            info->flags = kIODetailedTimingValid;
            IODetailedTimingInformationV2 &v = info->detailedInfo.v2;
            v.pixelClock = v.minPixelClock = v.maxPixelClock = dt.pixelClockHz;
            v.horizontalActive = dt.hActive;
            v.horizontalBlanking = dt.hBlanking;
            v.horizontalSyncOffset = dt.hSyncOffset;
            v.horizontalSyncPulseWidth = dt.hSyncWidth;
            v.verticalActive = dt.vActive;
            v.verticalBlanking = dt.vBlanking;
            v.verticalSyncOffset = dt.vSyncOffset;
            v.verticalSyncPulseWidth = dt.vSyncWidth;
            v.horizontalSyncConfig = dt.hSyncPositive ? kIOSyncPositivePolarity : 0;
            v.verticalSyncConfig = dt.vSyncPositive ? kIOSyncPositivePolarity : 0;
            v.numLinks = 1;
            v.pixelEncoding = kIOPixelEncodingRGB444;
            v.bitsPerColorComponent = kIOBitsPerColorComponent8;
            v.colorimetry = kIOColorimetryNativeRGB;
            v.dynamicRange = 1;
        }
        return kIOReturnSuccess;
    }
    IOReturn connectFlags(IOIndex index, IODisplayModeID mode, IOOptionBits *flags) APPLE_KEXT_OVERRIDE {
        if (fixedModeQueryAlias) {
            if (index != 0) return kIOReturnBadArgument;
            if (rn_display::fixedModeQueryAlias(static_cast<uint32_t>(mode), true, modeCount, curMode) != 1)
                return kIOReturnUnsupportedMode;
        } else if (hasModeTimings) {
            if (index != 0) return kIOReturnBadArgument;
            const uint32_t idx = mode ? static_cast<uint32_t>(mode) - 1 : curMode;
            if (mode > static_cast<IODisplayModeID>(modeCount) || idx >= modeCount)
                return kIOReturnUnsupportedMode;
            if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (idx == defaultMode ? kDisplayModeDefaultFlag : 0);
            return kIOReturnSuccess;
        } else if (!(fbExp() & 2)) {
            return IOFramebuffer::connectFlags(index, mode, flags);
        }
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }

    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex depth) APPLE_KEXT_OVERRIDE {
        return (hasModeTimings && depth == 0) ? 1ULL : 0ULL;
    }

    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *pi) APPLE_KEXT_OVERRIDE {
        if (!pi) return kIOReturnBadArgument;
        if (mode == 0) {
            if (fixedModeQueryAlias) mode = static_cast<IODisplayModeID>(rn_display::fixedModeQueryAlias(0, true, modeCount, curMode));
            else if (hasModeTimings) mode = static_cast<IODisplayModeID>(curMode + 1);
        }
        if (mode < 1 || static_cast<uint32_t>(mode) > modeCount || depth != 0 || aperture != kIOFBSystemAperture) return kIOReturnUnsupportedMode;
        const ModeEntry &m = modes[mode - 1];
        bzero(pi, sizeof(*pi));
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
        pi->flags = 0;
        pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3;
        pi->bitsPerComponent = 8;
        pi->bitsPerPixel = 32;
        const rn_navi33::fb::Mode fm = {m.w, m.h, m.refresh, m.probeIndex};
        pi->bytesPerRow = rn_navi33::fb::queryPitch(fm, static_cast<uint32_t>(mode - 1) == curMode,
                                                    fbWidth, fbHeight, fbPitch, pitchBytes(m.w));
        pi->activeWidth = m.w;
        pi->activeHeight = m.h;
        pi->componentMasks[0] = 0x00ff0000;
        pi->componentMasks[1] = 0x0000ff00;
        pi->componentMasks[2] = 0x000000ff;
        return kIOReturnSuccess;
    }

    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE {
        if (mode) *mode = static_cast<IODisplayModeID>(curMode + 1);
        if (depth) *depth = 0;
        return kIOReturnSuccess;
    }

    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE { return getCurrentDisplayMode(mode, depth); }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }

    // A mode change: ask the probe to reprogram the pipe (quiesce, DISPCLK, link training if needed, mode registers),
    // then follow its geometry. WindowServer reads the aperture and pixel information again afterwards.
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE {
        calls[5]++;
        if (mode < 1 || static_cast<uint32_t>(mode) > modeCount || (depth != 0 && depth != 1)) return kIOReturnUnsupportedMode;
        const uint32_t targetIdx = static_cast<uint32_t>(mode - 1);
        if (targetIdx == curMode && depth == curDepth) return kIOReturnSuccess;
        IOService *probe = getProvider();
        if (!probe) return kIOReturnNotReady;
        const ModeEntry &m = modes[targetIdx];
        const bool needWireChange = (modes[curMode].probeIndex != m.probeIndex) || (m.refresh != fbRefresh);
        const uint32_t prevProbeIdx = modes[curMode].probeIndex;
        IOLog("RedNaviFB: mode change to %ux%u@%u (depth %d, wire=%d)\n", m.w, m.h, m.refresh, static_cast<int>(depth), needWireChange ? 1 : 0);
        if (needWireChange) {
            IOReturn r = probe->callPlatformFunction("rednavi-set-mode", true, reinterpret_cast<void *>(static_cast<uintptr_t>(m.probeIndex)), nullptr, nullptr, nullptr);
            if (r != kIOReturnSuccess) {
                IOLog("RedNaviFB: the probe refused the mode change (0x%x)\n", r);
                logMode("fail %ux%u@%u idx=%u err=0x%x", m.w, m.h, m.refresh, m.probeIndex, static_cast<unsigned>(r));
                return r;
            }
        }
        if (depth != curDepth) {
            IOReturn dr = probe->callPlatformFunction("rednavi-set-depth", true,
                                                      reinterpret_cast<void *>(static_cast<uintptr_t>(depth)),
                                                      nullptr, nullptr, nullptr);
            if (dr != kIOReturnSuccess) {
                IOLog("RedNaviFB: the probe refused depth %d (0x%x)\n", static_cast<int>(depth), dr);
                if (needWireChange) {
                    (void)probe->callPlatformFunction("rednavi-set-mode", true, reinterpret_cast<void *>(static_cast<uintptr_t>(prevProbeIdx)), nullptr, nullptr, nullptr);
                }
                return dr == kIOReturnUnsupported ? kIOReturnUnsupportedMode : dr;
            }
            curDepth = depth;
        }
        curMode = targetIdx;
        uint64_t v = 0;
        fbWidth = readNumber(probe, "fb-width", &v) ? static_cast<uint32_t>(v) : m.w;
        fbHeight = readNumber(probe, "fb-height", &v) ? static_cast<uint32_t>(v) : m.h;
        if (readNumber(probe, "fb-scanout-phys", &v)) scanoutPhys = v;
        fbPitch = readNumber(probe, "fb-pitch", &v) ? static_cast<uint32_t>(v) : pitchBytes(fbWidth);
        fbRefresh = readNumber(probe, "fb-refresh", &v) ? static_cast<uint32_t>(v) : m.refresh;
        if (diagMap) { diagMap->release(); diagMap = nullptr; }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(scanoutPhys, fbPitch * fbHeight, kIODirectionInOut);
        if (md) { diagMap = md->map(kIOMapInhibitCache); md->release(); }
        logMode("ok %ux%u@%u (wire %ux%u@%u pitch %u)", m.w, m.h, m.refresh, fbWidth, fbHeight, fbRefresh, fbPitch);
        // Immediately re-sync VBL timer period and DCN phase to the new mode (e.g., 60 Hz -> 100 Hz).
        vblDeadline = 0;
        vblNext = 0;
        scheduleVBlank();
        publishVblStats();
        return kIOReturnSuccess;
    }
};

rn_display::MatchGate AMDRedNaviFB::matchGate;

OSDefineMetaClassAndStructors(AMDRedNaviFB, IOFramebuffer)
