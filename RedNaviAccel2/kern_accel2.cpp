// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// RedNaviAccel2: second attempt at the M6 accelerator (docs/M6_ACCELERATOR_STUDY.md). RedNaviAccel answers the device client call by call and gets nowhere; this kext
// instead lets the family run: it subclasses IOGraphicsAccelerator2 and does NOT override start(), stop(), free(), requestProbe(), message() or newUserClient(), so the
// family's own code runs them (the slot table says it implements all six). What the family needs from the subclass are its 17 pure virtuals; this file implements them.
//
// It is on where the defaults of rn_boot_args.h hold; elsewhere probe() refuses unless boot-arg rednavi_accel2 is set. When it is on, RedNaviAccel (probe score 100) is not used for the card because this one scores 200 in the
// same match category. The value of the boot-arg is the stage:
//   1  every hook is logged and configureDevice() fails, so the family's start() stops at its first call into us and nothing else runs (the safe stage: shows what the
//      family calls, in which order, with which arguments);
//   2  configureDevice() and teardownDevice() succeed (they return bool: the family logs "configureDevice failed" on a returned kIOReturnSuccess, which is 0; the first
//      version declared them IOReturn), populateAccelConfig() succeeds without writing (the size of IOAccelConfig is not known; its first bytes are dumped
//      before and after), and the factories hand out instances of the family's own concrete classes by name when the class exists and is not abstract, else NULL.
// The log is the property rednavi-accel2-log of the PCI device (the provider outlives this object when start() fails, and IOLog is not reliably visible), last 256 lines.
// Clean-room: written from the exported symbol tables and the registry of this Mac, no code of the family or of NullMoth.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOAccelerator.h>
#include "../RedNaviAccel/IOGraphicsAccelerator2.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelDisplayMachine.h"
#include "IOAccelDisplayPipe.h"
#include "IOAccelClasses.h"
#include <IOKit/IORangeAllocator.h>
#include "IOAccelTask.h"
#include "../RedNavi/rn_boot_args.h"
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/version.h>
#include <sys/kauth.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <stdarg.h>
#include "../RedNavi/display_policy_io.h"
#include "../RedNavi/navi33_multipipe.h"
#include "accel_abi.h"
#include "scanout_rows.h"

static_assert(sizeof(IOGraphicsAccelerator2) == 3544, "the family class is 3544 bytes in the registry (docs/M6_ACCEL_ABI.md)");

static IOLock *gLogLock;
static OSArray *gLog;          // private; a copy is published (a collection that is a registry property is frozen)
static uint32_t gStage;

static IOService *gProv;
class RedNaviAccel2;
static class RedNaviDisplayMachine *gMachine;   // the display machine the family was given, for the power-on notification
static constexpr uint32_t kRNMaxPipes = rn_navi33::multipipe::kMaxPipes;
static IOFramebuffer *gFb;    // the framebuffer createDisplayPipe was given first (gFbs[0] once it is there), retained, for found_framebuffer
static IOFramebuffer *gFbs[kRNMaxPipes];   // the heads of our framebuffers, by head index (Navi 33 dual-head; one head on the boards that program their own pipe)
static uint32_t gFbCount;
static uint32_t gExpectedHeads = 1;
static enum rn_boot_set gDefaults;       // the table of defaults of the PCI device, read in probe()
static bool bootArg(const char *name, void *value, int size) { return rn_boot_arg(gDefaults, name, value, size); }
static uint32_t gBoardDelay; // kRNAccel2DelayKey of the PCI device, read in probe()
// Seconds to wait before the display bring-up: rednavi_accel2_delay when given (0 turns the wait off), else the board's own.
static uint32_t accel2Delay() {
    uint32_t v = gBoardDelay;
    bootArg("rednavi_accel2_delay", &v, sizeof(v));
    return rn_boot_safe() ? 0 : v;
}
static IOLock *gUpLock;
static thread_call_t gUpCall;   // rnBringUp, allocated in probe()
// Written with gUpLock held: start() finished / the family made a display pipe / the bring-up was scheduled / service registered / provider busy held
static bool gStarted, gPipeMade, gUpDone, gRegistered, gBusyHeld;
static bool gControlAttached, gControlFallbackScheduled;
// Legacy on every board that programs its own pipe; OrderedInherit only when the probe of a board that inherits the GOP's pipe asks for it (rn_display::orderedInheritStart).
static rn_display::BringupMode gBringupMode {rn_display::BringupMode::Legacy};
static bool gOrderedPipeCreated;
static uint32_t gOrderedPipesCreated;
static rn_accel::PresentationCounters gPresCounters;
static inline bool rnOrderedInherit() { return gBringupMode == rn_display::BringupMode::OrderedInherit; }
static void rnMaybeBringUp();
static void rnBringUp(thread_call_param_t, thread_call_param_t);
static IOService *gSelf;     // the accelerator, retained, for the delayed registerService()       // the PCI device, set in probe(); it outlives every object of this kext

// Alignment with the reference driver, switchable without reinstalling: boot-arg rednavi_accel2_exp=<bit mask>. Bit 0: the first megabyte of every GPU address space is reserved (the
// reference treats address 0 as "allocation failed"), bit 1: IOAccelResource2's seven pure virtuals answer instead of returning 0, bit 2: (free), bit 3: the event machine's progress
// checks say "fine" and its timeout returns nothing, bit 4: populateAccelConfig fills the configuration as the reference does, bit 5: IOAccelDisplayPipeCapabilities is published after the
// display bring-up, not in start(). Bit 6: also IOGLBundleName and VRAM,totalMB.
static uint32_t accelExp() {
    static uint32_t v, read;
    if (!read) { read = 1; bootArg("rednavi_accel2_exp", &v, sizeof(v)); }
    return v;
}

// A line of the log, to IOLog and to the provider's property. Safe from any thread that may sleep.
// Last stage of this kext reached, kept in the NVRAM variable rednavi-trace-accel (survives a hang and a power cycle: `nvram rednavi-trace-accel` from the backup stick).
static void rnTrace(const char *what) {
    IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opt) return;
    OSString *str = OSString::withCString(what);
    if (str) { opt->setProperty("rednavi-trace-accel", str); str->release(); }
    opt->release();
}
static void rnNote(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rnNote(const char *fmt, ...) {
    char line[220];
    va_list ap;
    va_start(ap, fmt);
    int n = 0;
    uint64_t now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    n = snprintf(line, sizeof(line), "[%llu.%03llu] ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000);   // seconds since boot, to order the log against WindowServer's start
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    IOLog("RedNaviAccel2: %s\n", line);
    if (!gLog || !gLogLock || !gProv) return;
    OSString *s = OSString::withCString(line);
    if (!s) return;
    IOLockLock(gLogLock);
    if (gLog->getCount() >= 600) gLog->removeObject(0);
    gLog->setObject(s);
    if (OSArray *snapshot = OSArray::withArray(gLog)) {
        gProv->setProperty("rednavi-accel2-log", snapshot);
        snapshot->release();
    }
    IOLockUnlock(gLogLock);
    s->release();
}

// The words the display bring-up reads: accelerator +0xc78 (bit 0x02 enabled) and +0xcb0 (framebuffer ceiling), machine +0x108 count and +0x10c mode-change nesting,
// pipe +0x282 (WSAA defer flag) and +0x298 (active). Offsets are measured on macOS 15.8.2 (24.6 kernels) from the family's code by a study of another driver: unverified here
// until the log shows them change.
static void rnFlags(const char *when, IOService *acc, IOAccelDisplayMachine *m) {
    const uint8_t *a = reinterpret_cast<const uint8_t *>(acc), *mb = reinterpret_cast<const uint8_t *>(m);
    IOAccelDisplayPipe *p = m ? m->getDisplayPipe(0) : nullptr;
    const uint8_t *pb = reinterpret_cast<const uint8_t *>(p);
    rnNote("flags %s: accel+0xc78 %02x, +0xcb0 %u; machine+0x108 %u, +0x10c %u; pipe+0x282 %02x, +0x298 %02x; active(0) %d", when,
           a[0xc78], *reinterpret_cast<const uint32_t *>(a + 0xcb0), *reinterpret_cast<const uint32_t *>(mb + 0x108), *reinterpret_cast<const uint32_t *>(mb + 0x10c),
           pb ? pb[0x282] : 0xff, pb ? pb[0x298] : 0xff, m ? (int)m->isFramebufferActive(0) : -1);
}

static void rnDumpWords(const char *what, const void *p, uint32_t bytes) {
    const uint32_t *w = static_cast<const uint32_t *>(p);
    for (uint32_t i = 0; i < bytes / 4; i += 8) {
        char s[96];
        int len = 0;
        for (uint32_t j = i; j < i + 8 && j < bytes / 4; j++) len += snprintf(s + len, sizeof(s) - (size_t)len, "%s%08x", j > i ? " " : "", w[j]);
        rnNote("%s +0x%x: %s", what, i * 4, s);
    }
}

// Stub subclasses of the abstract memory, resource, context and surface classes (generated by tools/accel_vtable.py --header-chain).
#include "stubs.inc"

// The stamps the event machine reads to learn how far the engines got. Two panics fixed the shape of this:
//  - NULL: IOAccelEventMachineFast2::checkGPUProgress read a null base address (the machine's init has to hand it over with setStampBaseAddress);
//  - raw memory from getStampMemory(): IOAccelDevice2::deviceStart + 0x32 read the first word of the returned pointer as a vtable and called slot 4 (OSObject::retain)
//    through it (RDI was the stamp page, RCX = 0, CR2 = 0x20), so getStampMemory() returns an OSObject, in all likelihood an IOMemoryDescriptor that the device maps into
//    its client.
// So: one zeroed 64 KB buffer descriptor (the event machine is initialised for 1000 stamps of 64 bytes, and with 4096 bytes IOAccelDeviceCreateWithAPIProperty in
// user space faulted one page past the mapped memory; the Intel accelerator's 64-byte slots are in docs/logs/intel_device_client_selector2.txt),
// its address for the event machine and the descriptor itself for getStampMemory(). Nothing writes stamps yet, so every channel looks idle.
static uint32_t rnStampSize() {
    uint32_t v = 0x10000;       // rednavi_accel2_stampsize=<hex>: length of the buffer (the experiment: does the fault move with the end?)
    bootArg("rednavi_accel2_stampsize", &v, sizeof(v));
    return v;
}
static IOBufferMemoryDescriptor *rnStampDesc() {
    static IOBufferMemoryDescriptor *d;
    if (!d) {
        d = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, rnStampSize(), 0x1000);
        if (d) {
            bzero(d->getBytesNoCopy(), rnStampSize());
            // Experiment knobs: IOAccelDeviceCreateWithAPIProperty scans this memory and falls off its end when it is all zero (the fault is exactly at the end of the
            // mapping, with 4 KB and with 64 KB), so something nonzero is expected in it. rednavi_accel2_stampfill=<hex> fills every 32-bit word, rednavi_accel2_stampslot=<hex>
            // sets the first word of every 64-byte slot (applied after the fill).
            uint32_t *w = static_cast<uint32_t *>(d->getBytesNoCopy());
            uint32_t v = 0;
            if (bootArg("rednavi_accel2_stampfill", &v, sizeof(v))) for (unsigned i = 0; i < rnStampSize() / 4; i++) w[i] = v;
            if (bootArg("rednavi_accel2_stampslot", &v, sizeof(v))) for (unsigned i = 0; i < rnStampSize() / 4; i += 16) w[i] = v;
        }
    }
    return d;
}
static void *rnStampPage() {
    IOBufferMemoryDescriptor *d = rnStampDesc();
    return d ? d->getBytesNoCopy() : nullptr;
}

// The event machine: the family's IOAccelEventMachineFast2 implements all but four of its virtuals (the ones that write a stamp or a barrier into the command stream of
// the hardware engine); those four are ours. In this first version they log and do nothing, so the family can build and initialise the object.
class RedNaviEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(RedNaviEventMachine)
public:
    bool init(IOGraphicsAccelerator2 *, unsigned int, int) override;
    unsigned int getStampOffset(int) override;
    long writeStamp(int, vendevtCommandRec *, unsigned int) override;
    long prepareBarrier(vendevtBarrierRec *) override;
    long completeBarrier(vendevtBarrierRec *) override;
    long writeBarrierElement(vendevtBarrierRec *, int, unsigned int) override;
    bool checkGPUProgress() override;
    bool checkChannelProgress(int) override;
    void *eventTimeout(int) override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviEventMachine) == 3376, "IOAccelEventMachineFast2 is 3376 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviEventMachine, IOAccelEventMachineFast2)
void RedNaviEventMachine::rnPad0() {} void RedNaviEventMachine::rnPad1() {} void RedNaviEventMachine::rnPad2() {} void RedNaviEventMachine::rnPad3() {}
// Progress checks (bit 3): the family's own run on an engine that never reports a stamp, and say "GPU stuck"; the reference driver says everything is fine and has no timeout action.
bool RedNaviEventMachine::checkGPUProgress() { return (accelExp() & 8) ? true : IOAccelEventMachineFast2::checkGPUProgress(); }
bool RedNaviEventMachine::checkChannelProgress(int c) { return (accelExp() & 8) ? true : IOAccelEventMachineFast2::checkChannelProgress(c); }
void *RedNaviEventMachine::eventTimeout(int c) { return (accelExp() & 8) ? nullptr : IOAccelEventMachineFast2::eventTimeout(c); }
bool RedNaviEventMachine::init(IOGraphicsAccelerator2 *a, unsigned int n, int m) {
    // Experiment knobs (internal EFI boot-args, no reinstall): the arguments the family passes (1000, 1) against what Intel's reply of selector 2 suggests (0x40 at +0x14).
    uint32_t arg = 0;
    // m is the number of stamps the device client lists (the table of selector 2 has that many offsets): the family passes 1, Intel's reply has 64.
    unsigned int n2 = n;
    int m2 = 64;
    if (bootArg("rednavi_accel2_em_n", &arg, sizeof(arg))) n2 = arg;
    if (bootArg("rednavi_accel2_em_m", &arg, sizeof(arg))) m2 = static_cast<int>(arg);
    void *st = rnStampPage();
    if (bootArg("rednavi_accel2_em_early", &arg, sizeof(arg)) && arg && st) setStampBaseAddress(static_cast<volatile unsigned int *>(st));   // before the family's init
    bool ok = IOAccelEventMachineFast2::init(a, n2, m2);
    rnNote("event machine init(%p, %u, %d) asked by the family, called with (%u, %d): family init %s, stamp page %p", (void *)a, n, m, n2, m2, ok ? "true" : "false", st);
    if (ok && st && !(bootArg("rednavi_accel2_em_early", &arg, sizeof(arg)) && arg)) setStampBaseAddress(static_cast<volatile unsigned int *>(st));
    return ok;
}
// The offset of a channel's stamp in the stamp memory. Intel's subclass overrides this, the family's default leaves the table that selector 2 of the device client returns
// (at 0x5c) all zero: the Intel one holds 63 offsets, 0x40 to 0xfc0 in steps of 0x40 (docs/logs/intel_device_client_selector2.txt), and the framework's IOAccelDeviceCreate
// crashed with ours. Intel's table starts at 0x58 with 0 and goes 0x40, 0x80, ... so the offset is channel * 64 (the first version had (channel + 1) * 64, one slot
// off); 1000 stamps fit in the 64 KB buffer.
unsigned int RedNaviEventMachine::getStampOffset(int channel) {
    return channel >= 0 && channel < 1000 ? static_cast<unsigned int>(channel) * 0x40u : 0u;
}
long RedNaviEventMachine::writeStamp(int ch, vendevtCommandRec *rec, unsigned int v) { rnNote("event machine writeStamp(channel %d, %p, %u)", ch, (void *)rec, v); return 0; }
long RedNaviEventMachine::prepareBarrier(vendevtBarrierRec *b) { rnNote("event machine prepareBarrier(%p)", (void *)b); return 0; }
long RedNaviEventMachine::completeBarrier(vendevtBarrierRec *b) { rnNote("event machine completeBarrier(%p)", (void *)b); return 0; }
long RedNaviEventMachine::writeBarrierElement(vendevtBarrierRec *b, int i, unsigned int v) { rnNote("event machine writeBarrierElement(%p, %d, %u)", (void *)b, i, v); return 0; }

// The display machine (what the family does when a framebuffer changes mode or powers off): all of it is the family's except the two notifications that tell the
// hardware-specific part, which are ours. Logged and answered with true for now.
class RedNaviDisplayMachine : public IOAccelDisplayMachine {
    OSDeclareDefaultStructors(RedNaviDisplayMachine)
public:
    long displayModeWillChange() override;
    long displayModeDidChange() override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviDisplayMachine) == 376, "IOAccelDisplayMachine is 376 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviDisplayMachine, IOAccelDisplayMachine)
void RedNaviDisplayMachine::rnPad0() {} void RedNaviDisplayMachine::rnPad1() {} void RedNaviDisplayMachine::rnPad2() {} void RedNaviDisplayMachine::rnPad3() {}
// The family calls both as bool and panics on false ("display_mode_did_change: driver returns false", IOAccelDisplayMachine.cpp:345, seen 2026-11-04): true is success.
long RedNaviDisplayMachine::displayModeWillChange() { rnNote("display machine displayModeWillChange"); return 1; }
long RedNaviDisplayMachine::displayModeDidChange() {
    rnNote("display machine displayModeDidChange");
    if (gSelf) static_cast<IOGraphicsAccelerator2 *>(gSelf)->enableAccelerator();
    return 1;
}

// The display machine has its pipe. The family's found_framebuffer calls createDisplayPipe first, stores what it returned in the machine's table after that and counts the framebuffer last,
// so gFb, or a pipe returned by createDisplayPipe, does not mean the machine can be asked about it: isFramebufferActive(0) reads through a null pointer until then. A pipe the family
// failed to make is counted as well, hence both checks.
static bool rnPipeReady() { return gMachine && gMachine->getFramebufferCount() > 0 && gMachine->getDisplayPipe(0); }

// The family's display pipe client, as far as it is called from here: only the function the family exports as IOAccelDisplayPipeUserClient2::init(OSDictionary*, task*) (docs/M6_ACCEL_ABI.md). No
// vtable and no metaclass are emitted for this declaration; an instance comes from the family's metaclass by name.
class IOAccelDisplayPipeUserClient2 : public IOUserClient {
public:
    bool init(OSDictionary *, task_t);
};

// The memory behind the framebuffer resource of the display pipe: the live scanout surface the probe brings up (VRAM seen through BAR0), not a new allocation. The family's
// init_framebuffer_resource calls the pipe's initFramebufferResource (virtual) and takes the IOAccelMemory it returns; NULL makes it fail and leaves the pipe inactive
// (measured on the desktop: pipe+0x298 stays 0 and isFramebufferActive(0) is 0). Layout, from the family's IOAccelVidMemory::init (+0x40 total length, +0xc8 and +0xc0 zeroed
// there) and from a study of another driver (+0xc8 holds the physical address): measured by the dumps this class logs, unverified until they agree.
class RedNaviScanoutMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(RedNaviScanoutMemory)
public:
    long getPhysicalSegment(unsigned long long offset, unsigned long long *length) override;
    long allocPhysical() override;
    long deallocPhysical() override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviScanoutMemory) == 272, "IOAccelVidMemory is 272 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviScanoutMemory, IOAccelVidMemory)
void RedNaviScanoutMemory::rnPad0() {} void RedNaviScanoutMemory::rnPad1() {} void RedNaviScanoutMemory::rnPad2() {} void RedNaviScanoutMemory::rnPad3() {}
long RedNaviScanoutMemory::getPhysicalSegment(unsigned long long offset, unsigned long long *length) {
    uint8_t *b = reinterpret_cast<uint8_t *>(this);
    uint64_t total = *reinterpret_cast<uint64_t *>(b + 0x40), phys = *reinterpret_cast<uint64_t *>(b + 0xc8);
    if (offset >= total) { if (length) *length = 0; return 0; }
    if (length) *length = total - offset;
    return static_cast<long>(phys + offset);
}
long RedNaviScanoutMemory::allocPhysical() { return 1; }     // nothing to allocate: the surface exists
long RedNaviScanoutMemory::deallocPhysical() { return 1; }   // and is not ours to free

// The family's IOAccelSysMemory is declared abstract (its allocator answers nothing, "newSysMemory ... -> 0 (abstract)" in the log), so IOAccelSysMemory::withMemoryDescriptor, which the
// transaction end uses to wrap the IOSurface of a plane, got no object and answered kIOReturnNoMemory (0xe00002bd). The shipped AMD class overrides only init and free; this one
// overrides nothing, the family's implementations do the work.
class RedNaviSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(RedNaviSysMemory)
public:
    virtual void rnPadS0(); virtual void rnPadS1(); virtual void rnPadS2(); virtual void rnPadS3();
};
static_assert(sizeof(RedNaviSysMemory) == 408, "IOAccelSysMemory is 408 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviSysMemory, IOAccelSysMemory)
void RedNaviSysMemory::rnPadS0() {} void RedNaviSysMemory::rnPadS1() {} void RedNaviSysMemory::rnPadS2() {} void RedNaviSysMemory::rnPadS3() {}

// IOAccelResource2's seven pure virtuals. They answer from the resource's fields as the reference driver reads them (offsets: +0x88 the resource's memory, +0xae the base level, +0xb8 and
// +0xc0 the two pitches, +0xd0 the size; the fields of the memory are the ones RedNaviScanoutMemory fills). Without bit 1 of rednavi_accel2_exp they return 0 as the stubs did.
long RedNaviResource2::rebuildPagingBuffer() { return 0; }
long RedNaviResource2::getLevelOffset(unsigned char a0, unsigned char a1, int *a2) {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *r = reinterpret_cast<const uint8_t *>(this);
    if (a2) { const uint8_t base = r[0xae]; *a2 = static_cast<int>(*reinterpret_cast<const uint32_t *>(r + 0xb8) >> (a1 >= base ? a1 - base : 0)); }
    return static_cast<long>(static_cast<uint64_t>(a0) * *reinterpret_cast<const uint64_t *>(r + 0xd0));
}
long RedNaviResource2::getBackingLevelOffset(unsigned char a0, unsigned char a1, int *a2) {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *r = reinterpret_cast<const uint8_t *>(this);
    if (a2) { const uint8_t base = r[0xae]; *a2 = static_cast<int>(*reinterpret_cast<const uint32_t *>(r + 0xc0) >> (a1 >= base ? a1 - base : 0)); }
    return static_cast<long>(static_cast<uint64_t>(a0) * *reinterpret_cast<const uint64_t *>(r + 0xd0));
}
long RedNaviResource2::calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *a0, unsigned long long *a1) {
    if (rnOrderedInherit()) {
        // Without the descriptor length, the family rejects every plane before performTransaction.
        uint64_t bytes = 0;
        const rn_accel::AbiStatus st = rn_accel::iosurfaceCacheBytes(
            rn_accel::findAbiProfile(version_major, version_minor),
            reinterpret_cast<const uint8_t *>(this), sizeof(*this), a0, a1, &bytes);
        const uint32_t cnt = gPresCounters.recordCache(st, bytes);
        if (gSelf && (cnt == 1 || !(cnt & 15) || st != rn_accel::AbiStatus::Ok)) {
            gSelf->setProperty("display-abi-status", rn_accel::abiStatusName(st));
            gSelf->setProperty("display-cache-ok-count", gPresCounters.cacheOk, 32);
            gSelf->setProperty("display-cache-zero-count", gPresCounters.cacheZero, 32);
            gSelf->setProperty("display-cache-error-count", gPresCounters.cacheError, 32);
        }
        static unsigned reported;
        const unsigned bit = st == rn_accel::AbiStatus::Ok ? 1u : 2u;
        if (!(__atomic_fetch_or(&reported, bit, __ATOMIC_RELAXED) & bit))
            rnNote("IOSurface cache bytes %llu (status %s)", static_cast<unsigned long long>(bytes), rn_accel::abiStatusName(st));
        return static_cast<long>(bytes);
    }
    if (!(accelExp() & 2)) return 0;
    const uint64_t size = *reinterpret_cast<const uint64_t *>(reinterpret_cast<const uint8_t *>(this) + 0xd0);
    if (a0) *a0 = size;
    if (a1) *a1 = 1;
    return static_cast<long>(size);
}
long RedNaviResource2::addToAperture() {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *vm = *reinterpret_cast<uint8_t *const *>(reinterpret_cast<const uint8_t *>(this) + 0x88);
    return vm && *reinterpret_cast<const uint64_t *>(vm + 0xc8) != 0 && *reinterpret_cast<const uint64_t *>(vm + 0x40) != 0 ? 1 : 0;
}
long RedNaviResource2::removeFromAperture() { return 0; }
long RedNaviResource2::getApertureMemoryDescriptor(unsigned long long *) { return 0; }

// The memory map's three pure virtuals. A map of the scanout memory reports success without writing a page table entry: the display engine reads the surface at its physical
// address, not through the GPU's page tables (which this driver does not drive from the family). IOAccelResource2::prepare() needs commitIntoGPUPageTable to say true (the
// stub's 0 made it fail, so the pipe's active byte was never set). Every other map keeps the old answer, false. Which maps are the scanout's is found by looking for one of
// the scanout memories among the words of the map object (the offset of the memory pointer is logged once).
// A ring: WindowServer's display set-up rebuilds the pipe (and with it the scanout memory) on every display change, 35 times in 10 minutes; a table that stopped taking new entries after 8
// left the later scanout maps unrecognised, the pipe never became active again and transactionEnd answered NotReady.
static const unsigned kScanoutRing = 64;
static RedNaviScanoutMemory *gScanout[kScanoutRing];
static unsigned gScanoutCount, gScanoutNext;
static bool isScanoutMap(const void *map, unsigned *at) {
    const uint64_t *w = static_cast<const uint64_t *>(map);
    for (unsigned i = 2; i < 35; i++)
        for (unsigned k = 0; k < gScanoutCount; k++)
            if (w[i] == reinterpret_cast<uint64_t>(gScanout[k])) { if (at) *at = i * 8; return true; }
    return false;
}
long RedNaviMemoryMap::commitIntoGPUPageTable() {
    unsigned at = 0;
    bool sc = isScanoutMap(this, &at);
    const uint64_t *w = reinterpret_cast<const uint64_t *>(this);
    static unsigned said;
    if (said++ < 40) rnNote("MemoryMap::commitIntoGPUPageTable(%p): %s (memory at +0x%x, task %llx, gpu address word +0x98 %llx)", (void *)this, sc ? "scanout, true" : "other map, true", at, w[18], w[19]);
    // Every map says true: the transaction end prepares the map of each plane's surface, and a false from here made IOAccelMemoryMap::prepare() fail, IOAccelGraphicsAccelerator2::
    // freeWaitToPrepareVidMap give up and transactionEnd answer kIOReturnNoResources (0xe00002be). Nothing here writes a GPU page table; the surfaces are read by the CPU copy of performTransaction.
    return 1;
}
long RedNaviMemoryMap::updateGPUPageTable() {
    bool sc = isScanoutMap(this, nullptr);
    static unsigned said;
    if (said++ < 40) rnNote("MemoryMap::updateGPUPageTable(%p): %s", (void *)this, sc ? "scanout, true" : "other map, true");
    return 1;
}
long RedNaviMemoryMap::releaseFromGPUPageTable() {
    rnNote("MemoryMap::releaseFromGPUPageTable(%p)", (void *)this);
    return 0;
}

// What the transaction object and the kernel's IOSurface offer, declared by their exported (non-virtual) functions: the planes of a transaction hold a surface or a resource
// per (plane, layer); neither class has a header here. Return types are not in the symbol names: these are the natural ones (unverified until the log shows sane values).
class IOAccelDisplayPipeTransaction2 : public OSObject {
public:
    void *getPlaneIOSurface(unsigned int plane, unsigned int layer) const;
    void *getPlaneResource(unsigned int plane, unsigned int layer) const;
    unsigned int getTransactionID() const;
    unsigned int getTransactionDirtyBits() const;
    unsigned int getTransactionOptions() const;
};
class IOSurface : public OSObject {
public:
    unsigned int getWidth() const;
    unsigned int getHeight() const;
    unsigned int getBytesPerRow() const;
    unsigned int getPixelFormat() const;
    unsigned int getSurfaceID() const;      // the id user space sees (IOSurfaceGetID); the plug-in's staged frames are named by it
    IOMemoryDescriptor *getMemoryDescriptor() const;
};

// The graphics device control object of the card. Every graphics driver publishes a subclass of AppleGraphicsDeviceControl (Intel's is IntelFBClientControl) attached to its PCI
// device; Apple's AppleGraphicsDevicePolicy then attaches under it, and the window server asks it two things when it starts (or restarts): who the vendor is (command 1) and which
// framebuffers the GPU drives (command 0x980), building one display pipe per answer. On this desktop no such object exists (debug-gpus has "agdp" 0, no AppleGraphicsDevicePolicy
// node), the window server composes in software ("Unsupported sw composite destination") and sends the display nothing. The layout is that of macOS 15.8.2 from the exported symbols
// (the pure virtual is the variant with IOExternalMethodArguments, slot 266; the one with AGDCClientState_t, slot 267, is the base's; size 0x110) and from a study of another
// driver for the two answers, which are packed structures described below. Unverified on hardware until WindowServer's requests show in the log.
class AGDCClientState_t;
class AppleGraphicsDeviceControl : public IOService {
    OSDeclareAbstractStructors(AppleGraphicsDeviceControl)
public:
    uint8_t rn_pad_AppleGraphicsDeviceControl[272 - sizeof(IOService)];
    // The base overrides these five IOService virtuals (exported symbols): declared so that a subclass's vtable points at them and not at IOService's.
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    void stop(IOService *) APPLE_KEXT_OVERRIDE;
    IOReturn message(UInt32, IOService *, void *) APPLE_KEXT_OVERRIDE;
    bool terminate(IOOptionBits = 0) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE;
    virtual IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long *, unsigned long, unsigned long *, unsigned long *, IOExternalMethodArguments *) = 0;   // slot 266
    virtual IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long *, unsigned long, unsigned long *, unsigned long *, AGDCClientState_t *);   // slot 267
    virtual void _RESERVEDAppleGraphicsDeviceControl0();   // slot 268
    virtual void _RESERVEDAppleGraphicsDeviceControl1();
    virtual void _RESERVEDAppleGraphicsDeviceControl2();
    virtual void _RESERVEDAppleGraphicsDeviceControl3();
    virtual void _RESERVEDAppleGraphicsDeviceControl4();
    virtual void _RESERVEDAppleGraphicsDeviceControl5();
    virtual void _RESERVEDAppleGraphicsDeviceControl6();
    virtual void _RESERVEDAppleGraphicsDeviceControl7();   // slot 275
};
static_assert(sizeof(IOService) < 272, "AppleGraphicsDeviceControl is 272 bytes in the registry");
static uint32_t fbHeadIndex(IOFramebuffer *fb, uint32_t fallback) {
    if (fb) {
        if (IOService *prov = fb->getProvider()) {
            if (OSNumber *hn = OSDynamicCast(OSNumber, prov->getProperty("head-index"))) {
                uint64_t v = hn->unsigned64BitValue();
                if (v < kRNMaxPipes) return static_cast<uint32_t>(v);
            }
        }
        if (OSNumber *di = OSDynamicCast(OSNumber, fb->getProperty("IOFBDependentIndex"))) {
            uint64_t v = di->unsigned64BitValue();
            if (v < kRNMaxPipes) return static_cast<uint32_t>(v);
        }
    }
    return fallback < kRNMaxPipes ? fallback : 0u;
}

class RedNaviGraphicsControl : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(RedNaviGraphicsControl)
public:
    IOReturn vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize, unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *args) override;
};
static_assert(sizeof(RedNaviGraphicsControl) == 272, "the subclass adds no members");
OSDefineMetaClassAndStructors(RedNaviGraphicsControl, AppleGraphicsDeviceControl)
static IOService *gControlPCI;          // the PCI device the control object is attached to
static unsigned gControlCalls;
struct RNModeTiming {                    // struct rn_mode of RedNavi/edid.h (the probe publishes it as "fb-timing"); same layout, 28 bytes
    uint32_t pclk_khz;
    uint16_t hactive, hfp, hsync, hbp, htotal;
    uint16_t vactive, vfp, vsync, vbp, vtotal;
    uint8_t hsync_pos, vsync_pos, preferred, vic;
    uint16_t refresh_hz;
};
#pragma pack(push, 1)
struct RNVendorInfo {                    // command 1, 0x2c bytes
    uint32_t version; char name[0x20]; uint32_t vendorID; uint32_t vendorClass;
};
struct RNGpuCaps {                       // command 0x980, 0xdc bytes
    uint64_t portMask; uint64_t portFeature[3]; uint32_t count[4]; uint32_t maxFramebuffers; uint64_t pci; uint64_t framebuffer[20];
};
#pragma pack(pop)
static_assert(sizeof(RNVendorInfo) == 0x2c && sizeof(RNGpuCaps) == 0xdc, "the packed answer sizes the window server checks");
IOReturn RedNaviGraphicsControl::vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize, unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *) {
    unsigned n = ++gControlCalls;
    if (n <= 60) rnNote("graphics control: command 0x%x, in %lu bytes, out %p, outSize %lu", cmd, inSize, (void *)out, outSize ? *outSize : 0);
    if (cmd == 1) {
        if (!out || !outSize || *outSize != sizeof(RNVendorInfo)) return kIOReturnBadArgument;
        RNVendorInfo *v = reinterpret_cast<RNVendorInfo *>(out);
        memset(v, 0, sizeof(*v));
        v->version = 0x30000;
        strlcpy(v->name, "AMD", sizeof(v->name));
        v->vendorID = 0x1002;
        v->vendorClass = 2;
        return kIOReturnSuccess;
    }
    // Command 3: asked right after command 1 when the object starts (the log shows out 4 bytes). The shipped AMD GPU wrangler (AMDRadeonX6000_AmdGpuWrangler, which answers only 1 and
    // 3) writes the 32-bit value 3 there and returns success; what the 3 means is not known (read from the class's code on this Mac, unverified here).
    if (cmd == 3) {
        if (!out || !outSize || *outSize < sizeof(uint32_t)) return kIOReturnBadArgument;
        *reinterpret_cast<uint32_t *>(out) = 3;
        return kIOReturnSuccess;
    }
    if (cmd == 0x980) {
        if (!out || !outSize || *outSize != sizeof(RNGpuCaps)) return kIOReturnBadArgument;
        RNGpuCaps *c = reinterpret_cast<RNGpuCaps *>(out);
        memset(c, 0, sizeof(*c));
        uint64_t fbPtrs[kRNMaxPipes] {};
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < kRNMaxPipes; i++) {
            if (gFbs[i]) fbPtrs[cnt++] = reinterpret_cast<uint64_t>(gFbs[i]);
        }
        const auto caps = rn_navi33::multipipe::buildAgdcCaps(fbPtrs, cnt);
        c->portMask = caps.portMask;
        for (int i = 0; i < 4; i++) c->count[i] = caps.count[i];
        c->maxFramebuffers = caps.maxFramebuffers;
        c->pci = reinterpret_cast<uint64_t>(gControlPCI);
        for (uint32_t i = 0; i < caps.maxFramebuffers && i < 20; i++) c->framebuffer[i] = caps.framebuffers[i];
        rnNote("0x980 answered: heads=%u portMask=0x%llx fb0=%p fb1=%p", c->maxFramebuffers, c->portMask,
               (void *)(cnt > 0 ? reinterpret_cast<void *>(fbPtrs[0]) : nullptr),
               (void *)(cnt > 1 ? reinterpret_cast<void *>(fbPtrs[1]) : nullptr));
        return kIOReturnSuccess;
    }
    // Command 0x921 (link configuration of one head) and 0x711 (extended capability, type 0x10 = plane scaler): both are what CoreDisplay's display-pipe set-up reads before it builds the
    // IOPresentment map. The layouts are those the reference driver answers, passed on as facts: 0x921 is 0xb0 bytes in and out (framebuffer index at +0, group at +4, flags at +8, a
    // timing record from +0x10, port at +0xa4, stream +0xa8, state +0xac); 0x711 is 0x196c bytes (index +0, type +4, count +8, entries of 0x32c bytes from +0xc). Timings come from the probe.
    if (cmd == 0x921 || cmd == 0x711) {
        uint32_t want = cmd == 0x921 ? 0xb0 : 0x196c;
        if (!in || !out || !outSize || inSize != want || *outSize != want) return kIOReturnBadArgument;
        if (out != in) memcpy(out, in, want);
        uint8_t *o = reinterpret_cast<uint8_t *>(out);
        uint32_t idx = *reinterpret_cast<uint32_t *>(o);
        if (idx >= gFbCount || idx >= kRNMaxPipes || !gFbs[idx]) return kIOReturnBadArgument;
        IOService *prov = gFbs[idx]->getProvider();
        OSObject *tdObj = prov ? prov->copyProperty("fb-timing") : nullptr;
        OSData *td = OSDynamicCast(OSData, tdObj);
        if (!td || td->getLength() != sizeof(RNModeTiming)) { if (tdObj) tdObj->release(); return kIOReturnNotFound; }
        RNModeTiming timingCopy {};
        memcpy(&timingCopy, td->getBytesNoCopy(), sizeof(timingCopy));
        tdObj->release();
        const RNModeTiming *m = &timingCopy;
        if (cmd == 0x921) {
            memset(o + 4, 0, want - 4);
            *reinterpret_cast<int32_t *>(o + 4) = -1;
            *reinterpret_cast<uint64_t *>(o + 8) = 0x1 | 0x2 | 0x8;
            IODetailedTimingInformationV2 tv;
            memset(&tv, 0, sizeof(tv));
            uint64_t hz = static_cast<uint64_t>(m->pclk_khz) * 1000;
            tv.pixelClock = tv.minPixelClock = tv.maxPixelClock = hz;
            tv.horizontalActive = m->hactive; tv.horizontalBlanking = m->htotal - m->hactive;
            tv.horizontalSyncOffset = m->hfp; tv.horizontalSyncPulseWidth = m->hsync;
            tv.verticalActive = m->vactive; tv.verticalBlanking = m->vtotal - m->vactive;
            tv.verticalSyncOffset = m->vfp; tv.verticalSyncPulseWidth = m->vsync;
            tv.horizontalSyncConfig = m->hsync_pos ? 1 : 0; tv.verticalSyncConfig = m->vsync_pos ? 1 : 0;
            tv.numLinks = 1; tv.pixelEncoding = 1; tv.bitsPerColorComponent = 2; tv.colorimetry = 1; tv.dynamicRange = 1;
            static_assert(sizeof(IODetailedTimingInformationV2) == 160, "the record the answer holds is the V2 timing without its first 12 bytes (0x94)");
            memcpy(o + 0x10, reinterpret_cast<uint8_t *>(&tv) + 12, 0x94);
            *reinterpret_cast<uint32_t *>(o + 0xa4) = 1 + idx;
            *reinterpret_cast<uint32_t *>(o + 0xa8) = 0;
            *reinterpret_cast<uint32_t *>(o + 0xac) = 1;
            if (n <= 60) rnNote("0x921[idx %u] answered: %ux%u, %llu Hz pixel clock, htotal %u vtotal %u", idx, m->hactive, m->vactive, hz, m->htotal, m->vtotal);
            return kIOReturnSuccess;
        }
        uint32_t type = *reinterpret_cast<uint32_t *>(o + 4);
        if (type != 0x10) return kIOReturnUnsupported;
        memset(o + 8, 0, want - 8);
        *reinterpret_cast<uint32_t *>(o + 8) = 1;
        uint8_t *e = o + 0xc;
        uint32_t h = m->vactive, w = m->hactive;
        *reinterpret_cast<uint32_t *>(e + 0x000) = 0x80004; *reinterpret_cast<uint32_t *>(e + 0x01c) = 1;
        *reinterpret_cast<uint32_t *>(e + 0x024) = h; *reinterpret_cast<uint32_t *>(e + 0x028) = w;
        *reinterpret_cast<uint32_t *>(e + 0x02c) = h; *reinterpret_cast<uint32_t *>(e + 0x030) = w;
        *reinterpret_cast<uint32_t *>(e + 0x034) = 0x70007;
        *reinterpret_cast<uint32_t *>(e + 0x1a4) = 1;
        *reinterpret_cast<uint32_t *>(e + 0x1ac) = h; *reinterpret_cast<uint32_t *>(e + 0x1b0) = w;
        *reinterpret_cast<uint32_t *>(e + 0x1b4) = h; *reinterpret_cast<uint32_t *>(e + 0x1b8) = w;
        *reinterpret_cast<uint32_t *>(e + 0x1bc) = 0x70007;
        if (n <= 60) rnNote("0x711 type 0x10 answered: %ux%u", w, h);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}
// Attach the control object to the PCI device now that the framebuffer exists (the answer to command 0x980 lists it). Thread context.
static void attachGraphicsControl() {
    if (gUpLock) {
        IOLockLock(gUpLock);
        if (gControlAttached) { IOLockUnlock(gUpLock); return; }
        gControlAttached = true;
        IOLockUnlock(gUpLock);
    }
    if (!gFb || !gProv) {
        if (gUpLock) { IOLockLock(gUpLock); gControlAttached = false; IOLockUnlock(gUpLock); }
        rnNote("graphics control: no framebuffer yet (%p) or no PCI device (%p): not attached", (void *)gFb, (void *)gProv);
        return;
    }
    RedNaviGraphicsControl *g = OSTypeAlloc(RedNaviGraphicsControl);
    if (!g) { rnNote("graphics control: no memory"); return; }
    gControlPCI = gProv;
    bool ok = g->init(nullptr) && g->attach(gProv) && g->start(gProv);
    rnNote("graphics control %p: init/attach/start -> %d (heads=%u/%u)", (void *)g, ok, gFbCount, gExpectedHeads);
    if (!ok) { g->detach(gProv); g->release(); }
}

// The display pipe of this driver, as the real AMD pipe is built (AMDRadeonX5000_AMDAccelDisplayPipe derives from IOAccelDisplayPipe and redefines init, the framebuffer resource,
// the transaction interrupts and validate/perform/isTransactionComplete/submitTransaction, per tools/accel_vtable.py). First step: init and initFramebufferResource, logged; the rest is the
// family's. Boot-arg rednavi_accel2_pipe_class=1 makes newDisplayPipe hand this class to the family; rednavi_accel2_pipe_nores=1 makes initFramebufferResource not register a resource
// (what the family gets today is a stub IOAccelResource2, 384 bytes, which is not a scanout buffer).
class RedNaviDisplayPipe : public IOAccelDisplayPipe {
    OSDeclareDefaultStructors(RedNaviDisplayPipe)
public:
    bool init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *machine, IOFramebuffer *fb, unsigned int index) override;
    long initFramebufferResource(unsigned int index, IOAccelResource2 *res) override;
    long destroyFramebufferResource(unsigned int index, IOAccelResource2 *res) override;
    long validateTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
    long performTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *tx) override;
    virtual void rnPadP0(); virtual void rnPadP1(); virtual void rnPadP2(); virtual void rnPadP3();
};
static_assert(sizeof(RedNaviDisplayPipe) == 792, "IOAccelDisplayPipe is 792 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviDisplayPipe, IOAccelDisplayPipe)
void RedNaviDisplayPipe::rnPadP0() {} void RedNaviDisplayPipe::rnPadP1() {} void RedNaviDisplayPipe::rnPadP2() {} void RedNaviDisplayPipe::rnPadP3() {}
struct RNPipeSlot {
    RedNaviDisplayPipe *pipe;
    IOFramebuffer *fb;
    unsigned int pipeIndex;
};
static RNPipeSlot gPipeSlots[kRNMaxPipes];

static const RNPipeSlot *slotForPipe(const RedNaviDisplayPipe *p) {
    for (uint32_t i = 0; i < kRNMaxPipes; i++) {
        if (gPipeSlots[i].pipe == p) return &gPipeSlots[i];
    }
    return nullptr;
}

bool RedNaviDisplayPipe::init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *machine, IOFramebuffer *fb, unsigned int index) {
    bool ok = IOAccelDisplayPipe::init(accel, machine, fb, index);
    if (ok) {
        int slot = -1;
        for (uint32_t i = 0; i < kRNMaxPipes; i++) {
            if (gPipeSlots[i].pipe == this) { slot = static_cast<int>(i); break; }
            if (slot < 0 && gPipeSlots[i].pipe == nullptr) slot = static_cast<int>(i);
        }
        if (slot >= 0) gPipeSlots[slot] = {this, fb, index};
    }
    rnNote("RedNaviDisplayPipe::init(%p, %p, %p, %u) -> %d", (void *)accel, (void *)machine, (void *)fb, index, ok);
    return ok;
}
static bool provNumber(IOService *prov, const char *key, uint64_t *out) {
    OSNumber *n = prov ? OSDynamicCast(OSNumber, prov->getProperty(key)) : nullptr;
    if (!n) return false;
    *out = n->unsigned64BitValue();
    return true;
}
long RedNaviDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res) {
    uint32_t nores = 0;
    bootArg("rednavi_accel2_pipe_nores", &nores, sizeof(nores));
    const RNPipeSlot *ps = slotForPipe(this);
    IOFramebuffer *fb = (ps && ps->fb) ? ps->fb : (index < gFbCount ? gFbs[index] : gFb);
    rnNote("RedNaviDisplayPipe::initFramebufferResource(%u, %p) fb=%p pipeIdx=%u, %s",
           index, (void *)res, (void *)fb, ps ? ps->pipeIndex : index, nores ? "no resource registered" : "scanout memory");
    if (nores) return 0;
    // The scanout the probe published (physical address, pitch and height of the live mode) is read from this pipe's framebuffer provider.
    IOService *prov = fb ? fb->getProvider() : nullptr;
    uint64_t phys = 0, pitch = 0, height = 0;
    if (!provNumber(prov, "fb-scanout-phys", &phys) || !provNumber(prov, "fb-pitch", &pitch) || !provNumber(prov, "fb-height", &height) || !phys || !pitch || !height) {
        rnNote("initFramebufferResource: no usable scanout (phys %llx, pitch %llu, height %llu): NULL", phys, pitch, height);
        return 0;
    }
    if (rnOrderedInherit()) {
        if (!gSelf || !res || !prov || !rn_display::propBool(prov, "gfx-queue-ready") ||
            !rn_display::propBool(prov, "rednavi-fb-ready") ||
            pitch > UINT32_MAX || height > UINT32_MAX || phys > UINT64_MAX - pitch * height) {
            return 0;
        }
    }
    uint64_t bytes = pitch * height;
    RedNaviScanoutMemory *m = OSTypeAlloc(RedNaviScanoutMemory);
    if (!m) return 0;
    m->init(static_cast<IOGraphicsAccelerator2 *>(gSelf), nullptr, res, bytes, nullptr);
    uint8_t *b = reinterpret_cast<uint8_t *>(m);
    if (!rnOrderedInherit())
        rnNote("scanout memory %p after init: +0x40 %llx, +0xc0 %llx, +0xc8 %llx", (void *)m, *reinterpret_cast<uint64_t *>(b + 0x40), *reinterpret_cast<uint64_t *>(b + 0xc0), *reinterpret_cast<uint64_t *>(b + 0xc8));
    *reinterpret_cast<uint64_t *>(b + 0x40) = bytes;
    *reinterpret_cast<uint64_t *>(b + 0xc8) = phys;
    if (rnOrderedInherit()) gSelf->setProperty("display-resource-bytes", bytes, 64);
    else rnNote("scanout memory: physical %llx, %llu bytes (pitch %llu x height %llu)", phys, bytes, pitch, height);
    gScanout[gScanoutNext] = m; gScanoutNext = (gScanoutNext + 1) % kScanoutRing; if (gScanoutCount < kScanoutRing) gScanoutCount++;
    return reinterpret_cast<long>(m);
}
long RedNaviDisplayPipe::destroyFramebufferResource(unsigned int index, IOAccelResource2 *res) {
    rnNote("RedNaviDisplayPipe::destroyFramebufferResource(%u, %p)", index, (void *)res);
    return IOAccelDisplayPipe::destroyFramebufferResource(index, res);
}

// Transactions. A transaction is what WindowServer composes for one display refresh. The family's own performTransaction answers kIOReturnUnsupported (0xe00002c7), which leaves
// the screen undrawn. This one copies plane 0, layer 0 into the scanout surface, synchronously, so the transaction is complete when it returns. Unverified on hardware: which of the
// surface and the resource WindowServer hands over, and in which format; the log says (first calls, then one in 600).
struct RNPipeMap {
    IOMemoryMap *map;
    uint64_t phys;
    uint64_t bytes;
};
static IOLock *gXferLock;
static RNPipeMap gPipeMaps[kRNMaxPipes];
static uint32_t gXferCount;
static uint32_t gPipeXferCount[kRNMaxPipes];
static uint8_t *scanoutCPU(uint32_t pipeIdx, uint64_t phys, uint64_t bytes) {    // caller holds gXferLock
    if (pipeIdx >= kRNMaxPipes) pipeIdx = 0;
    RNPipeMap &pm = gPipeMaps[pipeIdx];
    if (pm.map && (pm.phys != phys || pm.bytes != bytes)) { pm.map->release(); pm.map = nullptr; }
    if (!pm.map) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, kIODirectionInOut);
        if (!md) return nullptr;
        pm.map = md->map(kIOMapWriteCombineCache);
        md->release();
        pm.phys = phys; pm.bytes = bytes;
    }
    return pm.map ? reinterpret_cast<uint8_t *>(pm.map->getVirtualAddress()) : nullptr;
}
long RedNaviDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2 *) { return 0; }
bool RedNaviDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *) { return true; }
long RedNaviDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    const RNPipeSlot *ps0 = slotForPipe(this);
    const uint32_t pIdxLog = (ps0 && ps0->pipeIndex < kRNMaxPipes) ? ps0->pipeIndex : 0u;
    uint32_t n = ++gXferCount;
    uint32_t pn = ++gPipeXferCount[pIdxLog];
    bool say = pn <= 6 || pn % 600 == 0;
    void *surfP = tx->getPlaneIOSurface(0, 0), *resP = tx->getPlaneResource(0, 0);
    if (say) rnNote("performTransaction[pipe %u] #%u (total #%u): tx %p, plane(0,0) surface %p, resource %p", pIdxLog, pn, n, (void *)tx, surfP, resP);
    if (!rnOrderedInherit() && n <= 3) {   // measurement: where WindowServer puts the planes (the transaction keeps a table of 112-byte plane records at +56)
        rnNote("  tx id %u, dirty bits %x, options %x", tx->getTransactionID(), tx->getTransactionDirtyBits(), tx->getTransactionOptions());
        rnDumpWords("  tx", tx, 0x60);
        const uint8_t *planes = *reinterpret_cast<uint8_t *const *>(reinterpret_cast<const uint8_t *>(tx) + 56);
        if (planes) for (unsigned pl = 0; pl < 3; pl++) for (unsigned l = 0; l < 2; l++)
            rnNote("  plane %u layer %u: surface %p resource %p", pl, l, tx->getPlaneIOSurface(pl, l), tx->getPlaneResource(pl, l));
        if (planes) rnDumpWords("  plane0 record", planes, 112);
    }
    if (!surfP) return 0;                                   // nothing to show on plane 0 (or a resource source, not handled yet)
    IOSurface *surf = static_cast<IOSurface *>(surfP);
    const RNPipeSlot *ps = slotForPipe(this);
    IOFramebuffer *fb = (ps && ps->fb) ? ps->fb : gFb;
    const uint32_t pipeIdx = ps ? ps->pipeIndex : 0u;
    const uint32_t headIdx = fbHeadIndex(fb, pipeIdx);
    IOService *prov = fb ? fb->getProvider() : nullptr;
    if (prov) {
        static const OSSymbol *recSym;
        if (!recSym) recSym = OSSymbol::withCString("rednavi-record-surface");
        if (recSym) prov->callPlatformFunction(recSym, true, reinterpret_cast<void *>(static_cast<uintptr_t>(surf->getSurfaceID())), reinterpret_cast<void *>(static_cast<uintptr_t>(headIdx)), nullptr, nullptr);
    }
    {   // The Metal plug-in renders CoreDisplay's passes on the card and copies each finished frame into the scanout itself (RN_PRESENT_FRAME_DONE): then the surface is not read here.
        static const OSSymbol *framesSym;
        if (!framesSym) framesSym = OSSymbol::withCString("rednavi-gpu-frames");
        uint32_t direct = 0;
        if (prov && framesSym && prov->callPlatformFunction(framesSym, true, &direct, nullptr, nullptr, nullptr) == kIOReturnSuccess && direct) {
            if (say) rnNote("  the plug-in renders the frames on the card: the display flips to the staged one, nothing is copied");
            static const OSSymbol *presentSym;
            if (!presentSym) presentSym = OSSymbol::withCString("rednavi-gpu-present");
            if (presentSym) prov->callPlatformFunction(presentSym, true, reinterpret_cast<void *>(static_cast<uintptr_t>(static_cast<IOSurface *>(surfP)->getSurfaceID())), nullptr, nullptr, nullptr);
            if (rnOrderedInherit() && gSelf) {
                const uint32_t okN = gPresCounters.recordTx(true);
                if (okN == 1 || !(okN & 15)) gSelf->setProperty("display-tx-count", okN, 32);
            }
            return 0;
        }
    }
    uint64_t phys = 0, pitch = 0, height = 0, width = 0;
    if (!provNumber(prov, "fb-scanout-phys", &phys) || !provNumber(prov, "fb-pitch", &pitch) || !provNumber(prov, "fb-height", &height) || !provNumber(prov, "fb-width", &width)) {
        if (rnOrderedInherit() && gSelf) gSelf->setProperty("display-tx-skipped-count", gPresCounters.recordTx(false), 32);
        return 0;
    }
    uint32_t sw = surf->getWidth(), sh = surf->getHeight(), sp = surf->getBytesPerRow(), fmt = surf->getPixelFormat();
    if (say) rnNote("  surface %ux%u pitch %u format %08x; scanout %llux%llu pitch %llu", sw, sh, sp, fmt, width, height, pitch);
    const bool fmtOk = (fmt == 0x42475241u || fmt == 0x6c313072u || fmt == 0x5231306bu || fmt == 0x52474241u);
    if (!fmtOk || sw != width || sh != height || sp < sw * 4 || sp % 4) {
        if (say) rnNote("  surface does not match the scanout (fmt 0x%08x, %ux%u vs %llux%llu): not copied", fmt, sw, sh, width, height);
        if (rnOrderedInherit() && gSelf) gSelf->setProperty("display-tx-skipped-count", gPresCounters.recordTx(false), 32);
        return 0;
    }
    IOMemoryDescriptor *md = surf->getMemoryDescriptor();
    if (!md) {
        if (say) rnNote("  surface has no memory descriptor");
        if (rnOrderedInherit() && gSelf) gSelf->setProperty("display-tx-skipped-count", gPresCounters.recordTx(false), 32);
        return 0;
    }
    if (!gXferLock) return 0;
    uint64_t copyStart = 0, copyEnd = 0;
    if (rnOrderedInherit()) clock_get_uptime(&copyStart);
    IOLockLock(gXferLock);
    uint8_t *dst = scanoutCPU(pipeIdx, phys, pitch * height);
    IOReturn pr = md->prepare();
    IOMemoryMap *src = pr == kIOReturnSuccess ? md->map(kIOMapReadOnly) : nullptr;
    const bool copied = dst && src;
    const char *copyMode = "memcpy";
    if (copied) {
        const uint8_t *sb = reinterpret_cast<const uint8_t *>(src->getVirtualAddress());
        static uint32_t streamOpt = 1, streamRead = 0;
        if (!streamRead) {
            streamRead = 1;
            bootArg("rednavi_accel2_stream", &streamOpt, sizeof(streamOpt));
        }
        bool streamed = false;
        if (fmt == 0x42475241u) {
            size_t row = sp < pitch ? sp : pitch;
            const size_t packed = static_cast<size_t>(sw) * 4u;
            streamed = (streamOpt != 0u) &&
                rn_scanout::copyPackedRows(dst, static_cast<size_t>(pitch), sb, sp, packed < row ? packed : row, static_cast<size_t>(height));
            if (streamed) copyMode = "movnti";
            else for (uint64_t y = 0; y < height; y++) memcpy(dst + y * pitch, sb + y * sp, row);
        } else if (fmt == 0x6c313072u) { // 'l10r' BGR10A2Unorm -> XRGB8888
            copyMode = "scalar-l10r";
            for (uint64_t y = 0; y < height; y++) {
                const uint32_t *srow = reinterpret_cast<const uint32_t *>(sb + y * sp);
                uint32_t *drow = reinterpret_cast<uint32_t *>(dst + y * pitch);
                for (uint64_t x = 0; x < width; x++) {
                    const uint32_t px = srow[x];
                    drow[x] = 0xff000000u | (((px >> 22) & 0xffu) << 16) | (((px >> 12) & 0xffu) << 8) | ((px >> 2) & 0xffu);
                }
            }
        } else if (fmt == 0x5231306bu) { // 'R10k' RGB10A2Unorm -> XRGB8888
            copyMode = "scalar-R10k";
            for (uint64_t y = 0; y < height; y++) {
                const uint32_t *srow = reinterpret_cast<const uint32_t *>(sb + y * sp);
                uint32_t *drow = reinterpret_cast<uint32_t *>(dst + y * pitch);
                for (uint64_t x = 0; x < width; x++) {
                    const uint32_t px = srow[x];
                    drow[x] = 0xff000000u | (((px >> 2) & 0xffu) << 16) | (((px >> 12) & 0xffu) << 8) | ((px >> 22) & 0xffu);
                }
            }
        } else { // 'RGBA' RGBA8Unorm -> XRGB8888
            copyMode = "scalar-RGBA";
            for (uint64_t y = 0; y < height; y++) {
                const uint32_t *srow = reinterpret_cast<const uint32_t *>(sb + y * sp);
                uint32_t *drow = reinterpret_cast<uint32_t *>(dst + y * pitch);
                for (uint64_t x = 0; x < width; x++) {
                    const uint32_t px = srow[x];
                    drow[x] = 0xff000000u | ((px & 0xffu) << 16) | (px & 0x0000ff00u) | ((px >> 16) & 0xffu);
                }
            }
        }
        if (streamed) __asm__ volatile("sfence" ::: "memory");
        else __sync_synchronize();   // the scanout mapping is write-combined: the stores must have left the CPU before the display engine is let at them
        if (say && !rnOrderedInherit()) {   // a sample of the surface that was copied: how many of 4096 spread pixels are not black (alpha ignored), and a few values
            unsigned nz = 0; uint32_t v0 = 0, v1 = 0, v2 = 0;
            for (unsigned i = 0; i < 4096; i++) {
                uint64_t y = (static_cast<uint64_t>(i) * 2654435761u) % height, x = (static_cast<uint64_t>(i) * 40503u) % width;
                uint32_t px = *reinterpret_cast<const uint32_t *>(sb + y * sp + x * 4);
                if (px & 0x00ffffff) nz++;
                if (i == 0) v0 = px; else if (i == 1) v1 = px; else if (i == 2) v2 = px;
            }
            rnNote("  copied; %u of 4096 sampled pixels are not black (first three: %08x %08x %08x)", nz, v0, v1, v2);
        }
    } else if (say) rnNote("  copy skipped: scanout map %p, surface prepare %x, map %p", (void *)dst, pr, (void *)src);
    if (src) src->release();
    if (pr == kIOReturnSuccess) md->complete();
    IOLockUnlock(gXferLock);
    if (rnOrderedInherit() && gSelf) {
        const uint32_t cnt = gPresCounters.recordTx(copied);
        if (copied) {
            clock_get_uptime(&copyEnd);
            uint64_t copyNs = 0;
            absolutetime_to_nanoseconds(copyEnd - copyStart, &copyNs);
            if (cnt == 1 || !(cnt & 15)) {
                gSelf->setProperty("display-tx-count", cnt, 32);
                gSelf->setProperty("display-tx-copy-mode", copyMode);
                gSelf->setProperty("display-tx-last-copy-ns", copyNs, 64);
            }
        } else {
            gSelf->setProperty("display-tx-skipped-count", cnt, 32);
        }
    }
    return 0;
}

// Client type that opens the probe's compute connection through this accelerator; the plug-in's bridge (mesa-bridge/src/ac_apple_iokit.c) uses the same number.
static const UInt32 kRNComputeClientType = 0x524e4301;

class RedNaviAccel2 : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(RedNaviAccel2)
    void *allocByName(const char *hook, const char *cls);
    void *makeTask(const char *hook, unsigned int n);
    template <class T> void *allocStub(const char *hook) {
        if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
        T *o = OSTypeAlloc(T);
        rnNote("%s: %u bytes -> %p", hook, (unsigned)sizeof(T), (void *)o);
        return o;
    }
public:
    void dumpWords(const char *what, const void *p, uint32_t bytes);
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    // The display pipe (docs/M6_ACCELERATOR_STUDY.md, section 3): WindowServer opens client type 4 of the accelerator and the family answers kIOReturnUnsupported when no pipe exists for the framebuffer.
    // Both hooks log and call the family; start() calls createDisplayPipe for the framebuffer when it appears.
    void *newDisplayPipe() override;
    // Logged: what the family answers; boot-arg rednavi_accel2_headless=1 keeps the family's answer, default is false (a head exists, the display is composed by this accelerator).
    bool configIsHeadless() override;
    void *createDisplayPipe(IOFramebuffer *fb, unsigned int index) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;
    // Logged only: which client types the clients ask for (the display pipe's among them) and what the family answers.
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    // The 17 pure virtuals, written out because each one logs its own arguments.
    void *getStampMemory(unsigned int *size) override;
    void *newEventMachine() override;
    void *createUserGPUTask() override;
    void populateAccelConfig(IOAccelConfig *cfg) override;
    bool configureDevice(IOPCIDevice *pci) override;
    bool teardownDevice(IOPCIDevice *pci) override;
    void *createKernelGPUTask() override;
    void *newDisplayMachine() override;
    void *newGLContext() override;
    void *newCLContext() override;
    void *newSurface() override;
    void *new2DContext() override;
    void *newVideoContext() override;
    void *newSysMemory() override;
    void *newVidMemory() override;
    void *newResource() override;
    void *newMemoryMap() override;
    // kxld refuses a subclass whose vtable is shorter than the superclass's; same padding as RedNaviAccel.
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3(); virtual void rnPad4(); virtual void rnPad5(); virtual void rnPad6(); virtual void rnPad7();
};

OSDefineMetaClassAndStructors(RedNaviAccel2, IOGraphicsAccelerator2)

void RedNaviAccel2::rnPad0() {} void RedNaviAccel2::rnPad1() {} void RedNaviAccel2::rnPad2() {} void RedNaviAccel2::rnPad3() {}
void RedNaviAccel2::rnPad4() {} void RedNaviAccel2::rnPad5() {} void RedNaviAccel2::rnPad6() {} void RedNaviAccel2::rnPad7() {}

void RedNaviAccel2::dumpWords(const char *what, const void *p, uint32_t bytes) {
    const uint32_t *w = static_cast<const uint32_t *>(p);
    for (uint32_t i = 0; i < bytes / 4; i += 8) {
        char s[96];
        int len = 0;
        for (uint32_t j = i; j < i + 8 && j < bytes / 4; j++) len += snprintf(s + len, sizeof(s) - (size_t)len, "%s%08x", j > i ? " " : "", w[j]);
        rnNote("%s +0x%x: %s", what, i * 4, s);
    }
}

// An instance of the family's concrete class by name, via its metaclass (no header needed). NULL if the class is not registered or is abstract (an abstract class's
// metaclass alloc() returns NULL). The object is not initialised: the family's caller is expected to do that, which is one of the things this stage finds out.
void *RedNaviAccel2::allocByName(const char *hook, const char *cls) {
    if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
    const OSSymbol *sym = OSSymbol::withCString(cls);
    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    if (sym) sym->release();
    if (!mc) { rnNote("%s: class %s is not registered", hook, cls); return nullptr; }
    OSObject *o = mc->alloc();
    rnNote("%s: %s size %u -> %p%s", hook, cls, mc->getClassSize(), o, o ? "" : " (abstract)");
    return o;
}

// Re-runs the matching of the PCI device once the probe has registered, for the cases in which probe() below refuses because it is too early. Once.
static void rnRematchAfterProbe(IOService *provider) {
    static thread_call_t rematch;
    if (rematch) return;
    provider->retain();
    rematch = thread_call_allocate([](thread_call_param_t p, thread_call_param_t) {
        IOService *pci = static_cast<IOService *>(p);
        OSDictionary *m = IOService::serviceMatching("RedNaviProbe");
        IOService *svc = m ? IOService::waitForMatchingService(m, 900ULL * 1000000000ULL) : nullptr;
        if (m) m->release();
        if (svc) { svc->release(); pci->registerService(); }      // matching runs again on the PCI device, and probe() now accepts
        pci->release();
    }, provider);
    if (rematch) thread_call_enter(rematch);
    else provider->release();
}

IOService *RedNaviAccel2::probe(IOService *provider, SInt32 *score) {
    if (!provider) return nullptr;
    // RedNaviProbe::probe leaves on the PCI device whether the defaults of rn_boot_args.h hold. Not there yet: only explicit boot-args count, and without them this looks again later.
    OSObject *defaults = provider->copyProperty(kRNDefaultsKey);
    gDefaults = rn_display::bootSet(provider);
    OSObject *wait = provider->copyProperty(kRNAccel2DelayKey);
    if (OSNumber *n = OSDynamicCast(OSNumber, wait)) gBoardDelay = gDefaults ? n->unsigned32BitValue() : 0;
    if (wait) wait->release();
    const bool decided = defaults != nullptr;
    if (defaults) defaults->release();
    uint32_t arg = 0;
    if (!bootArg("rednavi_accel2", &arg, sizeof(arg))) {
        if (!decided && !rn_boot_safe()) rnRematchAfterProbe(provider);
        return nullptr;
    }
    if (arg == 0) return nullptr;
    gStage = arg;
    // A card with no display here (rednavi_fb not 1) is attached only after the probe has brought it up and registered. On the RX 7600 (2026-11-22) this kext being attached
    // during the bring-up was enough to break the probe's graphics ring (gfx-test ok 0, MES graphics queue at step 4); the same boot with this kext loaded but its probe
    // refused gave ok 1 and step 7, and the wait in start() did not help. Until the probe is registered this refuses, and a thread call re-runs the matching of the PCI device
    // once it is. A card that drives the display keeps the early attach: WindowServer decides in its first seconds whether Metal can composite. A Navi 33 board (0x7480) is
    // always deferred: it inherits the GOP's pipe, with or without rednavi_fb=1, and its probe runs the graphics ring test (runLadder33) during the boot.
    uint32_t fb = 0;
    bootArg("rednavi_fb", &fb, sizeof(fb));
    IOPCIDevice *pciDev = OSDynamicCast(IOPCIDevice, provider);
    const bool deferNavi33 = pciDev && pciDev->configRead16(kIOPCIConfigDeviceID) == 0x7480;
    if (!fb || deferNavi33) {
        // Only the probe of this PCI device, so that two cards are not paired the wrong way, and only once it is registered.
        IOService *probeSvc = rn_display::findSiblingService(provider, "RedNaviProbe");
        if (probeSvc && !(probeSvc->getState() & kIOServiceRegisteredState)) { probeSvc->release(); probeSvc = nullptr; }
        if (!probeSvc) { rnRematchAfterProbe(provider); return nullptr; }
        uint32_t heads = 1u;
        if (rn_display::propU32(probeSvc, "fb-head-count", &heads) && heads >= 1u) gExpectedHeads = heads > kRNMaxPipes ? kRNMaxPipes : heads;
        else gExpectedHeads = 1u;
        gBringupMode = rn_display::orderedInheritStart(probeSvc, arg) ? rn_display::BringupMode::OrderedInherit : rn_display::BringupMode::Legacy;
        probeSvc->release();
    } else {
        gBringupMode = rn_display::BringupMode::Legacy;
    }
    if (!gLogLock) gLogLock = IOLockAlloc();
    if (!gXferLock) gXferLock = IOLockAlloc();
    if (!gUpLock) gUpLock = IOLockAlloc();
    if (!gUpCall) gUpCall = thread_call_allocate(rnBringUp, nullptr);
    if (!gUpLock || !gUpCall || (rnOrderedInherit() && !gXferLock)) { IOLog("RedNaviAccel2: no lock or thread call for the display bring-up, not starting\n"); return nullptr; }
    if (!gLog) gLog = OSArray::withCapacity(256);
    gProv = provider;
    rnNote("probe on %s, stage %u", provider ? provider->getName() : "?", gStage);
    return IOService::probe(provider, score);
}

// IOAccelDisplayPipeCapabilities and AccelCaps. The reference driver publishes them only after the heads are registered and the transactions can be served; start() used to do it, before
// any pipe existed (bit 5 of rednavi_accel2_exp moves it to the end of the display bring-up).
static bool provNumber(IOService *prov, const char *key, uint64_t *out);
// Whether the card drives a display here: boot-arg rednavi_fb=1 (the kext programs the pipe), or the registered probe published a framebuffer (rednavi-fb-ready, set
// before its registerService; a board that inherits the GOP's pipe does that without the boot-arg).
static bool rnHasDisplay() {
    uint32_t fbArg = 0;
    if (bootArg("rednavi_fb", &fbArg, sizeof(fbArg)) && fbArg == 1) return true;
    IOService *probeSvc = gProv ? rn_display::findSiblingService(gProv, "RedNaviProbe") : nullptr;
    if (!probeSvc) {
        OSDictionary *match = IOService::serviceMatching("RedNaviProbe");
        probeSvc = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
    }
    const bool ready = rn_display::propBool(probeSvc, "rednavi-fb-ready");
    if (probeSvc) probeSvc->release();
    return ready;
}
static bool rnHeadless() { return !rnHasDisplay(); }

static void rnPublishCaps(IOService *a) {
    // A card that drives no display here (no boot-arg rednavi_fb=1: the tester's display is on another GPU) must not say it has a display pipe: WindowServer opens one for every
    // accelerator that does, and there is no framebuffer, scanout or timing behind it on such a card (the first run on a Navi 33 froze when the desktop appeared).
    if (!rnHasDisplay()) { rnNote("no framebuffer (no rednavi_fb=1, no rednavi-fb-ready on the probe): no display pipe capabilities published (headless card)"); return; }
    OSDictionary *caps = OSDictionary::withCapacity(2);
    if (caps) {
        caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
        caps->setObject("TransactionsSupported", kOSBooleanTrue);
        a->setProperty("IOAccelDisplayPipeCapabilities", caps);
        caps->release();
    }
    OSNumber *ac = OSNumber::withNumber(15ULL, 32);
    if (ac) { a->setProperty("AccelCaps", ac); ac->release(); }
    rnNote("published IOAccelDisplayPipeCapabilities and AccelCaps 15");
    // Bit 6: what the reference driver sets at this point (IOGLBundleName) and a size the Intel accelerator publishes and the display code may read (VRAM,totalMB, in MB).
    if (accelExp() & 64) {
        a->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
        uint64_t mb = 0;
        if (!provNumber(gProv, "rednavi-vram-mb", &mb) || !mb) mb = 16384;      // the probe publishes the real size; 16 GB only if it did not
        OSNumber *vm = OSNumber::withNumber(mb, 32);
        if (vm) { a->setProperty("VRAM,totalMB", vm); vm->release(); }
        rnNote("published IOGLBundleName and VRAM,totalMB (rednavi_accel2_exp bit 6)");
    }
}

// The display bring-up, in a thread: not in start() or createDisplayPipe, which hold the family's locks while they run. Each step leaves a mark in NVRAM before it runs, so after a hang
// rednavi-trace-accel names the step that did not return ("bring-up: done" when all of them did).
static void rnBringUp(thread_call_param_t, thread_call_param_t) {
        rnTrace("bring-up: enter");
        rnNote("display bring-up");
        // The family made the display pipe when the framebuffer appeared (createDisplayPipe in the log) but the pipe is inactive ("isFramebufferActive" false) while the framebuffer
        // has not told the display machine it is powered on, and WindowServer's request for the pipe (client type 4) is refused until it is. RedNaviFB stays at power state 0
        // (no MaxPowerState in its IOPowerManagement: it never registers a power driver), so the notification is made here (rednavi_accel2_pipe=0 skips it).
        uint32_t pipe = 1;
        bootArg("rednavi_accel2_pipe", &pipe, sizeof(pipe));
        // No framebuffer, no display pipe: every call below that reads the pipe (isFramebufferActive, getDisplayPipe(0)->...) dereferences null on a card that drives no display. The first
        // Navi 33 run panicked here, IOAccelDisplayPipe::isActive with this = 0 (2026-11-20, CR2 0x298).
        if (!gFb) rnNote("no framebuffer: display bring-up skipped (headless card)");
        // This thread is started from createDisplayPipe, before the family has stored the pipe: wait until it has. It used to be a fixed 1 ms, after which the pipe was read whether it was
        // there or not, and found_framebuffer was called a second time (without the family's lock) if the framebuffer was not counted yet. Normally the wait is one round.
        bool ready = false;
        if (pipe && gFb) {
            uint32_t waited = 0;
            while (!(ready = rnPipeReady()) && waited < 30000) { IOSleep(1); waited++; }
            rnNote("display pipe %s after %u waits of 1 ms", ready ? "in place" : "NOT in place: bring-up of the pipe skipped", waited);
            if (!ready) rnTrace("bring-up: no display pipe after 30 s");
        }
        if (ready) rnTrace("bring-up: graphics control");
        attachGraphicsControl();
        if (ready) {
            RedNaviAccel2 *self = static_cast<RedNaviAccel2 *>(gSelf);
            rnNote("display machine before: framebuffers %u, active(0) %d, deferred(0) %d", gMachine->getFramebufferCount(), gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
            self->dumpWords("machine before", gMachine, 376);
            if (IOAccelDisplayPipe *p0 = gMachine->getDisplayPipe(0)) self->dumpWords("pipe before", p0, 792);
            // The family's own order after a head appears: display_mode_will_change, display_mode_did_change, which enables the accelerator with the family's lock held
            // (RedNaviDisplayMachine::displayModeDidChange), then the power-on. Each of the three takes that lock itself.
            rnFlags("before mode change", self, gMachine);
            rnTrace("bring-up: display_mode_will_change");
            gMachine->display_mode_will_change(0);
            rnFlags("after display_mode_will_change", self, gMachine);
            rnTrace("bring-up: display_mode_did_change");
            gMachine->display_mode_did_change(0);
            rnFlags("after display_mode_did_change", self, gMachine);
            // It also tells the pipe (its framebuffer_did_power_on, which calls didPowerOn), so the pipe is not told a second time from here.
            rnTrace("bring-up: framebuffer_did_power_on");
            gMachine->framebuffer_did_power_on(0);
            rnFlags("after framebuffer_did_power_on", self, gMachine);
            rnNote("framebuffer_did_power_on(0) told to the display machine %p", (void *)gMachine);
            rnNote("display machine after: active(0) %d, deferred(0) %d", gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
            // Experiment (boot-arg rednavi_accel2_wsaa=1): the machine's own WindowServer-active transitions, in the order a framebuffer goes accelerated, the activity read after each.
            uint32_t wsaa = 0;
            bootArg("rednavi_accel2_wsaa", &wsaa, sizeof(wsaa));
            if (wsaa) {
                for (int arg = 1; arg >= 0; arg--) {
                    gMachine->wsaa_will_enter_defer(0, arg);  rnNote("wsaa_will_enter_defer(0,%d): active %d deferred %d", arg, gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
                    gMachine->wsaa_did_enter_defer(0, arg);   rnNote("wsaa_did_enter_defer(0,%d): active %d deferred %d", arg, gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
                    gMachine->wsaa_will_exit_defer(0, arg);   rnNote("wsaa_will_exit_defer(0,%d): active %d deferred %d", arg, gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
                    gMachine->wsaa_did_exit_defer(0, arg);    rnNote("wsaa_did_exit_defer(0,%d): active %d deferred %d", arg, gMachine->isFramebufferActive(0), gMachine->isDeferred(0));
                }
            }
            IOAccelDisplayPipe *p = gMachine->getDisplayPipe(0);
            rnNote("display pipe %p: machine active(0) %d", (void *)p, gMachine->isFramebufferActive(0));
            self->dumpWords("machine after", gMachine, 376);
            self->dumpWords("pipe after", p, 792);
        }
        if (accelExp() & 32) rnPublishCaps(gSelf);
        // Register only after RedNaviGraphicsControl and the active display pipe are both ready so WindowServer/CoreDisplay never race half-armed state.
        bool doReg = false, dropBusy = false;
        if (gUpLock) IOLockLock(gUpLock);
        if (!gRegistered && gSelf) { gRegistered = true; doReg = true; }
        if (gBusyHeld) { gBusyHeld = false; dropBusy = true; }
        if (gUpLock) IOLockUnlock(gUpLock);
        if (doReg) { rnTrace("accel2: registerService (after bring-up)"); gSelf->registerService(); rnNote("registerService called (after bring-up)"); }
        if (dropBusy && gProv) gProv->adjustBusy(-1);
        if (ready || !pipe || !gFb) rnTrace("bring-up: done");
}


// The probe says that a screen came to a head other than 0 (function "rednavi-head-on", the head in p1). The bring-up is head 0's; a pipe the family has not turned on by itself gets the
// same three calls here.
static IOReturn rnHeadOn(uint32_t head) {
    if (!gMachine || !head || head >= gMachine->getFramebufferCount() || !gMachine->getDisplayPipe(head)) {
        rnNote("head %u is on, but has no display pipe (machine %p, %u framebuffers)", head, (void *)gMachine, gMachine ? gMachine->getFramebufferCount() : 0);
        return kIOReturnNotFound;
    }
    const bool was = gMachine->isFramebufferActive(head);
    if (!was) {
        gMachine->display_mode_will_change(head);
        gMachine->display_mode_did_change(head);
        gMachine->framebuffer_did_power_on(head);
    }
    const bool is = gMachine->isFramebufferActive(head);
    rnNote("head %u is on: display pipe active %d, now %d", head, was, is);
    return is ? kIOReturnSuccess : kIOReturnError;
}

// Starts the bring-up once, when the accelerator has started and the framebuffer has a display pipe (or there is no framebuffer to wait for).
static void rnMaybeBringUp() {
    if (!gUpLock) return;
    if (rnOrderedInherit()) {
        // The family already sends mode changes for an inherited fixed pipe.
        bool attachNow = false;
        bool scheduleFallback = false;
        IOLockLock(gUpLock);
        if (gStarted && gOrderedPipeCreated && !gUpDone) {
            if (gOrderedPipesCreated >= gExpectedHeads) {
                gUpDone = true;
                attachNow = true;
            } else if (!gControlFallbackScheduled) {
                gControlFallbackScheduled = true;
                scheduleFallback = true;
            }
        }
        IOLockUnlock(gUpLock);
        if (attachNow) {
            thread_call_t call = thread_call_allocate([](thread_call_param_t, thread_call_param_t token) {
                attachGraphicsControl();
                thread_call_free(static_cast<thread_call_t>(token));
            }, nullptr);
            if (call) thread_call_enter1(call, call);
            else rnNote("ordered inherit graphics control allocation failed");
        } else if (scheduleFallback) {
            rnNote("ordered-inherit: %u/%u display pipes created; waiting up to 1500 ms for secondary head before AGDC attach",
                   gOrderedPipesCreated, gExpectedHeads);
            thread_call_t fbCall = thread_call_allocate([](thread_call_param_t, thread_call_param_t token) {
                bool doAttach = false;
                IOLockLock(gUpLock);
                if (!gUpDone) { gUpDone = true; doAttach = true; }
                IOLockUnlock(gUpLock);
                if (doAttach) {
                    rnNote("ordered-inherit: AGDC fallback timer fired (%u/%u heads)", gFbCount, gExpectedHeads);
                    attachGraphicsControl();
                }
                thread_call_free(static_cast<thread_call_t>(token));
            }, nullptr);
            if (fbCall) {
                uint64_t dl = 0;
                clock_interval_to_deadline(1500, NSEC_PER_MSEC, &dl);
                thread_call_enter1_delayed(fbCall, fbCall, dl);
            }
        }
        return;
    }
    IOLockLock(gUpLock);
    bool go = gStarted && !gUpDone && (gPipeMade || rnHeadless());
    if (go) gUpDone = true;
    IOLockUnlock(gUpLock);
    if (!go) return;
    const uint32_t delay = accel2Delay();
    rnNote("bring-up in %u s", delay);
    if (delay) {
        uint64_t deadline;
        clock_interval_to_deadline(delay, NSEC_PER_SEC, &deadline);
        thread_call_enter_delayed(gUpCall, deadline);
    } else thread_call_enter(gUpCall);
}

// The family's start() builds everything but does not register the service (the node stayed !registered and Metal saw no device), which the Intel subclass presumably does
// after it; stage 3 and up do it here.
bool RedNaviAccel2::start(IOService *provider) {
    // The probe kext brings the card up inside its own start() (PSP, SMU, GC, the queues) and registers its service at the very end. On the RX 7600 (2026-11-21), with this kext
    // installed, the probe's graphics ring was never executed (gfx-test ok 0, its scratch register never written, the MES graphics queue at step 4, so RADV saw no graphics queue);
    // on the same machine without this kext the same boot gave ok 1 and the queue at step 7. The family's start runs on another thread while the probe is still working on the
    // card. Waiting for the probe to finish (kext 0.0.3) did not change it: the next boot with the wait (the log shows it waited) gave ok 0 again, so this kext's start is not the cause.
    // So the wait is off by default: the accelerator starts and registers at once, and WindowServer (which starts a few seconds into the boot and decides once whether Metal can composite)
    // finds it. The compute connection waits for the probe instead (newUserClient). Boot-arg rednavi_accel2_wait=1 brings the old wait back.
    rnTrace("accel2 start: enter");
    uint32_t waitProbe = 0;
    bootArg("rednavi_accel2_wait", &waitProbe, sizeof(waitProbe));
    if (waitProbe) {
        OSDictionary *match = IOService::serviceMatching("RedNaviProbe");
        IOService *probeSvc = match ? IOService::waitForMatchingService(match, 600ULL * 1000000000ULL) : nullptr;   // the 7800 XT bring-up takes minutes; bounded so a missing probe does not block for ever
        if (match) match->release();
        rnNote("waited for the probe: %s", probeSvc ? "registered" : "not found within 600 s");
        if (probeSvc) probeSvc->release();
    }
    // Set before the family starts: the framebuffer family can ask for the display pipe before the service is registered, and the pipe's framebuffer resource is made with this pointer.
    gSelf = this;
    retain();
    rnTrace("accel2 start: family start");
    bool ok = IOGraphicsAccelerator2::start(provider);
    rnTrace("accel2 start: family start returned");
    rnNote("family start -> %s", ok ? "true" : "false");
    if (!ok) { gSelf = nullptr; release(); }
    if (!ok || gStage < 3) return ok;
    // What the Intel accelerator publishes and the family leaves to the subclass (docs/M6_ACCELERATOR_STUDY.md, section 3): WindowServer looks for the display pipe of each
    // framebuffer through these ("Unable to find display pipe for IOFB service" otherwise, and the display has no Metal composite destination). Boot-arg rednavi_accel2_pipe=0 leaves them out.
    uint32_t pipe = 1;
    bootArg("rednavi_accel2_pipe", &pipe, sizeof(pipe));
    if (pipe && !(accelExp() & 32)) rnPublishCaps(this);
    // The display bring-up (registerService and the display machine's notifications) runs as soon as both halves exist: this start() and the framebuffer's display pipe
    // (createDisplayPipe), so the accelerator is registered the moment the card and its display are ready and WindowServer, which decides once whether Metal can composite, finds it.
    // A card with no display here (no rednavi_fb=1) has no framebuffer to wait for. Boot-arg rednavi_accel2_delay=<seconds> still adds a fixed wait (debugging: a panic after the
    // registration then comes when SSH is up).
    setProperty("display-bringup-mode", rn_display::bringupModeName(gBringupMode));
    if (rnOrderedInherit()) {
        // Navi 33 boards that inherit the GOP's pipe: registered before the deferred framebuffer match runs.
        registerService();
        IOLockLock(gUpLock);
        gRegistered = gStarted = true;
        IOLockUnlock(gUpLock);
        rnNote("ordered-inherit accelerator registered before framebuffer match");
        rnMaybeBringUp();
        return true;
    }
    // Registered now, not after the display bring-up: the Metal plug-in and WindowServer need the accelerator to exist from the first seconds of the boot. Nothing it serves needs the
    // display machine until a framebuffer appears, and the compute connection waits for the probe.
    const uint32_t delayArg = accel2Delay();
    // Boot-arg rednavi_accel2_regwait=1: wait for the probe before registering; rednavi_accel2_earlyreg=1 (the default of the cards with
    // the release defaults, RedNavi/rn_boot_args.h): register at once in start(). 0 with a display (rednavi_fb=1): hold the provider busy until rnBringUp() has run and register as soon
    // as AMDRedNaviFB is there.
    uint32_t regWait = 0, earlyReg = 0;
    bootArg("rednavi_accel2_regwait", &regWait, sizeof(regWait));
    bootArg("rednavi_accel2_earlyreg", &earlyReg, sizeof(earlyReg));
    if (!delayArg && regWait) {
        thread_call_t rc = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
            if (OSDictionary *match = IOService::serviceMatching("RedNaviProbe")) {
                IOService *ready = IOService::waitForMatchingService(match, 120ULL * 1000000000ULL);
                match->release();
                rnNote("registration waited for the probe: %s", ready ? "registered" : "not found within 120 s");
                if (ready) ready->release();
            }
            bool doReg = false;
            if (gUpLock) IOLockLock(gUpLock);
            if (!gRegistered && gSelf) { gRegistered = true; doReg = true; }
            if (gUpLock) IOLockUnlock(gUpLock);
            if (doReg) { gSelf->registerService(); rnNote("registerService called (after the probe)"); }
        }, nullptr);
        if (rc) { thread_call_enter(rc); rnNote("registration waits for the probe (rednavi_accel2_regwait=1)"); }
        else {
            if (gUpLock) IOLockLock(gUpLock);
            bool doReg = !gRegistered;
            gRegistered = true;
            if (gUpLock) IOLockUnlock(gUpLock);
            if (doReg) { registerService(); rnNote("registerService called (no thread call)"); }
        }
    } else if (!delayArg && (rnHeadless() || earlyReg)) {
        if (gUpLock) IOLockLock(gUpLock);
        bool doReg = !gRegistered;
        gRegistered = true;
        if (gUpLock) IOLockUnlock(gUpLock);
        if (doReg) { rnTrace("accel2 start: registerService"); registerService(); rnNote("registerService called"); }
    } else if (!delayArg) {
        if (gUpLock) IOLockLock(gUpLock);
        // The provider is not held busy: with the hold the family never called createDisplayPipe (tested on an RX 7600, 2026-12-13), so the bring-up that registers waited for the 90 s fallback.
        if (gUpLock) IOLockUnlock(gUpLock);
        rnTrace("accel2 start: waiting for bring-up");
        rnNote("registration deferred until display bring-up (provider busy held)");
        // The bring-up waits for createDisplayPipe, and the family makes the display pipe only once this service is registered, so waiting for the
        // bring-up alone ended every boot at the 90 s fallback below (seen on the RX 7800 XT, 2026-12-02: "registerService called (90 s bring-up timeout)",
        // then createDisplayPipe and the bring-up within 1 ms). Registered as soon as the framebuffer service is: the same order as that fallback, without
        // the wait. The provider stays busy until the bring-up has run. Not yet run on hardware.
        if (thread_call_t fw = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
            OSDictionary *match = IOService::serviceMatching("AMDRedNaviFB");
            IOService *fb = match ? IOService::waitForMatchingService(match, 85ULL * 1000000000ULL) : nullptr;
            if (match) match->release();
            if (!fb) { rnNote("no AMDRedNaviFB within 85 s: the 90 s fallback registers"); return; }
            fb->release();
            bool doReg = false;
            if (gUpLock) IOLockLock(gUpLock);
            if (!gRegistered && gSelf) { gRegistered = true; doReg = true; }
            if (gUpLock) IOLockUnlock(gUpLock);
            if (doReg) { rnTrace("accel2: registerService (framebuffer registered)"); gSelf->registerService(); rnNote("registerService called (framebuffer registered)"); }
        }, nullptr)) {
            thread_call_enter(fw);
        }
        // Safety fallback: release busy and register if the framebuffer never arrives within 90 s.
        if (thread_call_t wd = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
            bool doReg = false, dropBusy = false;
            if (gUpLock) IOLockLock(gUpLock);
            if (!gRegistered && gSelf) { gRegistered = true; doReg = true; }
            if (gBusyHeld) { gBusyHeld = false; dropBusy = true; }
            if (gUpLock) IOLockUnlock(gUpLock);
            if (doReg) { rnNote("registerService called (90 s bring-up timeout)"); gSelf->registerService(); }
            if (dropBusy && gProv) gProv->adjustBusy(-1);
        }, nullptr)) {
            uint64_t dl;
            clock_interval_to_deadline(90, NSEC_PER_SEC, &dl);
            thread_call_enter_delayed(wd, dl);
        }
    }
    rnNote("started");
    rnTrace("accel2 start: done");      // before the bring-up can start, whose own marks must stay the last ones
    IOLockLock(gUpLock);
    gStarted = true;
    IOLockUnlock(gUpLock);
    rnMaybeBringUp();
    return ok;
}

IOReturn RedNaviAccel2::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) {
    IOReturn r;
    if (type == kRNComputeClientType && handler) {
        // The compute connection of the Metal plug-in and RADV, made by the probe. The probe's own class (IOAccelRedNaviClient) is not one a sandboxed process may open: the system
        // graphics sandbox profile allows iokit-open-user-client for IOAccelerator services (iokit-connection "IOAccelerator"), and this service is one. So the plug-in opens this
        // service with this type and the probe hands back its client. The probe still decides who may have one (administrator, or rednavi_uc_anyone=1).
        // The probe is another client of the same PCI device. Found by walking the device's clients: only calls that the probe kext already links are used here (an unresolved
        // symbol in this kext freezes the boot), so no serviceMatching or copyMatchingService.
        // The accelerator registers before the probe has finished the card, and WindowServer opens this at the start of the boot: wait for the probe (bounded).
        if (OSDictionary *match = IOService::serviceMatching("RedNaviProbe")) {
            IOService *ready = IOService::waitForMatchingService(match, 120ULL * 1000000000ULL);
            match->release();
            if (ready) ready->release();
        }
        IOService *probe = nullptr;
        OSIterator *it = gProv ? gProv->getClientIterator() : nullptr;
        if (it) {
            while (OSObject *o = it->getNextObject()) {
                IOService *c = OSDynamicCast(IOService, o);
                if (c && !strcmp(c->getMetaClass()->getClassName(), "RedNaviProbe")) { probe = c; probe->retain(); break; }
            }
            it->release();
        }
        r = kIOReturnNotReady;
        if (probe) {
            r = probe->newUserClient(owningTask, securityID, 0, handler);
            // The sandbox decides on the client object: iokit-connection "IOAccelerator" matches a user client whose provider is an IOAccelerator, and the probe is not one (the denial was
            // "iokit-open-user-client IOAccelRedNaviClient" even with the connection opened on this service). Attached to this accelerator as well it was still denied (the provider is
            // the first parent), so the client moves here: this accelerator becomes its only provider. The client keeps its own pointer to the probe (gpuOwner), set in its start().
            if (r == kIOReturnSuccess && *handler) {
                (*handler)->attach(this);
                (*handler)->detach(probe);
            }
            probe->release();
        }
        rnNote("compute client for task %p -> 0x%x", (void *)owningTask, (unsigned)r);
        return r;
    }
    if (rnOrderedInherit() && type == 4) {
        if (!handler || !owningTask) return kIOReturnBadArgument;
        *handler = nullptr;
        if (kauth_getuid() != 88) return kIOReturnNotPrivileged;
        OSObject *service = IOUserClient::copyClientEntitlement(owningTask, "com.apple.private.iokit.displayservice");
        OSObject *graphics = IOUserClient::copyClientEntitlement(owningTask, "com.apple.private.gpuwrangler");
        const bool allowed = service == kOSBooleanTrue && graphics == kOSBooleanTrue;
        if (service) service->release();
        if (graphics) graphics->release();
        if (!allowed) return kIOReturnNotPrivileged;
        IOLockLock(gUpLock);
        const bool ready = gOrderedPipeCreated;
        IOLockUnlock(gUpLock);
        r = ready ? IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler)
                  : kIOReturnNotReady;
        if (r == kIOReturnSuccess && !*handler) r = kIOReturnError;
        setProperty("display-pipe-open-result", static_cast<uint32_t>(r), 32);
        rnNote("ordered-inherit display client: pipe created %d, open 0x%x", (int)ready, (unsigned)r);
        return r;
    }
    if (type == 4 && gStage >= 3 && handler) {
        // Client type 4 is the display pipe. The family's newUserClient has no case for it (the dtrace of 2026-11-06: it counts the process's clients and answers kIOReturnUnsupported), so the
        // accelerator's own subclass makes it, as the Intel and AMD ones do: an IOAccelDisplayPipeUserClient2, init, attach, start. WindowServer then selects the pipe with its
        // set_pipe_index method. Since the pipe is active (pipe+0x298 = 1) the family makes the client itself, as the reference driver relies on: this hand-made one is only built with
        // the boot-arg rednavi_accel2_pipe_hand=1 (it was the default while the family refused type 4 for an inactive pipe; WindowServer closed it at once, 2026-11-07).
        uint32_t hand = 0;
        bootArg("rednavi_accel2_pipe_hand", &hand, sizeof(hand));
        r = kIOReturnUnsupported;
        if (!hand) r = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler);
        else if (!gFb || !rnPipeReady() || !gMachine->isFramebufferActive(0)) {
            rnNote("display pipe client refused: pipe not active yet (fb %p, machine %p)", (void *)gFb, (void *)gMachine);
            r = kIOReturnNotReady;
        } else {
            const OSSymbol *sym = OSSymbol::withCString("IOAccelDisplayPipeUserClient2");
            const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
            if (sym) sym->release();
            OSObject *o = mc ? mc->alloc() : nullptr;
            IOAccelDisplayPipeUserClient2 *uc = o ? static_cast<IOAccelDisplayPipeUserClient2 *>(OSDynamicCast(IOUserClient, o)) : nullptr;
            if (uc) {
                bool ok = uc->init(nullptr, owningTask);
                rnNote("display pipe client %p: init -> %d", (void *)uc, ok);
                ok = ok && uc->attach(this);
                rnNote("display pipe client: attach -> %d", ok);
                ok = ok && uc->start(this);
                rnNote("display pipe client: start -> %d", ok);
                rnNote("display pipe client: retain count %d", uc->getRetainCount());
                // The kernel panicked when WindowServer died and the client was stopped: "A kext releasing a(n) IOAccelDisplayPipeUserClient2 has corrupted the registry" (OSObject.cpp:224,
                // IOService::actionStop, 2026-11-07): the family's stop releases the client once more than this hand-over leaves it holding. One extra retain here (a leak of one object per
                // open, the price of an experiment) tells whether that is the difference; rednavi_accel2_pipe_retain=0 leaves it out.
                uint32_t extra = 1;
                bootArg("rednavi_accel2_pipe_retain", &extra, sizeof(extra));
                if (ok && extra) uc->retain();
                if (ok) { *handler = uc; r = kIOReturnSuccess; }
                else { uc->detach(this); uc->release(); r = kIOReturnError; }
            } else if (o) o->release();
        }
    } else
        r = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler);
    static uint32_t seen;
    if (seen < 200) {                                  // the log keeps 256 lines: the first clients are enough
        seen++;
        rnNote("newUserClient(type %u, properties %p) -> 0x%x, client %p (%s)", (unsigned)type, properties, (unsigned)r, handler ? (void *)*handler : nullptr, handler && *handler ? (*handler)->getMetaClass()->getClassName() : "-");
    }
    return r;
}

bool RedNaviAccel2::configIsHeadless() {
    bool fam = IOGraphicsAccelerator2::configIsHeadless();
    uint32_t keep = 0;
    bootArg("rednavi_accel2_headless", &keep, sizeof(keep));
    rnNote("configIsHeadless: family says %d, answering %d", (int)fam, keep ? (int)fam : 0);
    return keep ? fam : false;
}

void *RedNaviAccel2::newDisplayPipe() {
    // Boot-arg rednavi_accel2_legacy_pipe=1 hands the family an IOAccelLegacyDisplayPipe (896 bytes, a family class: the scanout and "accelerator backed" side of the pipe) instead of what the
    // family's own newDisplayPipe makes; the class of what it makes is logged. The measurement of 2026-11-07: the family stores the accelerator at +0x88, the display machine at +0x90
    // and the framebuffer at +0x98 of whichever pipe it is given. The family's own factory is NOT called when the legacy pipe is asked for and the object it makes is never released here:
    // an uninitialised pipe panics in IOAccelDisplayPipe::free (releaseLiveTransaction reads a null member; the first version of this did that, 2026-11-07).
    uint32_t ours = 0;
    bootArg("rednavi_accel2_pipe_class", &ours, sizeof(ours));
    if (ours || rnOrderedInherit()) {
        RedNaviDisplayPipe *rp = OSTypeAlloc(RedNaviDisplayPipe);
        rnNote("newDisplayPipe -> %p (RedNaviDisplayPipe, %u bytes)", (void *)rp, (unsigned)sizeof(RedNaviDisplayPipe));
        return rp;
    }
    uint32_t legacy = 0;
    bootArg("rednavi_accel2_legacy_pipe", &legacy, sizeof(legacy));
    if (legacy) {
        void *p = allocByName("newDisplayPipe", "IOAccelLegacyDisplayPipe");
        OSObject *po = static_cast<OSObject *>(p);
        rnNote("newDisplayPipe -> %p (IOAccelLegacyDisplayPipe by name), class %s", p, po ? po->getMetaClass()->getClassName() : "-");
        return p;
    }
    void *p = IOGraphicsAccelerator2::newDisplayPipe();
    OSObject *po = static_cast<OSObject *>(p);
    rnNote("newDisplayPipe -> %p (family), class %s", p, po ? po->getMetaClass()->getClassName() : "-");
    if (!p) {
        p = allocByName("newDisplayPipe", "IOAccelDisplayPipe");
        rnNote("newDisplayPipe -> %p (IOAccelDisplayPipe by name)", p);
    }
    return p;
}
IOReturn RedNaviAccel2::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("rednavi-head-on")) return rnHeadOn(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)));
    return IOGraphicsAccelerator2::callPlatformFunction(name, wait, p1, p2, p3, p4);
}
void *RedNaviAccel2::createDisplayPipe(IOFramebuffer *fb, unsigned int index) {
    const uint32_t headIdx = fbHeadIndex(fb, index);
    rnNote("createDisplayPipe(%p %s, pipeIdx=%u head=%u)", (void *)fb, fb ? fb->getName() : "-", index, headIdx);
    // Before the family's part, which makes the framebuffer resource from it. It says nothing about the pipe: gPipeMade does, and rnPipeReady() when the machine can be asked.
    const bool isOurs = fb && fb->metaCast("AMDRedNaviFB");
    IOLockLock(gUpLock);
    if (isOurs && headIdx < kRNMaxPipes && gFbs[headIdx] != fb) {
        if (gFbs[headIdx]) gFbs[headIdx]->release();
        fb->retain();
        gFbs[headIdx] = fb;
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < kRNMaxPipes; i++) if (gFbs[i]) cnt = i + 1;
        gFbCount = cnt;
    }
    IOFramebuffer *primary = gFbs[0] ? gFbs[0] : (gFb ? gFb : fb);   // head 0 when it is there
    if (primary && primary != gFb) { primary->retain(); if (gFb) gFb->release(); gFb = primary; }
    IOLockUnlock(gUpLock);
    void *r = IOGraphicsAccelerator2::createDisplayPipe(fb, index);
    rnNote("createDisplayPipe -> %p (pipeIdx=%u head=%u gFbCount=%u/%u)", r, index, headIdx, gFbCount, gExpectedHeads);
    if (rnOrderedInherit()) {
        if (r && isOurs) {
            IOLockLock(gUpLock);
            gOrderedPipeCreated = true;
            uint32_t nonNull = 0;
            for (uint32_t i = 0; i < kRNMaxPipes; i++) if (gFbs[i]) nonNull++;
            if (gOrderedPipesCreated < nonNull) gOrderedPipesCreated = nonNull;
            IOLockUnlock(gUpLock);
            setProperty("display-pipe-created", kOSBooleanTrue);
            setProperty("display-pipe-count", static_cast<uint64_t>(gOrderedPipesCreated), 32);
            rnMaybeBringUp();
        }
        return r;
    }
    if (r && headIdx == 0) {                                 // the bring-up is head 0's
        IOLockLock(gUpLock);
        gPipeMade = true;
        IOLockUnlock(gUpLock);
        rnMaybeBringUp();
    }
    // Measurement: where, in the pipe object (792 bytes for IOAccelDisplayPipe, 896 for the legacy one), the family keeps the framebuffer, the display machine and the accelerator.
    if (r) {
        const uint64_t *w = static_cast<const uint64_t *>(r);
        const uint64_t want[3] = {reinterpret_cast<uint64_t>(fb), reinterpret_cast<uint64_t>(gMachine), reinterpret_cast<uint64_t>(this)};
        static const char *const nm[3] = {"framebuffer", "display machine", "accelerator"};
        for (uint32_t i = 0; i < 112; i++)
            for (int k = 0; k < 3; k++)
                if (want[k] && w[i] == want[k]) rnNote("pipe %p +0x%x holds the %s", r, i * 8, nm[k]);
        rnNote("pipe words +0x70: %llx %llx %llx %llx %llx %llx %llx %llx", w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21]);
        rnNote("pipe words +0xb0: %llx %llx %llx %llx %llx %llx %llx %llx", w[22], w[23], w[24], w[25], w[26], w[27], w[28], w[29]);
    }
    return r;
}

void *RedNaviAccel2::getStampMemory(unsigned int *size) {
    rnNote("getStampMemory(size %p)", size);
    if (gStage < 2) return nullptr;
    IOBufferMemoryDescriptor *d = rnStampDesc();
    // The size told to the family is NOT the length of the buffer: with 0x10000 (the buffer's length) IOAccelDeviceCreateWithAPIProperty read past the end of the mapping,
    // with 0x108 it ran to the end and the device was created (observed 2026-11-04 with the one-process harness, tools/mtl_init_harness.m; 0x108 is also the number
    // Intel's reply of selector 2 has at +8). 0x108 is 64 stamps of 4 bytes plus 8. rednavi_accel2_stampreport=<hex> overrides it.
    uint32_t reported = 0x108;
    bootArg("rednavi_accel2_stampreport", &reported, sizeof(reported));
    if (size) *size = reported;
    rnNote("getStampMemory -> descriptor %p (bytes %p)", (void *)d, rnStampPage());
    return d;
}

void *RedNaviAccel2::newEventMachine() {
    if (gStage < 2) { rnNote("newEventMachine called (stage %u: refused)", gStage); return nullptr; }
    rnTrace("accel2 start: family start, event machine");
    RedNaviEventMachine *m = OSTypeAlloc(RedNaviEventMachine);
    rnNote("newEventMachine: RedNaviEventMachine size %u -> %p", (unsigned)sizeof(RedNaviEventMachine), (void *)m);
    return m;
}
// The task (a GPU address space with the allocators that hand out its addresses). The family does not initialise what these two factories return: an uninitialised task
// panicked in IOAccelSharedUserClient2::sharedStop -> IOAccelTask::prune_orphaned_mappings (a null accelerator pointer, a read at +0xc78 of it, 2026-11-04), and the Intel
// subclass of IOAccelTask overrides neither init nor anything but free, so the factory is where init(accelerator, n, allocators) is called. What the unsigned int means
// is not known (a count or a kind); the allocators are four ranges of 1 TB of GPU virtual address space, none of this is used yet.
void *RedNaviAccel2::makeTask(const char *hook, unsigned int n) {
    if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
    IORangeAllocator *ra[4] = {};
    if (rnOrderedInherit()) {
        const bool ready = rn_accel::makeLowVaReservedRanges(ra, n);
        IOAccelTask *task = ready ? OSTypeAlloc(IOAccelTask) : nullptr;
        const bool ok = task && task->init(this, n, ra);
        for (auto *range : ra) if (range) range->release();
        if (!ok && task) { task->release(); task = nullptr; }
        rnNote("ordered-inherit %s: %u ranges, low VA reserved %d, init %d", hook, n, (int)ready, (int)ok);
        return task;
    }
    IOAccelTask *t = OSTypeAlloc(IOAccelTask);
    if (!t) { rnNote("%s: no memory", hook); return nullptr; }
    for (int i = 0; i < 4; i++) { ra[i] = IORangeAllocator::withRange((1ULL << 40) - 1, 0x1000, 0, 0); if (ra[i] && (accelExp() & 1)) ra[i]->allocateRange(0, 0x100000); }
    // Initialised at every stage: left uninitialised at stage 2 it panicked as soon as any shared client was closed (IOAccelSharedUserClient2::sharedStop ->
    // IOAccelTask::prune_orphaned_mappings, 2026-11-04, 22 s after boot); at stage 3 the same init ran for hours of boots without a panic.
    bool ok = t->init(this, n, ra);
    rnNote("%s: IOAccelTask %p, init(%p, %u, allocators) -> %s", hook, (void *)t, (void *)this, n, ok ? "true" : "false");
    return t;
}
void *RedNaviAccel2::createUserGPUTask() { return makeTask("createUserGPUTask", 1); }
// The unsigned int is the number of allocators the task copies (IOAccelTask::init loops over it; slot i of the allocator table is read by IOAccelTask::allocate with the index in
// the memory map). The kernel task had 0 and panicked in allocate (null allocator, 2026-11-07) as soon as the framebuffer resource was prepared: it gets all four.
void *RedNaviAccel2::createKernelGPUTask() { rnTrace("accel2 start: family start, kernel task"); return makeTask("createKernelGPUTask", 4); }
void *RedNaviAccel2::newDisplayMachine() {
    if (gStage < 2) { rnNote("newDisplayMachine called (stage %u: refused)", gStage); return nullptr; }
    rnTrace("accel2 start: family start, display machine");
    RedNaviDisplayMachine *m = OSTypeAlloc(RedNaviDisplayMachine);
    gMachine = m;
    rnNote("newDisplayMachine: RedNaviDisplayMachine size %u -> %p", (unsigned)sizeof(RedNaviDisplayMachine), (void *)m);
    return m;
}
void *RedNaviAccel2::newGLContext() { return allocStub<RedNaviGLContext2>("newGLContext"); }
void *RedNaviAccel2::newCLContext() { return allocByName("newCLContext", "IOAccelCLContext2"); }
void *RedNaviAccel2::newSurface() { return allocStub<RedNaviSurface>("newSurface"); }
void *RedNaviAccel2::new2DContext() { return allocStub<RedNavi2DContext2>("new2DContext"); }
void *RedNaviAccel2::newVideoContext() { return allocByName("newVideoContext", "IOAccelVideoContext2"); }
void *RedNaviAccel2::newSysMemory() {
    void *p = OSTypeAlloc(RedNaviSysMemory);
    rnNote("newSysMemory: RedNaviSysMemory %p", p);
    return p;
}
void *RedNaviAccel2::newVidMemory() { return allocStub<RedNaviVidMemory>("newVidMemory"); }
void *RedNaviAccel2::newResource() { return allocStub<RedNaviResource2>("newResource"); }
void *RedNaviAccel2::newMemoryMap() { return allocStub<RedNaviMemoryMap>("newMemoryMap"); }

void RedNaviAccel2::populateAccelConfig(IOAccelConfig *cfg) {
    rnNote("populateAccelConfig(%p)", cfg);
    if (gStage < 2) return;
    if (rnOrderedInherit()) {
        const rn_accel::AbiStatus st = rn_accel::configureDisplayClient(
            true, rn_accel::findAbiProfile(version_major, version_minor),
            reinterpret_cast<uint8_t *>(static_cast<IOGraphicsAccelerator2 *>(this)),
            sizeof(IOGraphicsAccelerator2), reinterpret_cast<uint8_t *>(cfg));
        if (cfg && st == rn_accel::AbiStatus::Ok) {
            *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(cfg) + 0x28) = kRNMaxPipes;
        }
        setProperty("display-native-client", st == rn_accel::AbiStatus::Ok ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("display-abi-status", rn_accel::abiStatusName(st));
        rnNote("ordered-inherit native display client: %s (maxPipes=%u)", rn_accel::abiStatusName(st), kRNMaxPipes);
        return;
    }
    // +0x28 is how many framebuffers the family takes (found_framebuffer); it comes filled with 1.
    uint32_t dual = 0;
    if (cfg && bootArg("rednavi_dual_fb", &dual, sizeof(dual)) && dual == 1) {
        reinterpret_cast<uint32_t *>(cfg)[0x28 / 4] = kRNMaxPipes;
        rnNote("IOAccelConfig: room for %u framebuffers", kRNMaxPipes);
    }
    // The structure's size is unknown; 64 bytes is a read that stays inside any plausible one, to see whether the family pre-fills it.
    if (cfg) dumpWords("IOAccelConfig", cfg, 64);
    // Bit 4 of rednavi_accel2_exp: the fields the reference driver writes (read from its code, unverified here): AccelCaps, limits, texture size, feature masks. +0x00 (a class name
    // pointer) and +0x08 (flags) are left as the family filled them. Only when the whole 0x70 bytes lie in one page (the structure's size is the reference's).
    if (cfg && (accelExp() & 16)) {
        uint8_t *c = reinterpret_cast<uint8_t *>(cfg);
        *reinterpret_cast<uint32_t *>(c + 0x0c) = 15;
        *reinterpret_cast<uint32_t *>(c + 0x18) = 8;
        *reinterpret_cast<uint32_t *>(c + 0x28) = kRNMaxPipes;
        *reinterpret_cast<uint32_t *>(c + 0x30) = 0x40004000;
        *reinterpret_cast<uint32_t *>(c + 0x34) = 0x8000;
        *reinterpret_cast<uint32_t *>(c + 0x38) = 0x8000;
        c[0x44] = 0; c[0x46] = 1; c[0x47] = 1;
        *reinterpret_cast<uint64_t *>(c + 0x48) = 0x0000001F0000000FULL;
        *reinterpret_cast<uint64_t *>(c + 0x50) = 0x7FFFFFFF0000001FULL;
        *reinterpret_cast<uint64_t *>(c + 0x58) = 0x0000000C00000000ULL;
        *reinterpret_cast<uint32_t *>(c + 0x64) = 0x4B;
        rnNote("IOAccelConfig filled as the reference driver does (rednavi_accel2_exp bit 4)");
    }
    // Experiment knob: boot-arg rednavi_accel2_cfg=<offset>=<value>,<offset>=<value>... (hexadecimal, 32-bit values, offsets multiple of 4 below 0x40, the part that was read).
    char spec[128];
    if (cfg && bootArg("rednavi_accel2_cfg", spec, sizeof(spec))) {
        uint32_t *w = reinterpret_cast<uint32_t *>(cfg);
        for (const char *p = spec; *p;) {
            uint64_t off = 0, val = 0;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) off = off * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            if (*p == '=') p++;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) val = val * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            if (*p == ',') p++;
            if (off < 0x40 && !(off & 3)) { w[off / 4] = static_cast<uint32_t>(val); rnNote("IOAccelConfig +0x%x = 0x%x (rednavi_accel2_cfg)", (unsigned)off, (unsigned)val); }
            else rnNote("IOAccelConfig: offset 0x%x refused", (unsigned)off);
            if (!*p) break;
        }
        dumpWords("IOAccelConfig after", cfg, 64);
    }
}

bool RedNaviAccel2::configureDevice(IOPCIDevice *pci) {
    rnNote("configureDevice(%s)", pci ? pci->getName() : "?");
    return gStage >= 2;
}

bool RedNaviAccel2::teardownDevice(IOPCIDevice *pci) {
    rnNote("teardownDevice(%s)", pci ? pci->getName() : "?");
    return gStage >= 2;
}
