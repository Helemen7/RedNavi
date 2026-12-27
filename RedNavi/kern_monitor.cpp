// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// RedNaviMonitor: the HID device macOS sets the brightness through (rn_monitor.h). macOS gets its answers at once, from the value kept here. A thread of its own passes the newest value
// on, because a DDC/CI message takes about 50 ms and a moving slider sets many.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <rn/wait.h>
#include "rn_monitor.h"

struct MonitorClock : rn::SleepClock { static void sleep(uint32_t ms) { IOSleep(ms); } };

// The exchanges with the monitor. They wait for it, so the caller holds no lock. Never two at a time: the first one is over before there is a device, the others are on one thread.
static rn::Result<rn_ddc::Level> ask(IOService &probe) {
    const auto request = [&probe](uint8_t code, rn::Span<uint8_t> data) { return rn_display_ddc(probe, code, data); };
    return rn_ddc::Exchange<MonitorClock, decltype(request)>(request, rn_ddc::kGetMs).get(rn_ddc::kBrightness);
}
static rn::Result<void> tell(IOService &probe, uint16_t value) {
    const auto request = [&probe](uint8_t code, rn::Span<uint8_t> data) { return rn_display_ddc(probe, code, data); };
    return rn_ddc::Exchange<MonitorClock, decltype(request)>(request, rn_ddc::kSetMs).set(rn_ddc::kBrightness, value);
}

class RedNaviMonitor : public IOHIDDevice {
    OSDeclareDefaultStructors(RedNaviMonitor)
    struct State { rn_monitor::Want want; bool gone; };
    rn::Locked<State> state;                                 // no other lock is taken while this one is held
    rn::Ref<IOWorkLoop> hidLoop, sendLoop;                   // hidLoop is for the family. The thread of sendLoop waits for the monitor: nothing else may run on it
    rn::Ref<IOInterruptEventSource> changed;                 // macOS set a value
    rn::Ref<IOTimerEventSource> timer;
    rn_monitor::Follower follower;                           // only the thread of sendLoop uses it, once the device has started
    rn_monitor::Display display {};
    char name[16] {};

public:
    rn::Result<void> prepare(const rn_monitor::Display &d, const char *monitorName, rn_ddc::Level level);

    // The port of the Follower, on the thread of sendLoop.
    rn::Result<rn_monitor::Want> newest();
    rn::Result<void> set(uint16_t value) { return tell(*getProvider(), value); }                  // the provider is there until stop() has returned
    rn::Result<rn_ddc::Level> get() { return ask(*getProvider()); }
    void later(uint32_t ms) { timer->setTimeoutMS(ms); }
    static uint64_t nowNs() { return MonitorClock::nowNs(); }
    void publish(const rn_monitor::Numbers &n);

    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE { return hidLoop.get(); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const APPLE_KEXT_OVERRIDE;
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    // Contract of the four (IOHIDDevice.h): a new object, which the family releases, or null for "not known". Called by start().
    OSString *newTransportString() const APPLE_KEXT_OVERRIDE { return OSString::withCString("DisplayPort"); }
    OSString *newProductString() const APPLE_KEXT_OVERRIDE { return OSString::withCString(name[0] ? name : "Monitor"); }
    OSNumber *newVendorIDNumber() const APPLE_KEXT_OVERRIDE { return OSNumber::withNumber(display.vendor, 32); }
    OSNumber *newProductIDNumber() const APPLE_KEXT_OVERRIDE { return OSNumber::withNumber(display.product, 32); }
};
OSDefineMetaClassAndStructors(RedNaviMonitor, IOHIDDevice)

// Everything start() and the reports need. What a failure leaves behind goes with the object.
rn::Result<void> RedNaviMonitor::prepare(const rn_monitor::Display &d, const char *monitorName, rn_ddc::Level level) {
    if (!init(nullptr)) return rn::Err{kIOReturnNoMemory};
    if (const auto r = state.init(); !r) return r;
    display = d;
    strlcpy(name, monitorName, sizeof(name));
    follower = rn_monitor::Follower(level);
    { auto s = state.lock(); s->want.level = follower.numbers().asked; }
    char container[37];
    rn_monitor::containerText(d, container);
    hidLoop = rn::Ref<IOWorkLoop>::adopt(IOWorkLoop::workLoop());
    sendLoop = rn::Ref<IOWorkLoop>::adopt(IOWorkLoop::workLoop());
    changed = rn::Ref<IOInterruptEventSource>::adopt(IOInterruptEventSource::interruptEventSource(this, [](OSObject *m, IOInterruptEventSource *, int) {
        RedNaviMonitor *const self = static_cast<RedNaviMonitor *>(m);
        self->follower.step(*self, false);
    }));
    timer = rn::Ref<IOTimerEventSource>::adopt(IOTimerEventSource::timerEventSource(this, [](OSObject *m, IOTimerEventSource *) {
        RedNaviMonitor *const self = static_cast<RedNaviMonitor *>(m);
        self->follower.step(*self, true);
    }));
    if (!hidLoop || !sendLoop || !changed || !timer || !setProperty("kUSBContainerID", container)) return rn::Err{kIOReturnNoMemory};
    if (const IOReturn r = sendLoop->addEventSource(changed.get())) return rn::Err{r};
    if (const IOReturn r = sendLoop->addEventSource(timer.get())) return rn::Err{r};
    changed->enable();
    publish(follower.numbers());
    return {};
}

// Contract: once, after a start() that worked, when the provider goes; the family's own part comes last. Taking an event source away waits for the exchange in progress, about a second
// at most. Unverified: nothing stops the driver of a card on a running system.
void RedNaviMonitor::stop(IOService *provider) {
    { auto s = state.lock(); s->gone = true; }
    sendLoop->removeEventSource(changed.get());
    sendLoop->removeEventSource(timer.get());
    IOHIDDevice::stop(provider);
}

rn::Result<rn_monitor::Want> RedNaviMonitor::newest() {
    auto s = state.lock();
    if (s->gone) return rn::Err{kIOReturnNoDevice};
    return s->want;
}

void RedNaviMonitor::publish(const rn_monitor::Numbers &n) {
    const struct { const char *key; uint32_t value; bool known; } all[] = {
        {"asked", n.asked, true}, {"sent", n.sent, true}, {"monitor-says", n.says, n.answered}, {"max", n.max, true}, {"messages", n.messages, true}, {"failed", n.failed, true}};
    const auto d = rn::Ref<OSDictionary>::adopt(OSDictionary::withCapacity(6));
    if (!d) return;
    for (const auto &one : all) {
        const auto value = rn::Ref<OSNumber>::adopt(one.known ? OSNumber::withNumber(one.value, 32) : nullptr);
        if (value) d->setObject(one.key, value.get());
    }
    setProperty("monitor-brightness", d.get());
}

// Contract (IOHIDDevice.h): *descriptor is a new memory descriptor, which the family releases, and is set whenever the result is success.
IOReturn RedNaviMonitor::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    *descriptor = IOBufferMemoryDescriptor::withBytes(rn_monitor::kReportDescriptor, sizeof(rn_monitor::kReportDescriptor), kIODirectionInOut);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// Contract of both (IOHIDDevice.h): `report` is memory of the caller, which may be a program and may have less room than the report needs; the low byte of `options` is the report ID, 0
// here; success means that the report was copied. They come from any thread. Observed: the slider of macOS 26 sets the feature report.
IOReturn RedNaviMonitor::getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    if (!report || (type != kIOHIDReportTypeFeature && type != kIOHIDReportTypeInput) || (options & 0xffu)) return kIOReturnUnsupported;
    uint16_t level = 0;
    { auto s = state.lock(); level = s->want.level; }
    return report->writeBytes(0, &level, sizeof(level)) == sizeof(level) ? kIOReturnSuccess : kIOReturnNoSpace;
}

IOReturn RedNaviMonitor::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    if (!report || type != kIOHIDReportTypeFeature || (options & 0xffu)) return kIOReturnUnsupported;
    uint16_t level = 0;
    if (report->readBytes(0, &level, sizeof(level)) != sizeof(level) || level > rn_monitor::kFull) return kIOReturnBadArgument;
    auto s = state.lock();
    if (s->gone) return kIOReturnNoDevice;
    s->want = {level, nowNs()};
    changed->interruptOccurred(nullptr, nullptr, 0);         // with the lock: stop() sets gone before it takes the event source away
    return kIOReturnSuccess;
}

rn::Result<void> rn_monitor_start(IOService &probe, const rn_monitor::Display &display, const char *name) {
    // The fields of RedNaviMonitor lie behind those of IOHIDDevice, whose size comes from the headers of this build. The running system may have another one.
    if (IOHIDDevice::metaClass->getClassSize() != sizeof(IOHIDDevice)) return rn::Err{kIOReturnUnsupported};
    const auto level = ask(probe);
    if (!level) return rn::Err{level.error()};
    const auto m = rn::Ref<RedNaviMonitor>::adopt(OSTypeAlloc(RedNaviMonitor));
    if (!m) return rn::Err{kIOReturnNoMemory};
    if (const auto r = m->prepare(display, name, level.value()); !r) return r;
    if (!m->attach(&probe)) return rn::Err{kIOReturnNoMemory};
    if (!m->start(&probe)) { m->detach(&probe); return rn::Err{kIOReturnError}; }
    return {};                                               // the registry keeps it
}
