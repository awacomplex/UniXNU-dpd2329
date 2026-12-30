// SPDX-License-Identifier: BSD-2-Clause-Patent
// Late-register UniXNUBlockStorageDevice + NativeMtkUfsBlock beneath macOS 27.3
// IOStorageFamily's IOBlockStorageDevice so arm64e PAC vtable slots match 1:1.

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" void source_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void source_storage_ufs_init(void) __asm__("__GLOBAL__sub_I_NativeMtkUfs.cpp");
extern "C" bool dpd2329_ufs_bringup_and_publish(IOService *provider);

static const OSMetaClass *gStorageParent = nullptr;
static bool gAttempted = false;

static void sslog(const char *msg) {
  printf("%s", msg);
  if (&dpd2329_pstore_puts) {
    dpd2329_pstore_puts(msg);
  }
}

extern "C" const OSMetaClass *native_source_storage_parent(void) {
  if (!gStorageParent) {
    panic("DPD2329-UFS: metaclass initialized before IOStorageFamily");
  }
  return gStorageParent;
}

extern "C" void native_source_storage_start(void) {
  uint32_t enabled = 0;
  if (!PE_parse_boot_argn("dpd2329-ufs", &enabled, sizeof(enabled)) || enabled != 1 || gAttempted) {
    return;
  }
  gAttempted = true;
  sslog("DPD2329-UFS: loading IOStorageFamily\n");
  OSReturn st = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
  if (st != kOSReturnSuccess) {
    char buf[96];
    snprintf(buf, sizeof(buf), "DPD2329-UFS: IOStorageFamily load failed 0x%x\n", st);
    sslog(buf);
    return;
  }
  const OSSymbol *sym = OSSymbol::withCString("IOBlockStorageDevice");
  gStorageParent = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
  if (sym) sym->release();
  if (!gStorageParent || gStorageParent->getClassSize() != sizeof(IOBlockStorageDevice)) {
    char buf[128];
    snprintf(buf, sizeof(buf), "DPD2329-UFS: IOBlockStorageDevice size mismatch (got %u want %lu)\n",
             gStorageParent ? gStorageParent->getClassSize() : 0U, sizeof(IOBlockStorageDevice));
    sslog(buf);
    return;
  }
  st = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
  if (st != kOSReturnSuccess) {
    char buf[96];
    snprintf(buf, sizeof(buf), "DPD2329-UFS: apfs load failed 0x%x\n", st);
    sslog(buf);
    return;
  }
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    sslog("DPD2329-UFS: OSMetaClass::preModLoad failed\n");
    return;
  }
  source_storage_base_init();
  source_storage_ufs_init();
  st = OSMetaClass::postModLoad(handle);
  if (st != kOSReturnSuccess) {
    char buf[96];
    snprintf(buf, sizeof(buf), "DPD2329-UFS: OSMetaClass::postModLoad failed 0x%x\n", st);
    sslog(buf);
    return;
  }
  OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
  IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
  if (matching) matching->release();
  if (!provider) {
    sslog("DPD2329-UFS: IOPlatformExpertDevice unavailable\n");
    return;
  }
  (void)dpd2329_ufs_bringup_and_publish(provider);
  provider->release();
}
