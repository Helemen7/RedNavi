// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// RedNaviAudio: the HD Audio function of the card (PCI function 1). It plays one ring buffer in a loop, two channels at 48 kHz, to the pin of display
// endpoint 0. The sound comes from a CoreAudio plug-in, which maps the ring. macOS has no driver for this function: AppleGFXHDA knows older cards.
// IOAudioFamily cannot be used, because it is not in the boot kernel collection OpenCore injects into.
//
// Nothing is touched before the first client starts playing. The sequences are those of Linux (sound/hda/hdac_controller.c, hdac_stream.c, and
// sound/pci/hda/patch_hdmi.c with its AMD parts; AZX_DCAPS_PRESET_ATI_HDMI_NS: no snooping, position from LPIB). No interrupts are used.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "rn_audio.h"

class RedNaviAudio : public IOService {
    OSDeclareDefaultStructors(RedNaviAudio)

    struct Dma { IOBufferMemoryDescriptor *md; IODMACommand *cmd; uint64_t bus; uint8_t *mem; };
    IOPCIDevice *pci {nullptr};
    IOMemoryMap *map {nullptr};
    volatile uint8_t *bar {nullptr};
    IOLock *lock {nullptr};
    Dma work {}, ring {};               // work: CORB at 0, BDL at 0x400, RIRB at 0x800
    uint32_t rirbRead {0}, codec {0}, stream {0}, converter {0}, pin {0};
    bool ready {false}, playing {false};
    IOUserClient *owner {nullptr};
    static constexpr uint32_t kBdl = 0x400, kRirb = 0x800;

    uint8_t r8(uint32_t o) { return bar[o]; }
    uint16_t r16(uint32_t o) { return *reinterpret_cast<volatile uint16_t *>(bar + o); }
    uint32_t r32(uint32_t o) { return *reinterpret_cast<volatile uint32_t *>(bar + o); }
    void w8(uint32_t o, uint8_t v) { bar[o] = v; }
    void w16(uint32_t o, uint16_t v) { *reinterpret_cast<volatile uint16_t *>(bar + o) = v; }
    void w32(uint32_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(bar + o) = v; }
    // Half a millisecond without letting go of the processor, because most answers are faster, then asleep.
    template <typename F> bool wait(F done, unsigned ms) {
        for (unsigned i = 0; i < 5; i++) { if (done()) return true; IODelay(100); }
        for (unsigned i = 0; i < ms; i++) { if (done()) return true; IOSleep(1); }
        return done();
    }
    uint32_t sd() const { return 0x80 + stream * 0x20; }

    bool alloc(Dma &d, uint32_t size);
    void release(Dma &d);
    bool verb(uint32_t v, uint32_t *answer);
    uint32_t ask(uint32_t node, uint32_t v) { uint32_t a = 0; verb((node << 20) | v, &a); return a; }
    bool bringUp();
    void streamStop();
    void note(const char *text) { setProperty("audio-state", text); IOLog("RedNavi: audio: %s\n", text); }

public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn play(IOUserClient *who, uint32_t bits);
    void halt(IOUserClient *who);
    IOReturn method(IOUserClient *who, uint32_t selector, bool admin, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout);
    IOMemoryDescriptor *ringMemory();
};
OSDefineMetaClassAndStructors(RedNaviAudio, IOService)

class RedNaviAudioClient : public IOUserClient {
    OSDeclareDefaultStructors(RedNaviAudioClient)
    RedNaviAudio *audio {nullptr};
    bool admin {false};

public:
    bool initWithTask(task_t task, void *token, UInt32 type) APPLE_KEXT_OVERRIDE {
        if (!IOUserClient::initWithTask(task, token, type)) return false;
        admin = clientHasPrivilege(token, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        audio = OSDynamicCast(RedNaviAudio, provider);
        return audio && IOUserClient::start(provider);
    }
    IOReturn clientClose() APPLE_KEXT_OVERRIDE {
        if (audio) audio->halt(this);
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (audio) audio->halt(this);
        IOUserClient::stop(provider);
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE {
        IOMemoryDescriptor *const m = audio && type == 0 ? audio->ringMemory() : nullptr;
        if (!m) return kIOReturnNoMemory;
        *options = kIOMapInhibitCache;
        *memory = m;                                     // retained by ringMemory, released by the caller
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE {
        if (!audio || selector >= kRNAudioMethods) return kIOReturnUnsupported;
        if (a->structureInputSize || a->structureOutputSize) return kIOReturnBadArgument;
        return audio->method(this, selector, admin, a->scalarInput, a->scalarInputCount, a->scalarOutput, a->scalarOutputCount);
    }
};
OSDefineMetaClassAndStructors(RedNaviAudioClient, IOUserClient)

bool RedNaviAudio::start(IOService *provider) {
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !IOService::start(provider)) return false;
    lock = IOLockAlloc();
    if (!lock) return false;
    setProperty("IOUserClientClass", "RedNaviAudioClient");
    note("not used yet");
    registerService();
    return true;
}

void RedNaviAudio::stop(IOService *provider) {
    if (lock) { IOLockLock(lock); streamStop(); IOLockUnlock(lock); }
    if (bar && ready) { w8(0x4c, 0); w8(0x5c, 0); w32(0x08, 0); }
    ready = false;
    release(ring);
    release(work);
    bar = nullptr;
    if (map) { map->release(); map = nullptr; }
    if (lock) { IOLockFree(lock); lock = nullptr; }
    IOService::stop(provider);
}

// Physically contiguous and not cached: the function does not snoop.
bool RedNaviAudio::alloc(Dma &d, uint32_t size) {
    if (d.bus) return true;
    d.md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapInhibitCache, size, 0xfffff000ull);
    if (!d.md) return false;
    d.md->prepare();
    d.mem = static_cast<uint8_t *>(d.md->getBytesNoCopy());
    memset(d.mem, 0, size);
    d.cmd = IODMACommand::withSpecification(kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 1, nullptr, 0);
    if (d.cmd && d.cmd->setMemoryDescriptor(d.md) == kIOReturnSuccess) {
        IODMACommand::Segment64 seg = {};
        UInt64 off = 0;
        UInt32 n = 1;
        if (d.cmd->genIOVMSegments(&off, &seg, &n) == kIOReturnSuccess && n == 1 && seg.fLength >= size && !(seg.fIOVMAddr & 127)) d.bus = seg.fIOVMAddr;
    }
    if (!d.bus) release(d);
    return d.bus != 0;
}

void RedNaviAudio::release(Dma &d) {
    if (d.cmd) { d.cmd->clearMemoryDescriptor(); d.cmd->release(); }
    if (d.md) { d.md->complete(); d.md->release(); }
    d = {};
}

// One command to the codec through CORB and RIRB. lock held.
bool RedNaviAudio::verb(uint32_t v, uint32_t *answer) {
    volatile uint32_t *const corb = reinterpret_cast<volatile uint32_t *>(work.mem), *const rirb = reinterpret_cast<volatile uint32_t *>(work.mem + kRirb);
    const uint32_t wp = (r16(0x48) + 1u) & 0xffu;
    corb[wp] = (codec << 28) | (v & 0x0fffffffu);
    OSSynchronizeIO();
    w16(0x48, static_cast<uint16_t>(wp));
    for (unsigned i = 0; i < 70; i++) {                                      // 1 ms on the processor, then about 50 ms asleep
        while (rirbRead != (r16(0x58) & 0xffu)) {
            rirbRead = (rirbRead + 1) & 0xffu;
            const uint32_t value = rirb[rirbRead * 2], extra = rirb[rirbRead * 2 + 1];
            if (extra & 0x10u) continue;                                     // unsolicited
            if (answer) *answer = value;
            return true;
        }
        if (i < 20) IODelay(50); else IOSleep(1);
    }
    return false;
}

// Controller out of reset, command rings, the codec's first converter and pin (azx_init_chip). lock held.
bool RedNaviAudio::bringUp() {
    if (ready) return true;
    uint8_t cap = 0;
    if (pci->findPCICapability(kIOPCIPowerManagementCapability, &cap) && cap) {
        const uint16_t pm = pci->configRead16(cap + 4);
        if (pm & 3u) { pci->configWrite16(cap + 4, static_cast<uint16_t>(pm & ~3u)); IOSleep(20); }
    }
    pci->setMemoryEnable(true);
    pci->setBusMasterEnable(true);
    if (!map) map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!map || map->getLength() < 0x200) { note("no registers"); return false; }
    bar = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    if (r32(0) == 0xffffffffu) { note("the function does not answer"); return false; }
    if (!alloc(work, 4096) || !alloc(ring, kRNAudioRing)) { note("no memory"); return false; }

    w32(0x08, r32(0x08) & ~1u);                                              // GCTL: reset
    wait([&] { return !(r32(0x08) & 1u); }, 100);
    IOSleep(1);
    w32(0x08, r32(0x08) | 1u);
    if (!wait([&] { return (r32(0x08) & 1u) != 0; }, 100)) { note("the controller stays in reset"); return false; }
    IOSleep(2);
    w32(0x20, 0);                                                            // INTCTL
    const uint16_t codecs = r16(0x0e);                                       // STATESTS
    codec = 0;
    while (codec < 15 && !(codecs & (1u << codec))) codec++;
    if (!(codecs & 0x7fffu)) { note("no codec"); return false; }
    stream = (r16(0) >> 8) & 15u;                                            // the first output stream comes after the input streams

    w8(0x4c, 0);
    w8(0x5c, 0);
    w32(0x70, 0);                                                            // DPLBASE: no position buffer
    w32(0x74, 0);
    w32(0x40, static_cast<uint32_t>(work.bus));
    w32(0x44, static_cast<uint32_t>(work.bus >> 32));
    w8(0x4e, 2);
    w16(0x48, 0);
    w16(0x4a, 0x8000);
    wait([&] { return (r16(0x4a) & 0x8000u) != 0; }, 2);
    w16(0x4a, 0);
    wait([&] { return !(r16(0x4a) & 0x8000u); }, 2);
    w32(0x50, static_cast<uint32_t>(work.bus + kRirb));
    w32(0x54, static_cast<uint32_t>((work.bus + kRirb) >> 32));
    w8(0x5e, 2);
    w16(0x58, 0x8000);
    w16(0x5a, 1);
    rirbRead = 0;
    w8(0x4c, 2);
    w8(0x5c, 2);
    IOSleep(1);

    uint32_t vendor = 0;
    if (!verb(0xf0000, &vendor)) { note("the codec does not answer"); return false; }
    const uint32_t groups = ask(0, 0xf0004), group = (groups >> 16) & 0xffu;
    ask(group, 0x70500);                                                     // power D0
    IOSleep(10);
    const uint32_t nodes = ask(group, 0xf0004), first = (nodes >> 16) & 0xffu, count = nodes & 0xffu;
    converter = pin = 0;
    for (uint32_t n = first; n < first + count; n++) {
        const uint32_t type = (ask(n, 0xf0009) >> 20) & 15u;
        if (type == 0 && !converter) converter = n;
        if (type == 4 && !pin) pin = n;
    }
    char text[160];
    snprintf(text, sizeof(text), "codec %u %08x rev %08x, group %u, %u nodes from %u, converter %u, pin %u, streams %04x", codec, vendor, ask(0, 0xf0002), group, count, first, converter, pin, r16(0));
    note(text);
    if (!converter || !pin) return false;
    ready = true;
    return true;
}

void RedNaviAudio::streamStop() {
    if (!playing || !bar) return;
    w8(sd(), static_cast<uint8_t>(r8(sd()) & ~2u));
    wait([&] { return !(r8(sd()) & 2u); }, 5);
    ask(converter, 0x70600);
    playing = false;
    owner = nullptr;
}

IOReturn RedNaviAudio::play(IOUserClient *who, uint32_t bits) {
    if (bits != 16 && bits != 24) return kIOReturnBadArgument;
    if (playing) return owner == who ? kIOReturnSuccess : kIOReturnBusy;
    if (!rn_audio_display_sink(pci).channels) { note("no monitor on DisplayPort that takes sound"); return kIOReturnNoDevice; }
    if (!rn_audio_display(pci, true)) { note("the display side is not up"); return kIOReturnNotReady; }     // first: the codec is a part of the display block
    if (!bringUp()) return kIOReturnIOError;
    const uint32_t s = sd();
    const uint16_t format = rn_audio::streamFormat(bits);
    memset(ring.mem, 0, kRNAudioRing);
    // snd_hdac_stream_reset, snd_hdac_stream_setup
    w8(s, static_cast<uint8_t>(r8(s) & ~2u));
    w8(s, static_cast<uint8_t>(r8(s) | 1u));
    wait([&] { return (r8(s) & 1u) != 0; }, 5);
    w8(s, static_cast<uint8_t>(r8(s) & ~1u));
    if (!wait([&] { return !(r8(s) & 1u); }, 5)) { note("the stream stays in reset"); return kIOReturnIOError; }
    volatile uint32_t *const bdl = reinterpret_cast<volatile uint32_t *>(work.mem + kBdl);
    for (uint32_t i = 0; i < 2; i++) {
        const uint64_t at = ring.bus + i * (kRNAudioRing / 2);
        bdl[i * 4] = static_cast<uint32_t>(at);
        bdl[i * 4 + 1] = static_cast<uint32_t>(at >> 32);
        bdl[i * 4 + 2] = kRNAudioRing / 2;
        bdl[i * 4 + 3] = 0;
    }
    OSSynchronizeIO();
    w32(s, (r32(s) & 0x000fff00u & ~(1u << 18)) | (1u << 20) | (1u << 18));  // stream tag 1, traffic priority (no snooping)
    w32(s + 0x08, kRNAudioRing);
    w16(s + 0x12, format);
    w16(s + 0x0c, 1);
    w32(s + 0x18, static_cast<uint32_t>(work.bus + kBdl));
    w32(s + 0x1c, static_cast<uint32_t>((work.bus + kBdl) >> 32));
    wait([&] { return r16(s + 0x10) != 0; }, 1);
    // The codec (hdmi_setup_stream and the ATI verbs): stereo in the first slots, the others off.
    ask(converter, 0x70500);
    ask(pin, 0x70500);
    if (ask(pin, 0xf0009) & 4u) ask(pin, 0x3b000);                           // an output amplifier: not muted
    ask(pin, 0x77200);                                                       // no down mix information
    ask(pin, 0x78900);                                                       // channels in pairs
    ask(pin, 0x77100);                                                       // channel allocation 0: front left and right
    ask(pin, 0x77701);
    ask(pin, 0x77800);
    ask(pin, 0x77900);
    ask(pin, 0x77a00);
    ask(converter, 0x77000 | 180);                                           // ramp
    ask(converter, 0x70d01);                                                 // digital converter on
    ask(converter, 0x70610);                                                 // stream 1, channel 0
    ask(converter, 0x20000 | format);
    ask(pin, 0x70740);                                                       // output on
    w8(s + 3, 0x1c);
    w8(s, static_cast<uint8_t>(r8(s) | 2u));
    playing = true;
    owner = who;
    IOSleep(3);
    char text[200];
    snprintf(text, sizeof(text), "playing %u bits: control %08x, position %u, fifo %u, converter %u stream %02x format %04x, pin %u control %02x", bits, r32(s), r32(s + 4), r16(s + 0x10),
             converter, ask(converter, 0xf0600), ask(converter, 0xa0000), pin, ask(pin, 0xf0700));
    note(text);
    return kIOReturnSuccess;
}

void RedNaviAudio::halt(IOUserClient *who) {
    if (!lock) return;
    IOLockLock(lock);
    if (playing && owner == who) { streamStop(); note("stopped"); }
    IOLockUnlock(lock);
}

IOMemoryDescriptor *RedNaviAudio::ringMemory() {
    if (!lock) return nullptr;
    IOLockLock(lock);
    if (alloc(ring, kRNAudioRing)) ring.md->retain();
    IOMemoryDescriptor *const m = ring.md;
    IOLockUnlock(lock);
    return m;
}

IOReturn RedNaviAudio::method(IOUserClient *who, uint32_t selector, bool admin, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout) {
    static const struct { uint8_t in, out; } shape[kRNAudioMethods] = {{0, 6}, {1, 0}, {0, 0}, {0, 4}, {1, 1}, {2, 1}, {1, 1}, {2, 0}};
    if (nin != shape[selector].in || nout != shape[selector].out) return kIOReturnBadArgument;
    if (selector >= kRNAudioVerb && !admin) return kIOReturnNotPrivileged;
    if (selector == kRNAudioStop) { halt(who); return kIOReturnSuccess; }
    if (selector == kRNAudioInfo) {
        const rn_audio::Sink s = rn_audio_display_sink(pci);
        const uint64_t v[] = {kRNAudioVersion, kRNAudioRing, kRNAudioRate, rn_audio::frameBytes(24), static_cast<uint64_t>(s.channels | (s.rates << 8) | (s.sizes << 16)), playing};
        for (uint32_t i = 0; i < 6; i++) out[i] = v[i];
        return kIOReturnSuccess;
    }
    if (selector == kRNAudioDisplay) {
        uint32_t v = 0;
        const bool ok = rn_audio_display_register(pci, static_cast<uint32_t>(in[0]), &v, false);
        out[0] = v;
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    if (selector == kRNAudioDisplaySet) {
        uint32_t v = static_cast<uint32_t>(in[1]);
        return rn_audio_display_register(pci, static_cast<uint32_t>(in[0]), &v, true) ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn rc = kIOReturnSuccess;
    IOLockLock(lock);
    if (selector == kRNAudioStart) rc = play(who, static_cast<uint32_t>(in[0]));
    else if (selector == kRNAudioPosition) {
        out[0] = playing ? r32(sd() + 4) % kRNAudioRing : 0;
        uint64_t now = 0;
        clock_get_uptime(&now);                                              // the clock of mach_absolute_time
        out[1] = now;
        out[2] = playing;
        out[3] = rn_audio_display_live(pci);
    } else if (!ready) rc = kIOReturnNotReady;
    else if (selector == kRNAudioVerb) {
        uint32_t v = 0;
        rc = verb(static_cast<uint32_t>(in[0]), &v) ? kIOReturnSuccess : kIOReturnTimeout;
        out[0] = v;
    } else {
        const uint64_t o = in[0], n = in[1];
        if ((n != 1 && n != 2 && n != 4) || o + n > 0x200 || o % n) rc = kIOReturnBadArgument;
        else out[0] = n == 1 ? r8(static_cast<uint32_t>(o)) : n == 2 ? r16(static_cast<uint32_t>(o)) : r32(static_cast<uint32_t>(o));
    }
    IOLockUnlock(lock);
    return rc;
}
