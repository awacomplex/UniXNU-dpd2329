// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Stage 2B: PAC-verified IOHIDDevice Absolute Mouse pointer for vivo Pad3 Pro
// (DPD2329 / macOS 27.3 / 26C5035r / hid-device-26C5035r.json).
//
// Bridges NT36532E live touch coordinates (dpd2329_touch_*) to a standard USB
// HID Absolute Mouse (0x01/0x02, 0..32767 X/Y + Button 1) so macOS WindowServer
// drives the cursor natively.
//
// Boot-args:
//   dpd2329-hid=1         register Dpd2329HidPointer beneath IOPlatformExpertDevice
//   dpd2329-hid-demo=1    unattended self-test: sweep cursor once driver attaches
//   dpd2329-touch-rot=R   0..3 orientation mapping from portrait panel coords

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

static_assert(sizeof(IOHIDDevice) == DPD2329_HID_DEVICE_SIZE, "IOHIDDevice ABI size");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void dpd2329_hid_static_init(void) __asm__("__GLOBAL__sub_I_Dpd2329HidPointer.cpp");
extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));

extern "C" {
extern volatile uint32_t dpd2329_touch_seq __attribute__((weak_import));
extern volatile uint32_t dpd2329_touch_count __attribute__((weak_import));
extern volatile int dpd2329_touch_xs[12] __attribute__((weak_import));
extern volatile int dpd2329_touch_ys[12] __attribute__((weak_import));
extern volatile int dpd2329_touch_max_x __attribute__((weak_import));
extern volatile int dpd2329_touch_max_y __attribute__((weak_import));
volatile int dpd2329_hid_state = 0;
}

static void hid_log(const char *s) {
    printf("%s", s);
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(s);
    }
}

// Standard 5-byte Absolute Mouse report: [buttons(3b+5b pad), x_lo, x_hi, y_lo, y_hi]
static const uint8_t kAbsMouseDesc[] = {
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x02,       // Usage (Mouse)
    0xA1, 0x01,       // Collection (Application)
    0x09, 0x01,       //   Usage (Pointer)
    0xA1, 0x00,       //   Collection (Physical)
    0x05, 0x09,       //     Usage Page (Button)
    0x19, 0x01,       //     Usage Minimum (Button 1)
    0x29, 0x03,       //     Usage Maximum (Button 3)
    0x15, 0x00,       //     Logical Minimum (0)
    0x25, 0x01,       //     Logical Maximum (1)
    0x95, 0x03,       //     Report Count (3)
    0x75, 0x01,       //     Report Size (1)
    0x81, 0x02,       //     Input (Data,Var,Abs)
    0x95, 0x01,       //     Report Count (1)
    0x75, 0x05,       //     Report Size (5)
    0x81, 0x03,       //     Input (Const)
    0x05, 0x01,       //     Usage Page (Generic Desktop)
    0x09, 0x30,       //     Usage (X)
    0x09, 0x31,       //     Usage (Y)
    0x15, 0x00,       //     Logical Minimum (0)
    0x26, 0xFF, 0x7F, //     Logical Maximum (32767)
    0x75, 0x10,       //     Report Size (16)
    0x95, 0x02,       //     Report Count (2)
    0x81, 0x02,       //     Input (Data,Var,Abs)
    0xC0,             //   End Collection
    0xC0              // End Collection
};

static uint16_t norm32k(int v, int maxv) {
    if (maxv < 2) return 0;
    if (v < 0) v = 0;
    if (v >= maxv) v = maxv - 1;
    return static_cast<uint16_t>((static_cast<int64_t>(v) * 32767) / (maxv - 1));
}

class Dpd2329HidPointer : public IOHIDDevice {
    OSDeclareDefaultStructors(Dpd2329HidPointer)
    IOWorkLoop *workLoop = nullptr;
    IOTimerEventSource *timer = nullptr;
    uint32_t lastSeq = 0;
    uint32_t reportsSent = 0;
    uint32_t demoStep = 0;
    uint32_t demoEnabled = 0;
    uint32_t rot = 0;
    uint32_t waitTicks = 0;
    bool driverFound = false;
    bool wasDown = false;
    uint16_t lastX = 16384;
    uint16_t lastY = 16384;

    static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
        if (!depth || !parent) return nullptr;
        OSIterator *it = parent->getChildIterator(gIOServicePlane);
        if (!it) return nullptr;
        IORegistryEntry *found = nullptr;
        while (OSObject *obj = it->getNextObject()) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, obj);
            if (!e) continue;
            found = e->metaCast("IOHIDEventDriver") ? e : findEventDriver(e, depth - 1);
            if (found) break;
        }
        it->release();
        return found;
    }

    IOReturn sendPointer(uint8_t buttons, uint16_t x, uint16_t y) {
        uint8_t rep[5] = {
            buttons,
            static_cast<uint8_t>(x & 0xffu),
            static_cast<uint8_t>((x >> 8) & 0xffu),
            static_cast<uint8_t>(y & 0xffu),
            static_cast<uint8_t>((y >> 8) & 0xffu),
        };
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(rep, sizeof(rep), kIODirectionNone);
        if (!buf) return kIOReturnNoMemory;
        IOReturn st = handleReport(buf, kIOHIDReportTypeInput, 0);
        buf->release();
        reportsSent++;
        if (reportsSent <= 5 || (reportsSent % 20 == 0)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "DPD2329-HID-TX: n=%u err=0x%x xy=%u,%u btn=%u\n",
                     reportsSent, static_cast<unsigned>(st), x, y, buttons);
            hid_log(msg);
        }
        return st;
    }

    static void onTick(OSObject *owner, IOTimerEventSource *src) {
        Dpd2329HidPointer *self = OSDynamicCast(Dpd2329HidPointer, owner);
        if (!self) return;

        if (!self->driverFound) {
            if (IORegistryEntry *drv = findEventDriver(self, 4)) {
                self->driverFound = true;
                char msg[128];
                snprintf(msg, sizeof(msg), "DPD2329-HID: event driver attached (%s)\n", drv->getName());
                hid_log(msg);
            } else {
                if ((++self->waitTicks % 10) == 1) {
                    hid_log("DPD2329-HID: waiting for IOHIDEventDriver\n");
                }
                src->setTimeoutMS(500);
                return;
            }
        }

        if (self->demoEnabled && self->demoStep < 16) {
            const uint32_t s = self->demoStep++;
            const uint16_t x = static_cast<uint16_t>(6000 + s * 1300);
            const uint16_t y = static_cast<uint16_t>(8000 + s * 700);
            (void)self->sendPointer(0, x, y);
            src->setTimeoutMS(150);
            return;
        }

        if (&dpd2329_touch_seq && &dpd2329_touch_count && &dpd2329_touch_xs && &dpd2329_touch_ys) {
            uint32_t s1 = dpd2329_touch_seq;
            if ((s1 & 1u) == 0 && s1 != self->lastSeq) {
                uint32_t cnt = dpd2329_touch_count;
                int rx = dpd2329_touch_xs[0];
                int ry = dpd2329_touch_ys[0];
                int mx = &dpd2329_touch_max_x ? dpd2329_touch_max_x : 20640;
                int my = &dpd2329_touch_max_y ? dpd2329_touch_max_y : 30960;
                __asm__ volatile("dmb ishld" ::: "memory");
                if (dpd2329_touch_seq == s1) {
                    self->lastSeq = s1;
                    if (cnt > 0) {
                        uint16_t px = norm32k(rx, mx);
                        uint16_t py = norm32k(ry, my);
                        uint16_t ox = px, oy = py;
                        switch (self->rot & 7u) {
                        case 1: ox = py; oy = static_cast<uint16_t>(32767 - px); break;
                        case 2: ox = static_cast<uint16_t>(32767 - px); oy = static_cast<uint16_t>(32767 - py); break;
                        case 3: ox = static_cast<uint16_t>(32767 - py); oy = px; break;
                        case 4: ox = py; oy = px; break;
                        case 5: ox = static_cast<uint16_t>(32767 - py); oy = static_cast<uint16_t>(32767 - px); break;
                        default: break;
                        }
                        self->lastX = ox;
                        self->lastY = oy;
                        self->wasDown = true;
                        (void)self->sendPointer(1, ox, oy);
                    } else if (self->wasDown) {
                        self->wasDown = false;
                        (void)self->sendPointer(0, self->lastX, self->lastY);
                    }
                }
            }
        }
        src->setTimeoutMS(16);
    }

public:
    IOWorkLoop *getWorkLoop() const override { return workLoop; }
    OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
    OSString *newProductString() const override { return OSString::withCString("vivo Pad3 Pro Touch Pointer"); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(kAbsMouseDesc, sizeof(kAbsMouseDesc), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        hid_log("DPD2329-HID: start enter\n");
        PE_parse_boot_argn("dpd2329-hid-demo", &demoEnabled, sizeof(demoEnabled));
        PE_parse_boot_argn("dpd2329-touch-rot", &rot, sizeof(rot));
        workLoop = IOWorkLoop::workLoop();
        if (!workLoop) return false;
        setProperty("HIDDefaultBehavior", true);
        setProperty("Built-In", true);
        setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x01), 32);
        setProperty("PrimaryUsage", static_cast<unsigned long long>(0x02), 32);
        if (!IOHIDDevice::start(provider)) {
            hid_log("DPD2329-HID: super::start failed\n");
            OSSafeReleaseNULL(workLoop);
            return false;
        }
        timer = IOTimerEventSource::timerEventSource(this, &Dpd2329HidPointer::onTick);
        if (!timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
            hid_log("DPD2329-HID: timer setup failed\n");
            OSSafeReleaseNULL(timer);
            IOHIDDevice::stop(provider);
            OSSafeReleaseNULL(workLoop);
            return false;
        }
        timer->setTimeoutMS(1000);
        hid_log("DPD2329-HID: started OK!\n");
        return true;
    }
    void stop(IOService *provider) override {
        if (timer) {
            timer->cancelTimeout();
            if (workLoop) workLoop->removeEventSource(timer);
            OSSafeReleaseNULL(timer);
        }
        IOHIDDevice::stop(provider);
    }
    void free() override {
        OSSafeReleaseNULL(workLoop);
        IOHIDDevice::free();
    }
};

OSDefineMetaClassAndStructors(Dpd2329HidPointer, IOHIDDevice)

static void hid_start_thread(void *, wait_result_t) {
    IOSleep(3000);
    OSReturn st = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (st != kOSReturnSuccess && st != kOSKextReturnStartStopError) {
        char msg[96];
        snprintf(msg, sizeof(msg), "DPD2329-HID: IOHIDFamily load failed 0x%x\n", static_cast<unsigned>(st));
        hid_log(msg);
        dpd2329_hid_state = -1;
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        hid_log("DPD2329-HID: preModLoad failed\n");
        dpd2329_hid_state = -2;
        return;
    }
    dpd2329_hid_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        hid_log("DPD2329-HID: postModLoad failed\n");
        dpd2329_hid_state = -3;
        return;
    }
    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    IOService *dev = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("Dpd2329HidPointer"));
    if (!provider || !dev || !dev->init()) {
        OSSafeReleaseNULL(dev);
        OSSafeReleaseNULL(provider);
        hid_log("DPD2329-HID: alloc/init failed\n");
        dpd2329_hid_state = -4;
        return;
    }
    if (!dev->attach(provider) || !dev->start(provider)) {
        dev->detach(provider);
        dev->release();
        provider->release();
        hid_log("DPD2329-HID: attach/start failed\n");
        dpd2329_hid_state = -5;
        return;
    }
    dev->registerService();
    dev->release();
    provider->release();
    dpd2329_hid_state = 1;
    hid_log("DPD2329-HID: registered OK!\n");
}

extern "C" void dpd2329_hid_start(void) {
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("dpd2329-hid", &enabled, sizeof(enabled)) || enabled != 1u) {
        return;
    }
    if (__atomic_exchange_n(&dpd2329_hid_state, 2, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(hid_start_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        hid_log("DPD2329-HID: kernel_thread_start failed\n");
    }
}
