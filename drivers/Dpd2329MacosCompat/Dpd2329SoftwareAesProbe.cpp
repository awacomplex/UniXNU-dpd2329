// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal software IOAESAccelerator probe for vivo Pad3 Pro (dpd2329 / macOS 27.3).
// AppleImage4 waits indefinitely for an IOAESAccelerator on /defaults while holding
// its expert lock; registering NativeAES (UniXNU drivers/SoftwareAES) unblocks IOKit
// quiescence, configd, TimeSync, and WindowServer.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" volatile int dpd2329_software_aes_state = 0;

static void aes_log(const char *s) {
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(s);
    } else {
        printf("%s", s);
    }
}

extern "C" void dpd2329_software_aes_start(void) {
    unsigned enabled = 1;
    PE_parse_boot_argn("dpd2329-aes", &enabled, sizeof(enabled));
    if (!enabled) {
        aes_log("DPD2329-AES: disabled by boot-arg\n");
        return;
    }
    if (__atomic_load_n(&dpd2329_software_aes_state, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        dpd2329_software_aes_state = -1;
        char msg[96];
        snprintf(msg, sizeof(msg), "DPD2329-AES: kext load failed 0x%x\n", (unsigned)loaded);
        aes_log(msg);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        dpd2329_software_aes_state = -2;
        aes_log("DPD2329-AES: preModLoad failed\n");
        return;
    }
    native_aes_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        dpd2329_software_aes_state = -3;
        aes_log("DPD2329-AES: postModLoad failed\n");
        return;
    }
    OSObject *obj = OSMetaClass::allocClassWithName("NativeAES");
    IOService *aes = OSDynamicCast(IOService, obj);
    IOService *parent = IOService::getResourceService();
    if (!aes || !parent || !aes->init()) {
        OSSafeReleaseNULL(obj);
        dpd2329_software_aes_state = -4;
        aes_log("DPD2329-AES: alloc/init failed\n");
        return;
    }
    if (!aes->attach(parent)) {
        aes->release();
        dpd2329_software_aes_state = -5;
        aes_log("DPD2329-AES: attach failed\n");
        return;
    }
    if (!aes->start(parent)) {
        aes->detach(parent);
        aes->release();
        dpd2329_software_aes_state = -6;
        aes_log("DPD2329-AES: start/KAT failed\n");
        return;
    }
    aes->release();
    dpd2329_software_aes_state = 1;
    aes_log("DPD2329-AES: IOAESAccelerator registered OK!\n");
}
