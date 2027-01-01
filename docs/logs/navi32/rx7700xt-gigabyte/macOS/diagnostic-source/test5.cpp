// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec

#include <IOKit/IOLib.h>
#include "asic.h"
#include <libkern/c++/OSData.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
class RedNaviProbe : public IOService {
    OSDeclareDefaultStructors(RedNaviProbe)
    const char *check(IOPCIDevice *dev, IOMemoryMap *map);
    void surveyPCI(IOPCIDevice *dev);
    void surveyROM(IOPCIDevice *dev);
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(RedNaviProbe, IOService)

// PCI configuration only. No requester writes. Port checks mirror upstream 1b095b4.
static bool pcieCap(IOPCIDevice *d, UInt8 *cap) {
    *cap = 0;
    return d->findPCICapability(kIOPCIPCIExpressCapability, cap) &&
        *cap >= 0x40 && *cap <= 0xd4 && (d->configRead16(*cap+2)&15)>=2;
}
void RedNaviProbe::surveyPCI(IOPCIDevice *dev) {
    bool route = false;
    const char *why = "ROOT_NOT_FOUND";
    UInt8 cap = 0;
    if (!pcieCap(dev, &cap)) { setProperty("atomic-route", "ENDPOINT_CAP_MISSING"); return; }
    const UInt16 ctl = dev->configRead16(cap+0x28);
    setProperty("atomic-requester", (ctl & (1u<<6)) ? "enabled" : "disabled");
    IORegistryEntry *e = dev;
    for (unsigned depth=0; depth<8; ++depth) {
        IOPCIDevice *br = nullptr;
        IORegistryEntry *up = e->getParentEntry(gIOServicePlane);
        for (unsigned i=0; up && i<32; ++i) {
            br = OSDynamicCast(IOPCIDevice, up);
            if (br) break;
            up = up->getParentEntry(gIOServicePlane);
        }
        if (!br || br == e) break;
        e = br;
        UInt8 bc=0;
        if (!pcieCap(br,&bc)) { why="BRIDGE_CAP_MISSING"; break; }
        const UInt32 type=(br->configRead16(bc+2)>>4)&15;
        const UInt32 cap2=br->configRead32(bc+0x24);
        const UInt16 ctl2=br->configRead16(bc+0x28);
        char key[32], value[128];
        snprintf(key,sizeof(key),"atomic-port-%u",depth);
        snprintf(value,sizeof(value),"%02x:%02x.%x type=%u cap2=0x%x ctl2=0x%x",
            unsigned(br->getBusNumber()),unsigned(br->getDeviceNumber()),unsigned(br->getFunctionNumber()),
            unsigned(type),unsigned(cap2),unsigned(ctl2));
        setProperty(key,value);
        if (cap2==0xffffffffu || ctl2==0xffffu) { why="INVALID_CONFIG"; break; }
        if (type==5 || type==6) {
            if (!(cap2 & (1u<<6))) { why="SWITCH_NO_ROUTING"; break; }
            if (type==5 && (ctl2 & (1u<<7))) { why="UPSTREAM_EGRESS_BLOCKED"; break; }
        } else if (type==4) {
            route=(cap2 & (3u<<7))==(3u<<7);
            why=route?"CAPABILITIES_OK":"ROOT_NO_32_64_COMPLETION";
            break;
        } else { why="UNEXPECTED_PORT_TYPE"; break; }
    }
    setProperty("atomic-route",why);
    setProperty("atomic-transaction-test","NOT_RUN");
}
// Do not enable the expansion ROM BAR. Inspect an already published shadow only.
void RedNaviProbe::surveyROM(IOPCIDevice *dev) {
    OSData *rom=OSDynamicCast(OSData,dev->getProperty("ATY,bin_image"));
    if (!rom) { setProperty("rom-status","SKIP_NO_SHADOW_DECODE_UNCHANGED"); return; }
    const UInt32 n=rom->getLength();
    const unsigned char *b=static_cast<const unsigned char *>(rom->getBytesNoCopy());
    setProperty("rom-shadow-length",(UInt64)n,32);
    if (!b || n<0x1a || b[0]!=0x55 || b[1]!=0xaa) {
        setProperty("rom-status","SHADOW_HEADER_INVALID"); return;
    }
    const UInt32 pcir=UInt32(b[0x18])|(UInt32(b[0x19])<<8);
    if (pcir>n-8 || b[pcir]!='P' || b[pcir+1]!='C' || b[pcir+2]!='I' || b[pcir+3]!='R') {
        setProperty("rom-status","SHADOW_PCIR_INVALID"); return;
    }
    const UInt32 vendor=UInt32(b[pcir+4])|(UInt32(b[pcir+5])<<8);
    const UInt32 device=UInt32(b[pcir+6])|(UInt32(b[pcir+7])<<8);
    setProperty("rom-shadow-vendor",(UInt64)vendor,32);
    setProperty("rom-shadow-device",(UInt64)device,32);
    setProperty("rom-status",vendor==0x1002 && device==0x747e ? "SHADOW_PCIR_MATCH" : "SHADOW_PCI_ID_MISMATCH");
}

const char *RedNaviProbe::check(IOPCIDevice *dev, IOMemoryMap *map) {
    constexpr UInt32 mem = 0xde3u * 4, msg = 0x16061u * 4;
    setProperty("bar5-length", (UInt64)map->getLength(), 64);
    if (!map->getVirtualAddress() || map->getLength() < msg + 4)
        return "BAR5_INVALID";
    const volatile UInt32 *regs =
        reinterpret_cast<const volatile UInt32 *>(map->getVirtualAddress());
    const UInt32 mb = regs[mem / 4];
    setProperty("vram-raw-mb", (UInt64)mb, 32);
    if (mb != 0x2ff0) return "VRAM_CHANGED";
    const UInt64 base = ((UInt64)mb << 20) - 65536;
    setProperty("discovery-offset", base, 64);
    IODeviceMemory *bar = dev->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    const UInt64 len = bar ? bar->getLength() : 0;
    setProperty("bar0-length", len, 64);
    setProperty("bar0-covers-range", len >= base + 10240 ? "yes" : "no");
    // One sample only. Do not poll or map BAR0.
    const UInt32 status = regs[msg / 4];
    setProperty("c2pmsg33-raw", (UInt64)status, 32);
    if (status == 0xffffffffu) return "IFWI_INVALID";
    if (!(status & 0x80000000u)) return "IFWI_NOT_READY";
    if (base != 0x2feff0000ULL) return "OFFSET_UNEXPECTED";
    // RedNavi 1b095b4 kern_probe.cpp vramRead, binary header and decoder.
    volatile UInt32 *mm = reinterpret_cast<volatile UInt32 *>(map->getVirtualAddress());
    auto word = [&](UInt32 off) -> UInt32 {
        const UInt64 pos = base + off;
        mm[0] = static_cast<UInt32>(pos) | 0x80000000u;
        mm[6] = static_cast<UInt32>(pos >> 31);
        return mm[1];
    };
    UInt32 header[3];
    header[0] = word(0);
    if (header[0] != 0x28211407u) return "DISCOVERY_MISMATCH";
    header[1] = word(4);
    header[2] = word(8);
    const UInt32 size = header[2] >> 16;
    setProperty("discovery-size", (UInt64)size, 32);
    if (size < 96 || size > 10240) return "BAD_SIZE";
    OSData *blob = OSData::withCapacity(size);
    if (!blob) return "NO_MEMORY";
    auto finish = [&](const char *s) { blob->release(); return s; };
    if (!blob->appendBytes(header, sizeof(header))) return finish("COPY_FAILED");
    unsigned ones = 0;
    for (UInt32 off=12; off<size; off+=4) {
        const UInt32 v = word(off);
        ones = v == 0xffffffffu ? ones + 1 : 0;
        if (ones >= 4) return finish("READ_ABORT");
        if (!blob->appendBytes(&v, size-off < 4 ? size-off : 4)) return finish("COPY_FAILED");
    }
    const unsigned char *b = static_cast<const unsigned char *>(blob->getBytesNoCopy());
    if (!b || blob->getLength()!=size) return finish("COPY_FAILED");
    UInt32 sum = 0;
    for (UInt32 i=10; i<size; ++i) sum += b[i];
    if ((sum & 65535u) != (header[2] & 65535u)) return finish("BAD_CHECKSUM");
    const UInt32 t = (header[1] & 65535u) >= 2 ? 16 : 12;
    const UInt32 ip = UInt32(b[t]) | (UInt32(b[t+1])<<8);
    if (ip < t+8 || ip+80 > size || b[ip]!=0x49 || b[ip+1]!=0x50 ||
        b[ip+2]!=0x44 || b[ip+3]!=0x53) return finish("BAD_IP_HEADER");
    if (!setProperty("ip-discovery", blob)) return finish("PUBLISH_FAILED");
    const rn_asic_board *board = nullptr;
    const rn_asic *asic = rn_asic_lookup(b, size, dev->configRead16(2), &board, mb);
    if (!asic || !board) return finish("ASIC_NOT_FOUND");
    setProperty("asic-model", board->model);
    setProperty("asic-name", asic->name);
    setProperty("asic-write-ok", (UInt64)board->write_ok, 32);
    setProperty("asic-vram-mb", (UInt64)board->vram_mb, 32);
    setProperty("asic-firmware", asic->firmware);
    const struct { const char *key; uint16_t id; } blocks[] = {
        {"ip-gc", RN_HWID_GC}, {"ip-dcn", RN_HWID_DMU}, {"ip-mp0", RN_HWID_MP0},
        {"ip-mp1", RN_HWID_MP1}, {"ip-sdma", RN_HWID_SDMA0}
    };
    for (const auto &block : blocks) {
        rn_ip_version v;
        char text[32];
        if (!rn_disc_ip_version(b, size, block.id, &v)) return finish("IP_VERSION_MISSING");
        snprintf(text, sizeof(text), "%u.%u.%u", unsigned(v.major), unsigned(v.minor), unsigned(v.rev));
        setProperty(block.key, text);
    }
    if (strcmp(board->model, "AMD Radeon RX 7700 XT") || board->write_ok || board->vram_mb != 12288)
        return finish("ASIC_UNEXPECTED");
    // Check the actual discovered base before touching any new mailbox register.
    const uint16_t ids[] = {RN_HWID_MP0, RN_HWID_MP1};
    for (uint16_t id : ids) {
        bool wide = false;
        const UInt32 off = rn_disc_find_ip(b,size,id,&wide);
        if (!off || off > size || size-off < (wide ? 16u : 12u) || !b[off+3]) {
            setProperty("mailbox-status","BASE_NOT_FOUND"); return finish("ASIC_OK");
        }
        const UInt32 addr = UInt32(b[off+8]) | (UInt32(b[off+9])<<8) |
            (UInt32(b[off+10])<<16) | (UInt32(b[off+11])<<24);
        if (addr!=0x16000u || (wide && (b[off+12] || b[off+13] || b[off+14] || b[off+15]))) {
            setProperty("mailbox-status","BASE_MISMATCH"); return finish("ASIC_OK");
        }
    }
    // Known Navi32 MP0/MP1 instance-0 base 0x16000 from matching Linux discovery.
    // Sample only mailbox status registers; never send a command or wait/poll.
    const struct { const char *key; UInt32 reg; } mailbox[] = {
        {"psp-bootloader-status",0x16063}, {"psp-sos-alive",0x16091},
        {"psp-ring-status",0x16080}, {"smu-response",0x1629a}
    };
    setProperty("mailbox-status","IN_PROGRESS");
    for (const auto &r:mailbox) {
        if (map->getLength() < (UInt64(r.reg)+1)*4) {
            setProperty("mailbox-status","OUT_OF_RANGE"); return finish("ASIC_OK");
        }
        const UInt32 v=regs[r.reg];
        setProperty(r.key,(UInt64)v,32);
        if (v==0xffffffffu) {
            setProperty("mailbox-status","INVALID_SAMPLE_STOPPED"); return finish("ASIC_OK");
        }
    }
    setProperty("mailbox-status","SAMPLED_NO_INIT_BY_TEST");
    return finish("ASIC_OK");
}

bool RedNaviProbe::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, provider);
    if (!dev || dev->configRead16(0) != 0x1002 || dev->configRead16(2) != 0x747e ||
        dev->configRead16(0x2c) != 0x1458 || dev->configRead16(0x2e) != 0x2414)
        return false;
    setProperty("diagnostic-version", "TEST-5");
    setProperty("write-stages", "no initialization; address selectors only if IFWI ready");
    // PCI configuration reads only; never enable AtomicOps or ROM decode.
    const UInt32 romReg = dev->configRead32(0x30);
    setProperty("rom-bar", (UInt64)romReg, 32);
    IODeviceMemory *rom = dev->getDeviceMemoryWithRegister(0x30);
    setProperty("rom-resource-length", (UInt64)(rom ? rom->getLength() : 0), 64);
    surveyROM(dev);
    surveyPCI(dev);
    setProperty("engine-status", "GC_SDMA_DCN_NOT_PROBED_POWER_GATING_RISK");
    UInt32 cap = dev->configRead8(0x34) & 0xfcu;
    if (dev->configRead16(6) & 0x10) {
        for (unsigned i=0; i<48 && cap>=0x40 && cap<=0xfc; ++i) {
            if (dev->configRead8(cap)==0x10) {
                if (cap<=0xd4 && (dev->configRead16(cap+2)&15)>=2) {
                    setProperty("pcie-devcap2", (UInt64)dev->configRead32(cap+0x24), 32);
                    setProperty("pcie-devctl2", (UInt64)dev->configRead16(cap+0x28), 32);
                }
                break;
            }
            UInt32 next = dev->configRead8(cap+1)&0xfcu;
            if (next==cap) break;
            cap=next;
        }
    }
    const char *stage = "MEMORY_DISABLED";
    if (dev->configRead16(4) & 2) {
        IOMemoryMap *map = dev->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + 5*4);
        stage = map ? check(dev, map) : "BAR5_MAP_FAILED";
        if (map) map->release();
    }
    setProperty("diagnostic-stage", stage);
    IOLog("RedNavi-DIAG5: %s\n", stage);
    registerService();
    return true;
}
