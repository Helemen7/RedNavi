// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>

class RedNaviProbe : public IOService {
    OSDeclareDefaultStructors(RedNaviProbe)
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(RedNaviProbe, IOService)

bool RedNaviProbe::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, provider);
    if (!dev) return false;
    UInt16 vendor = dev->configRead16(0x00);
    UInt16 device = dev->configRead16(0x02);
    if (vendor != 0x1002 || device != 0x747e) return false;
    IOLog("RedNavi-DIAG2: PCI %04x:%04x detected\n", vendor, device);

    setProperty("diagnostic-stage", "PCI_OK");
    const UInt32 offset = 0xDE3 * 4;
    if (!(dev->configRead16(0x04) & 0x02)) {
        setProperty("diagnostic-stage", "MEMORY_DISABLED");
    } else {
        IOMemoryMap *map = dev->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + 5 * 4);
        if (!map) {
            setProperty("diagnostic-stage", "BAR5_MAP_FAILED");
        } else {
            setProperty("bar5-length", (UInt64)map->getLength(), 64);
            if (map->getVirtualAddress() && map->getLength() >= offset + sizeof(UInt32)) {
                UInt32 vram = *reinterpret_cast<volatile UInt32 *>(map->getVirtualAddress() + offset);
                setProperty("vram-raw-mb", (UInt64)vram, 32);
                IOLog("RedNavi-DIAG2: VRAM = %u MB\\n", vram);
                if (vram >= 12224 && vram <= 12352)
                    setProperty("diagnostic-stage", "VRAM_12GB_OK");
                else
                    setProperty("diagnostic-stage", "VRAM_UNEXPECTED");
            } else {
                setProperty("diagnostic-stage", "BAR5_INVALID");
            }
            map->release();
        }
    }
    setProperty("diagnostic-version", "TEST-2");
    setProperty("write-stages", "no");
    setProperty("vendor-id-diag", (UInt64)vendor, 32);
    setProperty("device-id-diag", (UInt64)device, 32);
    registerService();
    IOLog("RedNavi-DIAG2: completed\n");
    return true;
}
