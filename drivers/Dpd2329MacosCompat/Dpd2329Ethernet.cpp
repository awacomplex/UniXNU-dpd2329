// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal virtual en0 IOEthernetController for vivo Pad3 Pro (dpd2329 / macOS 27.3).
// IOTimeSyncFamily derives its clock ID from the MAC address of an IOEthernetInterface
// or IO80211Interface; without one, clocksyncd gets no clock and WindowServer stalls.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == DPD2329_ETHERNET_CONTROLLER_SIZE, "IOEthernetController ABI size");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void dpd2329_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Dpd2329Ethernet.cpp");
extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" volatile int dpd2329_ethernet_state = 0;

static void net_log(const char *s) {
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(s);
    } else {
        printf("%s", s);
    }
}

static void derive_mac(uint8_t out[6]) {
    uint64_t seed = 0x2329000000000001ULL;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        if (OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"))) {
            if (id->getLength() >= sizeof(seed)) {
                memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
            }
        }
        chosen->release();
    }
    // FNV-1a mix for deterministic locally-administered unicast MAC.
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < 8; ++i) {
        h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ULL;
    }
    out[0] = 0x02;
    out[1] = 0x23;
    out[2] = 0x29;
    out[3] = static_cast<uint8_t>((h >> 0) & 0xffu);
    out[4] = static_cast<uint8_t>((h >> 8) & 0xffu);
    out[5] = static_cast<uint8_t>((h >> 16) & 0xffu);
}

class Dpd2329Ethernet : public IOEthernetController {
    OSDeclareDefaultStructors(Dpd2329Ethernet)
    IOEthernetInterface *iface = nullptr;
    const IONetworkMedium *medium = nullptr;
    uint8_t mac[6] = {};
public:
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    bool start(IOService *provider) override {
        derive_mac(mac);
        if (!IOEthernetController::start(provider)) return false;
        OSDictionary *media = OSDictionary::withCapacity(1);
        IONetworkMedium *m = IONetworkMedium::medium(
            static_cast<IOMediumType>(static_cast<UInt32>(kIOMediumEthernet1000BaseT) | static_cast<UInt32>(kIOMediumOptionFullDuplex)),
            1000ULL * 1000 * 1000);
        bool ok = media && m && IONetworkMedium::addMedium(media, m) && publishMediumDictionary(media);
        medium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), m->getType()) : nullptr;
        OSSafeReleaseNULL(m);
        OSSafeReleaseNULL(media);
        if (!ok || !medium || !setSelectedMedium(medium)) return false;
        setProperty("IOBuiltin", true);
        if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&iface), false)) return false;
        iface->registerService();
        return true;
    }
    void stop(IOService *provider) override {
        if (iface) {
            detachInterface(iface);
            OSSafeReleaseNULL(iface);
        }
        IOEthernetController::stop(provider);
    }
    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, mac, sizeof(mac));
        return kIOReturnSuccess;
    }
    IOReturn enable(IONetworkInterface *) override {
        setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, 1000ULL * 1000 * 1000);
        return kIOReturnSuccess;
    }
    IOReturn disable(IONetworkInterface *) override {
        setLinkStatus(kIONetworkLinkValid, nullptr);
        return kIOReturnSuccess;
    }
    UInt32 outputPacket(mbuf_t pkt, void *) override {
        freePacket(pkt);
        return ENOBUFS;
    }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
    void copyMac(uint8_t out[6]) const { memcpy(out, mac, 6); }
};

OSDefineMetaClassAndStructors(Dpd2329Ethernet, IOEthernetController)

static Dpd2329Ethernet *gEn0 = nullptr;

extern "C" void dpd2329_ethernet_start(void) {
    unsigned enabled = 1;
    PE_parse_boot_argn("dpd2329-en0", &enabled, sizeof(enabled));
    if (!enabled) {
        net_log("DPD2329-NET: disabled by boot-arg\n");
        return;
    }
    if (__atomic_load_n(&dpd2329_ethernet_state, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        dpd2329_ethernet_state = -1;
        char msg[96];
        snprintf(msg, sizeof(msg), "DPD2329-NET: IONetworkingFamily load failed 0x%x\n", (unsigned)loaded);
        net_log(msg);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        dpd2329_ethernet_state = -2;
        net_log("DPD2329-NET: preModLoad failed\n");
        return;
    }
    dpd2329_ethernet_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        dpd2329_ethernet_state = -3;
        net_log("DPD2329-NET: postModLoad failed\n");
        return;
    }
    Dpd2329Ethernet *ctrl = OSTypeAlloc(Dpd2329Ethernet);
    IOService *parent = IOService::getResourceService();
    bool attached = false;
    if (!ctrl || !parent || !ctrl->init(nullptr)) {
        OSSafeReleaseNULL(ctrl);
        dpd2329_ethernet_state = -4;
        net_log("DPD2329-NET: alloc/init failed\n");
        return;
    }
    if (!(attached = ctrl->attach(parent))) {
        ctrl->release();
        dpd2329_ethernet_state = -5;
        net_log("DPD2329-NET: attach failed\n");
        return;
    }
    if (!ctrl->start(parent)) {
        if (attached) ctrl->detach(parent);
        ctrl->release();
        dpd2329_ethernet_state = -6;
        net_log("DPD2329-NET: start failed\n");
        return;
    }
    ctrl->registerService();
    gEn0 = ctrl;
    dpd2329_ethernet_state = 1;
    uint8_t m[6] = {};
    ctrl->copyMac(m);
    char msg[128];
    snprintf(msg, sizeof(msg), "DPD2329-NET: en0 registered OK! mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    net_log(msg);
}
