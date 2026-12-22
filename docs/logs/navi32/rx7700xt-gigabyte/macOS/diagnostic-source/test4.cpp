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
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(RedNaviProbe, IOService)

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
    return finish("ASIC_OK");
}

bool RedNaviProbe::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, provider);
    if (!dev || dev->configRead16(0) != 0x1002 || dev->configRead16(2) != 0x747e ||
        dev->configRead16(0x2c) != 0x1458 || dev->configRead16(0x2e) != 0x2414)
        return false;
    setProperty("diagnostic-version", "TEST-4");
    setProperty("write-stages", "address selectors only if IFWI ready");
    // PCI configuration reads only; never enable AtomicOps or ROM decode.
    const UInt32 romReg = dev->configRead32(0x30);
    setProperty("rom-bar", (UInt64)romReg, 32);
    IODeviceMemory *rom = dev->getDeviceMemoryWithRegister(0x30);
    setProperty("rom-resource-length", (UInt64)(rom ? rom->getLength() : 0), 64);
    setProperty("rom-status", "NOT_READ_DECODE_UNCHANGED");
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
    IOLog("RedNavi-DIAG4: %s\n", stage);
    registerService();
    return true;
}
