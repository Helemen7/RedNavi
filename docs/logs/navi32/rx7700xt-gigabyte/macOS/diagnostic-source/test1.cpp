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
    IOLog("RedNavi-DIAG1: PCI %04x:%04x detected\n", vendor, device);
    setProperty("diagnostic-stage", "PCI_ONLY_OK");
    setProperty("diagnostic-version", "TEST-1");
    setProperty("write-stages", "no");
    setProperty("vendor-id-diag", (UInt64)vendor, 32);
    setProperty("device-id-diag", (UInt64)device, 32);
    registerService();
    IOLog("RedNavi-DIAG1: completed\n");
    return true;
}
