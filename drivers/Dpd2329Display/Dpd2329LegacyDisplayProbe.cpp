// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal GOP linear framebuffer display probe for vivo Pad3 Pro (dpd2329 / macOS 27.3).
// Reuses upstream UniXNU GopFramebuffer (NativeLegacyDisplay.cpp) on pure CPU linear scanout.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_swapstat[16] __attribute__((weak_import));
extern "C" const unsigned native_legacy_request_layout[6] __attribute__((weak_import));

// Strong ABI support hooks for static arm64e kernel link (no chained-fixup weak imports).
extern "C" {
char boot_progress_ext[8][48];
int boot_progress_prepare_scanout(void) { return 1; }
void boot_progress_cancel_scanout(void) {}
void boot_progress_stage(const char *) {}
int boot_progress_pulse_anchor(uintptr_t, uint64_t, unsigned, unsigned, unsigned) { return 0; }

// Unused GPU / DPU / backlight / standby hooks referenced as weak_import by NativeLegacyDisplay.cpp.
bool native_gop_gpu_withdraw(IOService *, void *) { return false; }
void sheng_gpu_note_display_wait(void) {}
int sheng_dpu_vblank_register(void (*)(void *), void *) { return -1; }
void sheng_dpu_vblank_arm(bool) {}
uint64_t sheng_dpu_vblank_last_abs(void) { return 0; }
bool native_adreno_both_rings_fences(uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}
bool native_adreno_ring_done_lockfree(uint32_t[2], uint32_t *) { return false; }
void native_adreno_scanout_released(void) {}
bool native_dpu_ubwc_ready(void) { return false; }
void native_dpu_set_scanout_slot(unsigned, uint64_t) {}
bool native_dpu_retain_ubwc_companion(uint64_t, IOMemoryDescriptor **, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_dpu_query_ubwc_surface(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_dpu_ubwc_companion_matches(uint64_t, const IOMemoryDescriptor *, bool) { return false; }
IOReturn qcom_dsi_backlight_set_level(int32_t) { return kIOReturnUnsupported; }
IOReturn sheng_backlight_set_level(int32_t) { return kIOReturnUnsupported; }
IOReturn qcom_dsi_backlight_set_nits(int32_t) { return kIOReturnUnsupported; }
void sheng_display_standby_notify(bool) {}
bool sheng_display_standby_mmio_ready(void) { return true; }
bool sheng_display_standby_wait_awake(void) { return true; }
uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
volatile uint32_t native_ufs_dpu_state = 0;
int native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}

// Observed display state globals.
volatile uint32_t native_legacy_stage = 0;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result = 0;
volatile uint32_t native_legacy_start_result = 0;
volatile uint32_t native_legacy_probe_match = 0;
volatile uint32_t native_legacy_parent_match = 0;
volatile uint32_t native_legacy_object_size = 0;
volatile uint32_t native_legacy_released = 0;
volatile uint64_t native_legacy_object = 0;
volatile uint64_t native_legacy_nub = 0;
volatile uint32_t native_legacy_guard_slot = 0;
volatile uint64_t native_legacy_guard_object = 0;
volatile uint64_t native_legacy_guard_caller = 0;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found = 0;
volatile uint64_t native_legacy_video_base = 0;
volatile uint64_t native_legacy_video_bytes = 0;
volatile uint64_t native_legacy_gop_map = 0;
volatile uint64_t native_legacy_gop_virtual = 0;
volatile uint64_t native_legacy_gop_physical = 0;
volatile uint64_t native_legacy_gop_bytes = 0;
volatile uint32_t native_legacy_gop_width = 0;
volatile uint32_t native_legacy_gop_height = 0;
volatile uint32_t native_legacy_dt_attached = 0;
volatile uint32_t native_legacy_client_calls = 0;
volatile int native_legacy_client_status = -1;
volatile uint32_t native_legacy_swap_accepted = 0;
volatile uint32_t native_legacy_swap_rejected = 0;
volatile uint32_t native_legacy_frame_count = 0;
volatile uint32_t native_legacy_transfer_calls = 0;
volatile int native_legacy_transfer_status = -1;
volatile uint32_t native_legacy_vsync_sent = 0;
volatile uint32_t native_legacy_vsync_arms = 0;
volatile uint32_t native_legacy_vsync_hz = 0;
volatile uint32_t native_legacy_vsync_ev[6] = {};
volatile uint64_t native_legacy_copy_count = 0;
volatile uint64_t native_legacy_copy_last_us = 0;
volatile uint64_t native_legacy_copy_bytes = 0;
} // extern "C"

static IOService *gActiveDisplay = nullptr;
static IOService *gActiveNub = nullptr;
static volatile uint32_t gDisplayStarted = 0;
static volatile uint32_t gDisplayHbCount = 0;

static void fb_log(const char *msg) {
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(msg);
    } else {
        printf("%s", msg);
    }
}

extern "C" void dpd2329_fb_trace(const char *tag) {
    fb_log(tag);
}

extern "C" {

// Default IOSurface factory (macOS 27.3 26C5035r).
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
OSObject *native_legacy_surface_create(OSObject *, void *, OSDictionary *);
IOReturn native_legacy_surface_allocate(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);

OSObject *native_legacy_default_surface_create(OSObject *root, uint32_t width, uint32_t height) {
    if (!root || !width || !height || width > 16384 || height > 16384) return nullptr;
    const uint64_t stride = (uint64_t(width) * 4u + 127u) & ~uint64_t(127u);
    const uint64_t bytes = (stride * height + 16383u) & ~uint64_t(16383u);
    OSDictionary *props = OSDictionary::withCapacity(6);
    if (!props) return nullptr;
    const char *keys[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow",
                          "IOSurfaceBytesPerElement", "IOSurfacePixelFormat", "IOSurfaceAllocSize"};
    const uint64_t vals[] = {width, height, stride, 4, 0x42475241, bytes};
    bool ok = true;
    for (unsigned i = 0; i < 6 && ok; ++i) {
        OSNumber *n = OSNumber::withNumber(vals[i], 64);
        ok = n && props->setObject(keys[i], n);
        if (n) n->release();
    }
    OSObject *surf = ok ? native_legacy_surface_create(root, nullptr, props) : nullptr;
    props->release();
    if (!surf) {
        fb_log("DPD2329-FB: default surface create failed\n");
        return nullptr;
    }
    IOReturn st = native_legacy_surface_allocate(surf);
    IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surf);
    bool valid = (st == kIOReturnSuccess) && mem && mem->getLength() >= bytes &&
                 native_legacy_surface_width(surf) == width &&
                 native_legacy_surface_height(surf) == height &&
                 native_legacy_surface_stride(surf) == stride &&
                 native_legacy_surface_format(surf) == 0x42475241 &&
                 native_legacy_surface_planes(surf) == 0;
    char msg[160];
    snprintf(msg, sizeof(msg), "DPD2329-FB: defsurf st=0x%x valid=%u %ux%u stride=%llu bytes=%llu\n",
             (unsigned)st, (unsigned)valid, width, height,
             (unsigned long long)stride, (unsigned long long)bytes);
    fb_log(msg);
    if (!valid) {
        surf->release();
        return nullptr;
    }
    return surf;
}

uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surface);
    return mem ? mem->getLength() : 0;
}

bool native_legacy_prepare_scanout(void) {
    return true;
}

__attribute__((noreturn, noinline))
void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)object;
    native_legacy_guard_caller = (uintptr_t)caller;
    char msg[160];
    snprintf(msg, sizeof(msg), "DPD2329-FB: GUARD slot=%u obj=%p caller=%p\n", slot, object, caller);
    fb_log(msg);
    panic("NativeLegacyDisplay unclassified vtable slot %u (caller %p)", slot, caller);
}

bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t w, uint32_t h) {
    if (!map) return false;
    native_legacy_gop_map = (uintptr_t)map;
    native_legacy_gop_virtual = map->getVirtualAddress();
    native_legacy_gop_physical = map->getPhysicalAddress();
    native_legacy_gop_bytes = map->getLength();
    native_legacy_gop_width = w;
    native_legacy_gop_height = h;
    char msg[160];
    snprintf(msg, sizeof(msg), "DPD2329-FB: GOP mapped %ux%u pa=0x%llx va=0x%llx len=%llu\n",
             w, h, (unsigned long long)native_legacy_gop_physical,
             (unsigned long long)native_legacy_gop_virtual,
             (unsigned long long)native_legacy_gop_bytes);
    fb_log(msg);
    return true;
}

void native_legacy_registration_observed(IOService *display) {
    char msg[128];
    snprintf(msg, sizeof(msg), "DPD2329-FB: registered display=%p\n", display);
    fb_log(msg);
}

void native_legacy_swap_stage(unsigned) {}

void native_legacy_client_enter(task_t, uint32_t type) {
    uint32_t c = __atomic_add_fetch(&native_legacy_client_calls, 1u, __ATOMIC_RELAXED);
    if (c <= 16u) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: client#%u enter type=%u pid=%d\n", c, type, proc_selfpid());
        fb_log(msg);
    }
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    uint32_t c = native_legacy_client_calls;
    if (c <= 16u) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: client#%u status=0x%x obj=%p\n", c, (unsigned)status, client);
        fb_log(msg);
    }
}

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    char msg[128];
    snprintf(msg, sizeof(msg), "DPD2329-FB: pm stage=%u st=0x%x ord=%lu\n", stage, (unsigned)status, ordinal);
    fb_log(msg);
}

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    uint32_t n = __atomic_fetch_add(&native_legacy_frame_count, 1u, __ATOMIC_RELAXED);
    if (n < 16u || (n % 30u) == 0u) {
        char msg[160];
        snprintf(msg, sizeof(msg), "DPD2329-FB: frame#%u kind=%u lit=%llu box=(%llu,%llu)-(%llu,%llu)\n",
                 n, kind, (unsigned long long)count,
                 (unsigned long long)minx, (unsigned long long)miny,
                 (unsigned long long)maxx, (unsigned long long)maxy);
        fb_log(msg);
    }
}

void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *) {
    if (accepted) {
        uint32_t n = __atomic_add_fetch(&native_legacy_swap_accepted, 1u, __ATOMIC_RELAXED);
        if (n <= 8u) {
            char msg[128];
            snprintf(msg, sizeof(msg), "DPD2329-FB: swap ACCEPTED #%u\n", n);
            fb_log(msg);
        }
    } else {
        uint32_t n = __atomic_add_fetch(&native_legacy_swap_rejected, 1u, __ATOMIC_RELAXED);
        if (n <= 12u) {
            char msg[128];
            snprintf(msg, sizeof(msg), "DPD2329-FB: swap REJECTED #%u reason=%u\n", n, reason);
            fb_log(msg);
        }
    }
}

void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes, uint64_t stride, uint64_t alloc, uint64_t bytes) {
    char msg[192];
    snprintf(msg, sizeof(msg), "DPD2329-FB: surf REJ %llux%u fmt=0x%08x planes=%u stride=%llu alloc=%llu bytes=%llu\n",
             (unsigned long long)w, (unsigned)h, fmt, planes,
             (unsigned long long)stride, (unsigned long long)alloc, (unsigned long long)bytes);
    fb_log(msg);
}

void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes) {
    native_legacy_transfer_status = status;
    uint32_t n = __atomic_add_fetch(&native_legacy_transfer_calls, 1u, __ATOMIC_RELAXED);
    if (status != kIOReturnSuccess || n <= 8u) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: xfer#%u st=0x%x bytes=%llu\n", n, (unsigned)status, (unsigned long long)bytes);
        fb_log(msg);
    }
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    uint64_t freq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    uint64_t us = freq ? (ticks * 1000000ULL / freq) : 0;
    native_legacy_copy_bytes = bytes;
    native_legacy_copy_last_us = us;
    uint64_t n = __atomic_add_fetch(&native_legacy_copy_count, 1u, __ATOMIC_RELAXED);
    if (n <= 8u) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: copy#%llu %lluB %lluus\n",
                 (unsigned long long)n, (unsigned long long)bytes, (unsigned long long)us);
        fb_log(msg);
    }
}

void native_legacy_retirement_observed(IOService *) {}

bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) {
    return false;
}

void native_legacy_gpu_fallback_observed(int) {}

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    native_legacy_vsync_hz = hz;
    if (event < 6u) __atomic_add_fetch(&native_legacy_vsync_ev[event], 1u, __ATOMIC_RELAXED);
    if (event == 0) __atomic_add_fetch(&native_legacy_vsync_arms, 1u, __ATOMIC_RELAXED);
    if (event == 1) __atomic_add_fetch(&native_legacy_vsync_sent, 1u, __ATOMIC_RELAXED);
}

extern volatile int dpd2329_software_aes_state;
extern volatile int dpd2329_ethernet_state;

static void busy_report_thread(void *, wait_result_t) {
    char last[360] = "";
    for (unsigned round = 1; round <= 30; ++round) {
        IOSleep(10000);
        IOService *root = IOService::getServiceRoot();
        const UInt32 busy = root ? root->getBusyState() : 0;
        char line[360];
        int at = snprintf(line, sizeof(line), "DPD2329-BUSY: r=%u n=%u", round, (unsigned)busy);
        unsigned shown = 0;
        if (busy) {
            if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
                while (OSObject *obj = it->getNextObject()) {
                    IOService *svc = OSDynamicCast(IOService, obj);
                    if (!svc || !svc->getBusyState()) continue;
                    bool busyChild = false;
                    if (OSIterator *children = svc->getChildIterator(gIOServicePlane)) {
                        while (OSObject *child = children->getNextObject()) {
                            IOService *c = OSDynamicCast(IOService, child);
                            if (c && c->getBusyState()) { busyChild = true; break; }
                        }
                        children->release();
                    }
                    if (busyChild) continue;
                    if (at < (int)sizeof(line) - 4) {
                        const char *nm = svc->getName();
                        const char *cl = svc->getMetaClass() ? svc->getMetaClass()->getClassName() : "?";
                        at += snprintf(line + at, sizeof(line) - at, " %s(%s,%u,%c)",
                                       nm ? nm : "?", cl ? cl : "?",
                                       (unsigned)svc->getBusyState(),
                                       (svc->getState() & kIOServiceMatchedState) ? 'm' : '-');
                    }
                    if (++shown >= 6) break;
                }
                it->release();
            }
        }
        if (strcmp(line, last) != 0) {
            strlcpy(last, line, sizeof(last));
            if (at < (int)sizeof(line) - 2) {
                line[at++] = '\n';
                line[at] = '\0';
            }
            fb_log(line);
        }
        if (!busy && round > 3) break;
    }
    thread_terminate(current_thread());
}

// Called periodically from dpd2329_ufs_heartbeat or standalone display stats dump.
void dpd2329_fb_report_stats(void) {
    if (!gDisplayStarted) return;
    uint32_t seq = __atomic_add_fetch(&gDisplayHbCount, 1u, __ATOMIC_RELAXED);
    if ((seq % 2u) != 1u) return; // every 10s
    char msg[320];
    uint32_t f0 = 0, f2 = 0, f3 = 0, f4 = 0;
    if (&native_legacy_formats) {
        f0 = native_legacy_formats[0];
        f2 = native_legacy_formats[2];
        f3 = native_legacy_formats[3];
        f4 = native_legacy_formats[4];
    }
    uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0, s8 = 0, s11 = 0, s15 = 0;
    if (&native_legacy_swapstat) {
        s0 = native_legacy_swapstat[0];
        s1 = native_legacy_swapstat[1];
        s2 = native_legacy_swapstat[2];
        s3 = native_legacy_swapstat[3];
        s4 = native_legacy_swapstat[4];
        s8 = native_legacy_swapstat[8];
        s11 = native_legacy_swapstat[11];
        s15 = native_legacy_swapstat[15];
    }
    snprintf(msg, sizeof(msg),
             "DPD2329-FBSTAT: st=%u cli=%u/%d acc=%u rej=%u frm=%u xfer=%u vs=%u/%u/%u fmt=%u/%u no=%u:%08x cp=%llu(%lluus) ss=%u/%u/%u/%u/%u/%u/%u/%u ve=%u/%u/%u/%u/%u/%u\n",
             native_legacy_stage,
             native_legacy_client_calls, native_legacy_client_status,
             native_legacy_swap_accepted, native_legacy_swap_rejected,
             native_legacy_frame_count, native_legacy_transfer_calls,
             native_legacy_vsync_hz, native_legacy_vsync_arms, native_legacy_vsync_sent,
             f0, f2, f3, f4,
             (unsigned long long)native_legacy_copy_count,
             (unsigned long long)native_legacy_copy_last_us,
             s0, s1, s2, s3, s4, s8, s11, s15,
             native_legacy_vsync_ev[0], native_legacy_vsync_ev[1], native_legacy_vsync_ev[2],
             native_legacy_vsync_ev[3], native_legacy_vsync_ev[4], native_legacy_vsync_ev[5]);
    fb_log(msg);
}

// Entry called once before load_init_program() launches /sbin/launchd.
void dpd2329_legacy_display_start(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-legacy-register", &enabled, sizeof(enabled)) || enabled != 1u) {
        return;
    }
    if (__atomic_exchange_n(&gDisplayStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }

    extern void dpd2329_software_aes_start(void);
    extern void dpd2329_ethernet_start(void);
    extern void dpd2329_touch_start(void) __attribute__((weak_import));
    extern void dpd2329_hid_start(void) __attribute__((weak_import));
    extern void dpd2329_perf_start(void) __attribute__((weak_import));
    dpd2329_software_aes_start();
    dpd2329_ethernet_start();
    if (&dpd2329_perf_start) {
        dpd2329_perf_start();
    }
    if (&dpd2329_touch_start) {
        dpd2329_touch_start();
    }
    if (&dpd2329_hid_start) {
        dpd2329_hid_start();
    }
    {
        thread_t bth = nullptr;
        if (kernel_thread_start(busy_report_thread, nullptr, &bth) == KERN_SUCCESS) {
            thread_deallocate(bth);
        }
    }

    int mfg_st = OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    int ioav_st = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: kext load mfg=0x%x ioav=0x%x\n",
                 (unsigned)mfg_st, (unsigned)ioav_st);
        fb_log(msg);
    }

    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        fb_log("DPD2329-FB: preModLoad failed\n");
        return;
    }
    native_legacy_display_static_init();
    native_legacy_meta_status = OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DPD2329-FB: postModLoad failed %d\n", native_legacy_meta_status);
        fb_log(msg);
        return;
    }

    PE_Video video = {};
    native_legacy_stage = 2;
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
        video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) {
        char msg[192];
        snprintf(msg, sizeof(msg), "DPD2329-FB: bad console base=0x%llx %lux%lu row=%lu d=%lu rot=%lu\n",
                 (unsigned long long)video.v_baseAddr,
                 (unsigned long)video.v_width, (unsigned long)video.v_height,
                 (unsigned long)video.v_rowBytes, (unsigned long)video.v_depth,
                 (unsigned long)video.v_rotate);
        fb_log(msg);
        return;
    }

    native_legacy_video_base = video.v_baseAddr;
    native_legacy_video_bytes = video.v_rowBytes * video.v_height;
    {
        char msg[192];
        snprintf(msg, sizeof(msg), "DPD2329-FB: console base=0x%llx %lux%lu row=%lu bytes=%llu\n",
                 (unsigned long long)video.v_baseAddr,
                 (unsigned long)video.v_width, (unsigned long)video.v_height,
                 (unsigned long)video.v_rowBytes, (unsigned long long)native_legacy_video_bytes);
        fb_log(msg);
    }

    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) {
        fb_log("DPD2329-FB: allocate failed\n");
        return;
    }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    int mc1 = display->metaCast("IOMobileFramebufferLegacy") != nullptr;
    int mc2 = display->metaCast("IOMobileFramebuffer") != nullptr;
    int mc3 = display->metaCast("IOService") != nullptr;
    native_legacy_parent_match = (mc1 && mc2 && mc3);
    native_legacy_stage = 3;
    native_legacy_init_result = display->init();
    if (!native_legacy_init_result) {
        fb_log("DPD2329-FB: display->init() failed\n");
        display->release();
        return;
    }

    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = OSDictionary::withCapacity(1);
    if (matching) {
        const OSObject *names[] = {OSString::withCString("IOCoreSurfaceRoot"),
                                   OSString::withCString("IOSurfaceRoot")};
        OSArray *list = (names[0] && names[1]) ? OSArray::withObjects(names, 2) : nullptr;
        if (!list || !matching->setObject(gIONameMatchKey, list)) {
            OSSafeReleaseNULL(matching);
        }
        OSSafeReleaseNULL(list);
        for (const OSObject *s : names) if (s) s->release();
    }
    IOService *surf = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    native_legacy_surface_found = (surf != nullptr);
    OSSafeReleaseNULL(surf);
    OSSafeReleaseNULL(matching);

    {
        char msg[192];
        snprintf(msg, sizeof(msg), "DPD2329-FB: init=%u mc=%d/%d/%d cls=%s sz=%u iosurf_st=%d found=%u\n",
                 native_legacy_init_result, mc1, mc2, mc3,
                 display->getMetaClass()->getClassName() ? display->getMetaClass()->getClassName() : "?",
                 native_legacy_object_size, native_legacy_surface_status,
                 native_legacy_surface_found);
        fb_log(msg);
    }

    if (native_legacy_surface_status != 0 || !native_legacy_surface_found) {
        display->release();
        return;
    }

    native_legacy_stage = 4;
    IOService *nub = new IOService;
    native_legacy_nub = (uintptr_t)nub;
    IOService *parent = IOService::getResourceService();
    IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, native_legacy_video_bytes);
    OSArray *ranges = OSArray::withCapacity(1);
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    bool nubAttached = false, nubStarted = false, dtAttached = false;
    bool attached = false, started = false;

    if (nub && memory && ranges && parent && nub->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        // vivo Pad3 Pro: 12.4-inch / 3096x2064 -> ~299-300 PPI (gives crisp 2x 1548x1032 default).
        const uint32_t dpi = 300;
        if (OSData *pitch = OSData::withBytes(&dpi, sizeof(dpi))) {
            nub->setProperty("dot-pitch", pitch);
            pitch->release();
        }
        nubAttached = nub->attach(parent);
        if (nubAttached) nubStarted = nub->start(parent);
        if (nubStarted) {
            const char type[] = "display-subsystem";
            OSData *tdata = OSData::withBytes(type, sizeof(type));
            if (dtParent && tdata && nub->setProperty("device_type", tdata)) {
                nub->setName("gop-display", gIODTPlane);
                dtAttached = nub->attachToParent(dtParent, gIODTPlane);
            }
            OSSafeReleaseNULL(tdata);
            native_legacy_dt_attached = dtAttached;

            SInt32 score = 0;
            native_legacy_probe_match = dtAttached && (display->probe(nub, &score) == display);
            if (native_legacy_probe_match) attached = display->attach(nub);
            if (attached) {
                native_legacy_stage = 5;
                started = display->start(nub);
                native_legacy_start_result = started;
            }
        }
    }

    if (started) {
        gActiveDisplay = display;
        gActiveNub = nub;
        native_legacy_stage = 10;
        OSSafeReleaseNULL(dtParent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        fb_log("DPD2329-FB: PUBLISHED stage=10 OK!\n");
        return;
    }

    {
        char msg[192];
        snprintf(msg, sizeof(msg), "DPD2329-FB: FAILED stage=%u dt=%u probe=%u att=%u start=%u nub=%u/%u\n",
                 native_legacy_stage, native_legacy_dt_attached, native_legacy_probe_match,
                 (unsigned)attached, native_legacy_start_result, (unsigned)nubAttached, (unsigned)nubStarted);
        fb_log(msg);
    }
    native_legacy_stage = 6;
    if (started) display->stop(nub);
    if (attached) display->detach(nub);
    if (dtAttached && dtParent) nub->detachFromParent(dtParent, gIODTPlane);
    if (nubStarted) nub->stop(parent);
    if (nubAttached) nub->detach(parent);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    OSSafeReleaseNULL(nub);
    OSSafeReleaseNULL(dtParent);
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
}

} // extern "C"
