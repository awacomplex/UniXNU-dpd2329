// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Stage 3A: MT6989 cpufreq-hw (FDVFS/LUT) boot request + safe opt-in GPU probe
// for vivo Pad3 Pro (DPD2329 / MT8796 / Dimensity 9300).
//
// Boot-args (all default 0 / safe):
//   dpd2329-cpufreq=1        read-only probe of scaling mode, FDVFS magic, votes & LUTs
//   dpd2329-cpufreq-write=1  also submit requested OPP / 26 MHz FDVFS votes
//   dpd2329-cpufreq-d0=KHZ   domain0 target (cpu0..3, A720, default 2000000)
//   dpd2329-cpufreq-d1=KHZ   domain1 target (cpu4..6, X4,   default 2000000)
//   dpd2329-cpufreq-d2=KHZ   domain2 target (cpu7,    X4,   default 2000000)
//   dpd2329-gpu-probe=1      read-only check of mfg_rpc / gpueb_cfgreg / mfg_pll regs
//   dpd2329-gpu-mmio=1       also read mali@13000000 GPU_ID/L2_FEATURES/SHADER_PRESENT

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>

extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" void dpd2329_gpu_csf_boot(void) __attribute__((weak_import));

namespace {

constexpr uint64_t kPerfBase       = 0x0c0dd350ULL;
constexpr uint64_t kScalingModePa  = kPerfBase + 0x4ccULL;
constexpr uint64_t kFdvfsSupportPa = 0x0c0de474ULL;
constexpr uint64_t kFdvfsRequestPa = 0x0c068200ULL;
constexpr uint32_t kFdvfsMagic     = 0xabcd0001u;
constexpr unsigned kLutCount       = 32;
constexpr unsigned kRegEnable      = 0x84;
constexpr unsigned kRegRequest     = 0x88;
constexpr unsigned kRegState       = 0x8c;

constexpr uint64_t kMfgRpcPa       = 0x13f90000ULL;
constexpr uint64_t kMfgPllPa       = 0x13fa0000ULL;
constexpr uint64_t kGpuebCfgPa     = 0x13c60000ULL;
constexpr uint64_t kGpuebMbox0Base = 0x13c4fd80ULL;
constexpr uint64_t kGpuebMbox0Send = 0x13c62000ULL;
constexpr uint64_t kGpuebMbox0Set  = 0x13c62004ULL;
constexpr uint64_t kGpuebMbox0Clr  = 0x13c62074ULL;
constexpr uint64_t kGpuebMbox0Recv = 0x13c62078ULL;
constexpr uint64_t kMaliBasePa     = 0x13000000ULL;

constexpr uint32_t kGpuebPinGpuFreq     = 1u;
constexpr uint32_t kGpuebSendOffGpuFreq = 0x10u; // send pin0=4 words -> pin1 @ word 4
constexpr uint32_t kGpuebRecvOffGpuFreq = 0xe0u; // send total=52w, recv pin0=4w -> pin1 @ word 56
constexpr uint32_t kGpuFreqCmdPowerCtrl = 6u;

struct DomainDesc {
    uint64_t pa;
    uint32_t size;
    uint32_t cpuMask;
    uint32_t defaultKhz;
};

static const DomainDesc kDomains[3] = {
    {0x0c0dd360ULL, 0x120u, 0x0fu, 2000000u},
    {0x0c0dd480ULL, 0x120u, 0x70u, 2000000u},
    {0x0c0dd5a0ULL, 0x120u, 0x80u, 2000000u},
};

static volatile int gPerfStarted = 0;

void perf_log(const char *s) {
    printf("%s", s);
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(s);
    }
}

uint32_t mmio_read32(uintptr_t base, unsigned off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

void mmio_write32(uintptr_t base, unsigned off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

OSSharedPtr<IOMemoryMap> map_pa(uint64_t pa, uint32_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, size);
    if (!mem) return nullptr;
    OSSharedPtr<IOMemoryMap> mapping(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    mem->release();
    return mapping;
}

void run_cpufreq(bool doWrite) {
    char msg[192];
    auto modeMap = map_pa(kScalingModePa, 4);
    auto suppMap = map_pa(kFdvfsSupportPa, 4);
    auto reqMap  = map_pa(kFdvfsRequestPa, 32);
    if (!modeMap || !suppMap || !reqMap) {
        perf_log("DPD2329-CPUFREQ: map failed\n");
        return;
    }

    const uint32_t modeVal = mmio_read32(modeMap->getVirtualAddress(), 0);
    const uint32_t suppVal = mmio_read32(suppMap->getVirtualAddress(), 0);
    const bool fdvfs = (suppVal == kFdvfsMagic);
    const bool freqMode = (modeVal != 0);

    snprintf(msg, sizeof(msg),
             "DPD2329-CPUFREQ: write=%u mode=0x%08x(%s) fdvfs_magic=0x%08x(%s)\n",
             doWrite ? 1u : 0u, modeVal, freqMode ? "khz" : "idx",
             suppVal, fdvfs ? "FDVFS" : "direct");
    perf_log(msg);

    for (unsigned d = 0; d < 3; ++d) {
        uint32_t targetKhz = kDomains[d].defaultKhz;
        const char *argName = (d == 0) ? "dpd2329-cpufreq-d0"
                            : (d == 1) ? "dpd2329-cpufreq-d1"
                                       : "dpd2329-cpufreq-d2";
        PE_parse_boot_argn(argName, &targetKhz, sizeof(targetKhz));

        auto mmio = map_pa(kDomains[d].pa, kDomains[d].size);
        if (!mmio) continue;
        uintptr_t base = mmio->getVirtualAddress();

        uint32_t enBefore = mmio_read32(base, kRegEnable);
        uint32_t rqBefore = mmio_read32(base, kRegRequest);
        uint32_t stBefore = mmio_read32(base, kRegState);

        unsigned entries = 0, selected = 0;
        uint32_t minKhz = 0, maxKhz = 0, selectedKhz = 0, prevKhz = 0;
        for (unsigned i = 0; i < kLutCount; ++i) {
            uint32_t khz = (mmio_read32(base, i * 4) & 0xfffu) * 1000u;
            if (!khz || khz == prevKhz) break;
            if (entries == 0 || khz < minKhz) minKhz = khz;
            if (khz > maxKhz) maxKhz = khz;
            if (khz <= targetKhz && khz > selectedKhz) {
                selected = i;
                selectedKhz = khz;
            }
            ++entries;
            prevKhz = khz;
        }

        snprintf(msg, sizeof(msg),
                 "DPD2329-CPUFREQ: d%u en=%u rq=%u st=0x%x lut=%u [%u..%u] sel=%u(%u) tgt=%u\n",
                 d, enBefore, rqBefore, stBefore, entries, minKhz, maxKhz,
                 selected, selectedKhz, targetKhz);
        perf_log(msg);

        if (fdvfs) {
            size_t n = static_cast<size_t>(snprintf(msg, sizeof(msg), "DPD2329-CPUFREQ: d%u votes_pre=", d));
            for (unsigned c = 0; c < 8 && n < sizeof(msg) - 12; ++c) {
                if (kDomains[d].cpuMask & (1u << c)) {
                    n += static_cast<size_t>(snprintf(msg + n, sizeof(msg) - n, "c%u:%u ", c,
                                  mmio_read32(reqMap->getVirtualAddress(), c * 4)));
                }
            }
            snprintf(msg + n, sizeof(msg) - n, "\n");
            perf_log(msg);
        }

        if (!doWrite || !selectedKhz) continue;

        mmio_write32(base, kRegEnable, 1u);
        if (fdvfs) {
            const uint32_t vote = (selectedKhz + 25999u) / 26000u;
            size_t n = static_cast<size_t>(snprintf(msg, sizeof(msg), "DPD2329-CPUFREQ: d%u vote=%u(%ukHz) post=", d, vote, selectedKhz));
            for (unsigned c = 0; c < 8 && n < sizeof(msg) - 12; ++c) {
                if (kDomains[d].cpuMask & (1u << c)) {
                    mmio_write32(reqMap->getVirtualAddress(), c * 4, vote);
                    n += static_cast<size_t>(snprintf(msg + n, sizeof(msg) - n, "c%u:%u ", c,
                                  mmio_read32(reqMap->getVirtualAddress(), c * 4)));
                }
            }
            snprintf(msg + n, sizeof(msg) - n, "\n");
            perf_log(msg);
        } else {
            mmio_write32(base, kRegRequest, freqMode ? selectedKhz : selected);
        }
        IOSleep(10);
        snprintf(msg, sizeof(msg),
                 "DPD2329-CPUFREQ: d%u after en=%u rq=%u st=0x%x\n",
                 d, mmio_read32(base, kRegEnable),
                 mmio_read32(base, kRegRequest),
                 mmio_read32(base, kRegState));
        perf_log(msg);
    }
}

void run_gpu_probe(bool touchMali) {
    char msg[192];
    if (auto rpc = map_pa(kMfgRpcPa, 0x1000)) {
        uintptr_t b = rpc->getVirtualAddress();
        snprintf(msg, sizeof(msg),
                 "DPD2329-GPU-RO: mfg_rpc[0..c]=%08x %08x %08x %08x [0x20]=%08x [0x30]=%08x\n",
                 mmio_read32(b, 0x00), mmio_read32(b, 0x04),
                 mmio_read32(b, 0x08), mmio_read32(b, 0x0c),
                 mmio_read32(b, 0x20), mmio_read32(b, 0x30));
        perf_log(msg);
    }
    if (auto pll = map_pa(kMfgPllPa, 0x400)) {
        uintptr_t b = pll->getVirtualAddress();
        snprintf(msg, sizeof(msg),
                 "DPD2329-GPU-RO: mfg_pll[0..c]=%08x %08x %08x %08x\n",
                 mmio_read32(b, 0x00), mmio_read32(b, 0x04),
                 mmio_read32(b, 0x08), mmio_read32(b, 0x0c));
        perf_log(msg);
    }
    if (auto eb = map_pa(kGpuebCfgPa, 0x1000)) {
        uintptr_t b = eb->getVirtualAddress();
        snprintf(msg, sizeof(msg),
                 "DPD2329-GPU-RO: gpueb_cfg[0..c]=%08x %08x %08x %08x\n",
                 mmio_read32(b, 0x00), mmio_read32(b, 0x04),
                 mmio_read32(b, 0x08), mmio_read32(b, 0x0c));
        perf_log(msg);
    }
    if (touchMali) {
        if (auto mali = map_pa(kMaliBasePa, 0x1000)) {
            uintptr_t b = mali->getVirtualAddress();
            snprintf(msg, sizeof(msg),
                     "DPD2329-GPU-MALI: id=%08x l2=%08x shader_lo=%08x shader_hi=%08x mcu_st=%08x\n",
                     mmio_read32(b, 0x000), mmio_read32(b, 0x004),
                     mmio_read32(b, 0x100), mmio_read32(b, 0x104),
                     mmio_read32(b, 0x704));
            perf_log(msg);
        }
    }
}

bool run_gpu_wake(bool readMaliAfter) {
    char msg[224];
    auto mb   = map_pa(kGpuebMbox0Base, 0x280);
    auto mSnd = map_pa(kGpuebMbox0Send, 4);
    auto mSet = map_pa(kGpuebMbox0Set, 4);
    auto mClr = map_pa(kGpuebMbox0Clr, 4);
    auto mRcv = map_pa(kGpuebMbox0Recv, 4);
    if (!mb || !mSnd || !mSet || !mClr || !mRcv) {
        perf_log("DPD2329-GPU-WAKE: map failed\n");
        return false;
    }

    uintptr_t mbv = mb->getVirtualAddress();
    const uint32_t bit = (1u << kGpuebPinGpuFreq);
    const uint32_t sndPre = mmio_read32(mSnd->getVirtualAddress(), 0);
    const uint32_t rcvPre = mmio_read32(mRcv->getVirtualAddress(), 0);
    snprintf(msg, sizeof(msg),
             "DPD2329-GPU-WAKE: pre send=%08x recv=%08x s0=%08x %08x %08x r0=%08x %08x %08x\n",
             sndPre, rcvPre,
             mmio_read32(mbv, kGpuebSendOffGpuFreq + 0),
             mmio_read32(mbv, kGpuebSendOffGpuFreq + 4),
             mmio_read32(mbv, kGpuebSendOffGpuFreq + 8),
             mmio_read32(mbv, kGpuebRecvOffGpuFreq + 0),
             mmio_read32(mbv, kGpuebRecvOffGpuFreq + 4),
             mmio_read32(mbv, kGpuebRecvOffGpuFreq + 8));
    perf_log(msg);

    // Write gpufreq_ipi_data { CMD_POWER_CONTROL=6, TARGET_DEFAULT=0, POWER_ON=1, 0, 0, 0 }
    const uint32_t req[6] = { kGpuFreqCmdPowerCtrl, 0u, 1u, 0u, 0u, 0u };
    for (unsigned i = 0; i < 6; ++i) {
        mmio_write32(mbv, kGpuebSendOffGpuFreq + i * 4, req[i]);
    }
    // Ring GPUEB doorbell for pin 1 (IPI_ID_GPUFREQ)
    mmio_write32(mSet->getVirtualAddress(), 0, bit);

    uint32_t sndPost = 0, rcvPost = 0;
    unsigned polls = 0;
    bool gotReply = false;
    for (; polls < 500; ++polls) {
        sndPost = mmio_read32(mSnd->getVirtualAddress(), 0);
        rcvPost = mmio_read32(mRcv->getVirtualAddress(), 0);
        if (rcvPost & bit) {
            gotReply = true;
            break;
        }
        IOSleep(1);
    }

    uint32_t rep[6];
    for (unsigned i = 0; i < 6; ++i) {
        rep[i] = mmio_read32(mbv, kGpuebRecvOffGpuFreq + i * 4);
    }
    if (gotReply) {
        mmio_write32(mClr->getVirtualAddress(), 0, bit);
    }

    snprintf(msg, sizeof(msg),
             "DPD2329-GPU-WAKE: reply=%u polls=%u send=%08x recv=%08x r=%08x %08x %08x %08x %08x %08x\n",
             gotReply ? 1u : 0u, polls, sndPost, rcvPost,
             rep[0], rep[1], rep[2], rep[3], rep[4], rep[5]);
    perf_log(msg);

    if (!gotReply || rep[0] != kGpuFreqCmdPowerCtrl || rep[2] != 1u) {
        perf_log("DPD2329-GPU-WAKE: power-on not confirmed, aborting Mali MMIO\n");
        return false;
    }

    IOSleep(20);
    if (readMaliAfter) {
        if (auto mali = map_pa(kMaliBasePa, 0x1000)) {
            uintptr_t mv = mali->getVirtualAddress();
            snprintf(msg, sizeof(msg),
                     "DPD2329-GPU-MALI: id=%08x l2=%08x shader_lo=%08x shader_hi=%08x mcu_st=%08x pwr=%08x\n",
                     mmio_read32(mv, 0x000), mmio_read32(mv, 0x004),
                     mmio_read32(mv, 0x100), mmio_read32(mv, 0x104),
                     mmio_read32(mv, 0x704), mmio_read32(mv, 0x710));
            perf_log(msg);
        }
    }
    return true;
}

void perf_thread(void *, wait_result_t) {
    IOSleep(2000);
    uint32_t doCpufreq = 0, doWrite = 0, doGpu = 0, doMali = 0, doWake = 0, doCsf = 0;
    PE_parse_boot_argn("dpd2329-cpufreq", &doCpufreq, sizeof(doCpufreq));
    PE_parse_boot_argn("dpd2329-cpufreq-write", &doWrite, sizeof(doWrite));
    PE_parse_boot_argn("dpd2329-gpu-probe", &doGpu, sizeof(doGpu));
    PE_parse_boot_argn("dpd2329-gpu-mmio", &doMali, sizeof(doMali));
    PE_parse_boot_argn("dpd2329-gpu-wake", &doWake, sizeof(doWake));
    PE_parse_boot_argn("dpd2329-gpu-csf", &doCsf, sizeof(doCsf));
    if (doCpufreq == 1u) {
        run_cpufreq(doWrite == 1u);
    }
    if (doGpu == 1u && doWake != 1u && doCsf != 1u) {
        run_gpu_probe(doMali == 1u);
    }
    if (doWake == 1u || doCsf == 1u) {
        if (run_gpu_wake(doCsf != 1u) && doCsf == 1u && &dpd2329_gpu_csf_boot) {
            dpd2329_gpu_csf_boot();
        }
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void dpd2329_perf_start(void) {
    uint32_t doCpufreq = 0, doGpu = 0, doWake = 0, doCsf = 0;
    PE_parse_boot_argn("dpd2329-cpufreq", &doCpufreq, sizeof(doCpufreq));
    PE_parse_boot_argn("dpd2329-gpu-probe", &doGpu, sizeof(doGpu));
    PE_parse_boot_argn("dpd2329-gpu-wake", &doWake, sizeof(doWake));
    PE_parse_boot_argn("dpd2329-gpu-csf", &doCsf, sizeof(doCsf));
    if (doCpufreq != 1u && doGpu != 1u && doWake != 1u && doCsf != 1u) {
        return;
    }
    if (__atomic_exchange_n(&gPerfStarted, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(perf_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        perf_log("DPD2329-PERF: kernel_thread_start failed\n");
    }
}
