// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Stage 3B-2: Minimal Mali-G720 CSF MCU firmware loader (panthor_fw / AS0 MMU)
// for vivo Pad3 Pro (DPD2329 / MT8796 / Immortalis-G720 MC12 r0p0 0xC870).
//
// Reads /chosen/mali-csffw (injected locally at pack time; never committed),
// builds a 4-level 48-bit AArch64 4K GPU MMU table for AS0, loads all non-PROT
// interface memory sections, powers up L2, boots the CSF MCU in AUTO mode, and
// reads the live CSF Global Interface control block at 0x04000000.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>

extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));

namespace {

constexpr uint64_t kMaliPa = 0x13000000ULL;
constexpr uint32_t kMaliSize = 0x100000u; // covers CSF_DOORBELL(0..7) at 0x80000..0x100000

// panthor_regs.h (Linux v6.12)
constexpr uint32_t kRegGpuId          = 0x000;
constexpr uint32_t kRegL2Features     = 0x004;
constexpr uint32_t kRegMemFeatures    = 0x010;
constexpr uint32_t kRegMmuFeatures    = 0x014;
constexpr uint32_t kRegAsPresent      = 0x018;
constexpr uint32_t kRegCsfId          = 0x01c;
constexpr uint32_t kRegGpuIntRawstat  = 0x020;
constexpr uint32_t kRegGpuIntClear    = 0x024;
constexpr uint32_t kRegGpuCmd         = 0x030;
constexpr uint32_t kRegL2PresLo       = 0x120;
constexpr uint32_t kRegL2ReadyLo      = 0x160;
constexpr uint32_t kRegShaderReadyLo  = 0x140;
constexpr uint32_t kRegTilerReadyLo   = 0x150;
constexpr uint32_t kRegL2PwrOnLo      = 0x1a0;
constexpr uint32_t kRegShaderPresLo   = 0x100;
constexpr uint32_t kRegTilerPresLo    = 0x110;
constexpr uint32_t kRegCsfDoorbell0   = 0x80000;
constexpr uint32_t kRegCsfDoorbell1   = 0x90000;
constexpr uint32_t kRegAs0FaultExtLo  = 0x2438;
constexpr uint32_t kRegAs0FaultExtHi  = 0x243c;

// AS1 base = 0x2440
constexpr uint32_t kAs1TranstabLo     = 0x2440;
constexpr uint32_t kAs1TranstabHi     = 0x2444;
constexpr uint32_t kAs1MemattrLo      = 0x2448;
constexpr uint32_t kAs1MemattrHi      = 0x244c;
constexpr uint32_t kAs1Command        = 0x2458;
constexpr uint32_t kAs1FaultStatus    = 0x245c;
constexpr uint32_t kAs1FaultAddrLo    = 0x2460;
constexpr uint32_t kAs1FaultAddrHi    = 0x2464;
constexpr uint32_t kAs1Status         = 0x2468;
constexpr uint32_t kAs1TranscfgLo     = 0x2470;
constexpr uint32_t kAs1TranscfgHi     = 0x2474;

// Stage 3B-4 fixed VAs
constexpr uint64_t kFwRbIoVa          = 0x04010000ULL; // AS0 NC: rb_in @ +0x000, rb_out @ +0x100
constexpr uint64_t kFwSuspendVa       = 0x04020000ULL; // AS0 NC: CSG0 suspend buf (0x7000)
constexpr uint32_t kFwSuspendSize     = 0x7000u;
constexpr uint64_t kUserRbVa          = 0x10000000ULL; // AS1 NC: CSI0 ringbuf (0x1000)
constexpr uint64_t kUserScratchVa     = 0x10002000ULL; // AS1 NC: GPU write target (0x1000)

// GLB input req/ack bits (panthor_fw.h)
constexpr uint32_t kGlbCfgProgTimer   = (1u << 1);
constexpr uint32_t kGlbCfgAllocEn     = (1u << 2);
constexpr uint32_t kGlbCfgPwrOffTimer = (1u << 3);
constexpr uint32_t kGlbPing           = (1u << 8);
constexpr uint32_t kRegCoherency      = 0x304;
constexpr uint32_t kRegMcuControl     = 0x700;
constexpr uint32_t kRegMcuStatus      = 0x704;
constexpr uint32_t kRegJobIntRawstat  = 0x1000;
constexpr uint32_t kRegJobIntClear    = 0x1004;
constexpr uint32_t kRegJobIntMask     = 0x1008;
constexpr uint32_t kRegMmuIntRawstat  = 0x2000;
constexpr uint32_t kRegMmuIntClear    = 0x2004;

// AS0 base = 0x2400
constexpr uint32_t kAs0TranstabLo     = 0x2400;
constexpr uint32_t kAs0TranstabHi     = 0x2404;
constexpr uint32_t kAs0MemattrLo      = 0x2408;
constexpr uint32_t kAs0MemattrHi      = 0x240c;
constexpr uint32_t kAs0Command        = 0x2418;
constexpr uint32_t kAs0FaultStatus    = 0x241c;
constexpr uint32_t kAs0FaultAddrLo    = 0x2420;
constexpr uint32_t kAs0FaultAddrHi    = 0x2424;
constexpr uint32_t kAs0Status         = 0x2428;
constexpr uint32_t kAs0TranscfgLo     = 0x2430;
constexpr uint32_t kAs0TranscfgHi     = 0x2434;

constexpr uint32_t kGpuSoftReset      = (1u | (1u << 8));
constexpr uint32_t kGpuIrqResetDone   = (1u << 8);
constexpr uint32_t kCoherencyNone     = 31u;
constexpr uint32_t kMcuCtrlAuto       = 2u;
constexpr uint32_t kAsCmdUpdate       = 1u;

// CSF FW binary header & section flags
constexpr uint32_t kCsfFwMagic        = 0xc3f13a6eu;
constexpr uint32_t kSecWr             = (1u << 1);
constexpr uint32_t kSecEx             = (1u << 2);
constexpr uint32_t kSecCacheMask      = (3u << 3);
constexpr uint32_t kSecCacheCached    = (1u << 3);
constexpr uint32_t kSecProt           = (1u << 5);
constexpr uint32_t kSecShared         = (1u << 30);
constexpr uint32_t kSecZero           = (1u << 31);
constexpr uint32_t kCsfSharedVaStart  = 0x04000000u;

// Page table constants (AArch64 4K, 48-bit VA)
constexpr uint64_t kPteValidTable     = 0x3ULL;
constexpr uint64_t kPteValidPage      = 0x3ULL;
constexpr uint64_t kPteAttrNc         = (0ULL << 2); // AS_MEMATTR index 0 = 0x4c
constexpr uint64_t kPteAttrWb         = (1ULL << 2); // AS_MEMATTR index 1 = 0x8f
constexpr uint64_t kPteApRw           = (1ULL << 6); // AP[2:1]=01 (RW unpriv)
constexpr uint64_t kPteApRo           = (3ULL << 6); // AP[2:1]=11 (RO unpriv)
constexpr uint64_t kPteShIs           = (3ULL << 8);
constexpr uint64_t kPteAf             = (1ULL << 10);
constexpr uint64_t kPteXn             = ((1ULL << 54) | (1ULL << 53));

// AS_MEMATTR: idx0 = NC|SH_MIDGARD_INNER|EXPL(0,0)=0x4c, idx1 = WB|SH_MIDGARD_INNER|EXPL(1,1)=0x8f
constexpr uint64_t kMemAttrVal        = 0x0000000000008f4cULL;

// Pool of 4K pages for GPU page tables (max 32 pages = 128 KiB, plenty for all FW sections)
constexpr unsigned kMaxPtPages = 32;

struct DmaBuf {
    IOBufferMemoryDescriptor *md = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0;
    size_t size = 0;
};

static void csf_log(const char *s) {
    printf("%s", s);
    if (&dpd2329_pstore_puts) {
        dpd2329_pstore_puts(s);
    }
}

static inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t u32le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static void dcache_clean(const void *ptr, size_t len) {
    uintptr_t a = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63);
    uintptr_t e = reinterpret_cast<uintptr_t>(ptr) + len;
    for (; a < e; a += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dcache_civac(const void *ptr, size_t len) {
    uintptr_t a = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63);
    uintptr_t e = reinterpret_cast<uintptr_t>(ptr) + len;
    for (; a < e; a += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool alloc_dma(size_t size, DmaBuf &out) {
    size_t aligned = (size + 4095u) & ~size_t(4095u);
    if (!aligned) aligned = 4096u;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        aligned,
        0x000000fffffff000ULL); // 40-bit page-aligned DMA mask for Mali-G720
    if (!md) {
        return false;
    }
    IOByteCount segLen = 0;
    addr64_t pa = md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!pa || segLen < aligned || (pa & 4095ULL)) {
        md->release();
        return false;
    }
    void *va = md->getBytesNoCopy();
    if (!va) {
        md->release();
        return false;
    }
    bzero(va, aligned);
    dcache_clean(va, aligned);
    out.md = md;
    out.va = reinterpret_cast<uint8_t *>(va);
    out.pa = static_cast<uint64_t>(pa);
    out.size = aligned;
    return true;
}

struct PtAlloc {
    DmaBuf pool;
    unsigned used = 0;

    bool init() {
        return alloc_dma(kMaxPtPages * 4096u, pool);
    }
    uint64_t *allocTable(uint64_t &outPa) {
        if (used >= kMaxPtPages) return nullptr;
        uint32_t off = used * 4096u;
        used++;
        outPa = pool.pa + off;
        return reinterpret_cast<uint64_t *>(pool.va + off);
    }
    bool map4k(uint64_t *l0, uint64_t va, uint64_t pa, bool wr, bool ex, bool cached) {
        unsigned i0 = (va >> 39) & 0x1ffu;
        unsigned i1 = (va >> 30) & 0x1ffu;
        unsigned i2 = (va >> 21) & 0x1ffu;
        unsigned i3 = (va >> 12) & 0x1ffu;
        auto nextOrAlloc = [&](uint64_t *tbl, unsigned idx) -> uint64_t * {
            if (tbl[idx] & 1ULL) {
                uint64_t tpa = tbl[idx] & 0x000ffffffffff000ULL;
                if (tpa < pool.pa || tpa >= pool.pa + pool.size) return nullptr;
                return reinterpret_cast<uint64_t *>(pool.va + (tpa - pool.pa));
            }
            uint64_t npa = 0;
            uint64_t *ntbl = allocTable(npa);
            if (!ntbl) return nullptr;
            tbl[idx] = (npa & 0x000ffffffffff000ULL) | kPteValidTable;
            return ntbl;
        };
        uint64_t *l1 = nextOrAlloc(l0, i0);
        uint64_t *l2 = l1 ? nextOrAlloc(l1, i1) : nullptr;
        uint64_t *l3 = l2 ? nextOrAlloc(l2, i2) : nullptr;
        if (!l3) return false;
        uint64_t pte = (pa & 0x000ffffffffff000ULL) | kPteValidPage | kPteAf | kPteShIs;
        pte |= cached ? kPteAttrWb : kPteAttrNc;
        pte |= wr ? kPteApRw : kPteApRo;
        if (!ex) pte |= kPteXn;
        l3[i3] = pte;
        return true;
    }
    void flushAll() {
        if (pool.va) dcache_clean(pool.va, pool.size);
    }
    void release() {
        if (pool.md) {
            pool.md->release();
            pool.md = nullptr;
            pool.va = nullptr;
            pool.pa = 0;
            pool.size = 0;
        }
    }
};

static bool load_mali_fw(const uint8_t **outData, size_t *outSize) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return false;
    OSData *fw = OSDynamicCast(OSData, chosen->getProperty("mali-csffw"));
    if (fw && fw->getLength() >= 0x40) {
        const void *p = fw->getBytesNoCopy();
        if (p) {
            *outData = reinterpret_cast<const uint8_t *>(p);
            *outSize = fw->getLength();
            chosen->release();
            return true;
        }
    }
    chosen->release();
    return false;
}

} // namespace

extern "C" void dpd2329_gpu_csf_boot(void) {
    char msg[224];
    const uint8_t *fw = nullptr;
    size_t fwSize = 0;
    if (!load_mali_fw(&fw, &fwSize)) {
        csf_log("DPD2329-CSF: /chosen/mali-csffw missing\n");
        return;
    }
    const uint32_t magic = u32le(fw + 0x00);
    const uint32_t ver   = u32le(fw + 0x04);
    const uint32_t vhash = u32le(fw + 0x08);
    const uint32_t hdrEnd = u32le(fw + 0x10);
    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: fw size=%lu magic=%08x ver=%08x hash=%08x hdrEnd=0x%x\n",
             static_cast<unsigned long>(fwSize), magic, ver, vhash, hdrEnd);
    csf_log(msg);
    if (magic != kCsfFwMagic || hdrEnd < 0x18 || hdrEnd > fwSize) {
        csf_log("DPD2329-CSF: bad FW header\n");
        return;
    }

    IODeviceMemory *maliDev = IODeviceMemory::withRange(kMaliPa, kMaliSize);
    if (!maliDev) {
        csf_log("DPD2329-CSF: withRange failed\n");
        return;
    }
    OSSharedPtr<IOMemoryMap> maliMap(maliDev->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    maliDev->release();
    if (!maliMap) {
        csf_log("DPD2329-CSF: map failed\n");
        return;
    }
    uintptr_t mv = maliMap->getVirtualAddress();

    const uint32_t gpuId = rd32(mv, kRegGpuId);
    const uint32_t l2Feat = rd32(mv, kRegL2Features);
    const uint32_t memFeat = rd32(mv, kRegMemFeatures);
    const uint32_t mmuFeat = rd32(mv, kRegMmuFeatures);
    const uint32_t asPres = rd32(mv, kRegAsPresent);
    const uint32_t csfId = rd32(mv, kRegCsfId);
    const uint32_t l2Pres = rd32(mv, kRegL2PresLo);
    const uint32_t shPres = rd32(mv, kRegShaderPresLo);
    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: id=%08x csf=%08x l2=%08x mem=%08x mmu=%08x as=%08x l2p=%08x shp=%08x\n",
             gpuId, csfId, l2Feat, memFeat, mmuFeat, asPres, l2Pres, shPres);
    csf_log(msg);
    if (!gpuId || !l2Pres) {
        csf_log("DPD2329-CSF: GPU not powered\n");
        return;
    }

    // Soft reset GPU
    wr32(mv, kRegCoherency, kCoherencyNone);
    wr32(mv, kRegGpuIntClear, 0xffffffffu);
    wr32(mv, kRegGpuCmd, kGpuSoftReset);
    unsigned rp = 0;
    for (; rp < 500; ++rp) {
        if (rd32(mv, kRegGpuIntRawstat) & kGpuIrqResetDone) break;
        IOSleep(1);
    }
    snprintf(msg, sizeof(msg), "DPD2329-CSF: soft_reset polls=%u raw=0x%08x\n",
             rp, rd32(mv, kRegGpuIntRawstat));
    csf_log(msg);
    wr32(mv, kRegGpuIntClear, 0xffffffffu);
    wr32(mv, kRegCoherency, kCoherencyNone);

    // Allocate AS0 page table pool
    PtAlloc pt;
    if (!pt.init()) {
        csf_log("DPD2329-CSF: PT pool alloc failed\n");
        return;
    }
    uint64_t l0Pa = 0;
    uint64_t *l0 = pt.allocTable(l0Pa);
    if (!l0) {
        pt.release();
        return;
    }

    DmaBuf secs[12];
    unsigned nSecs = 0;
    DmaBuf sharedSec;
    bool haveShared = false;

    // Parse binary entries [0x14 .. hdrEnd)
    uint32_t pos = 0x14;
    while (pos + 4 <= hdrEnd && nSecs < 12) {
        uint32_t info = u32le(fw + pos);
        uint32_t type = info & 0xffu;
        uint32_t sz = (info >> 8) & 0xffu;
        if (!sz || pos + sz > hdrEnd) break;
        if (type == 0 && sz >= 0x20) {
            const uint8_t *e = fw + pos + 4;
            uint32_t flags   = u32le(e + 0x00);
            uint32_t vaStart = u32le(e + 0x04);
            uint32_t vaEnd   = u32le(e + 0x08);
            uint32_t dStart  = u32le(e + 0x0c);
            uint32_t dEnd    = u32le(e + 0x10);
            uint32_t secLen  = (vaEnd > vaStart) ? (vaEnd - vaStart) : 0;
            uint32_t datLen  = (dEnd > dStart) ? (dEnd - dStart) : 0;

            if (flags & kSecProt) {
                snprintf(msg, sizeof(msg),
                         "DPD2329-CSF: skip PROT sec va=%08x..%08x fl=%08x\n",
                         vaStart, vaEnd, flags);
                csf_log(msg);
            } else if (secLen > 0 && dEnd <= fwSize && datLen <= secLen) {
                DmaBuf &buf = secs[nSecs];
                if (!alloc_dma(secLen, buf)) {
                    snprintf(msg, sizeof(msg), "DPD2329-CSF: alloc fail va=%08x len=0x%x\n", vaStart, secLen);
                    csf_log(msg);
                    pt.release();
                    return;
                }
                if (flags & kSecZero) {
                    bzero(buf.va, buf.size);
                }
                if (datLen > 0) {
                    bcopy(fw + dStart, buf.va, datLen);
                }
                dcache_clean(buf.va, buf.size);

                bool wr = (flags & kSecWr) != 0;
                bool ex = (flags & kSecEx) != 0;
                bool cached = (flags & kSecCacheMask) == kSecCacheCached;
                for (uint32_t off = 0; off < secLen; off += 4096u) {
                    if (!pt.map4k(l0, vaStart + off, buf.pa + off, wr, ex, cached)) {
                        csf_log("DPD2329-CSF: PT map fail\n");
                        pt.release();
                        return;
                    }
                }
                if (vaStart == kCsfSharedVaStart && (flags & kSecShared)) {
                    sharedSec = buf;
                    haveShared = true;
                }
                snprintf(msg, sizeof(msg),
                         "DPD2329-CSF: map#%u va=%08x+%x pa=%llx dat=%x %c%c %s\n",
                         nSecs, vaStart, secLen,
                         static_cast<unsigned long long>(buf.pa), datLen,
                         wr ? 'W' : 'R', ex ? 'X' : '-', cached ? "WB" : "NC");
                csf_log(msg);
                nSecs++;
            }
        }
        pos += sz;
    }

    if (!haveShared) {
        csf_log("DPD2329-CSF: shared section 0x04000000 not found\n");
        pt.release();
        return;
    }

    uint32_t runCs = 0;
    PE_parse_boot_argn("dpd2329-gpu-cs", &runCs, sizeof(runCs));
    DmaBuf fwRbIo, fwSusp;
    if (runCs == 1u) {
        if (!alloc_dma(4096u, fwRbIo) || !alloc_dma(kFwSuspendSize, fwSusp)) {
            csf_log("DPD2329-CS: AS0 aux alloc failed\n");
            pt.release();
            return;
        }
        bool ok = pt.map4k(l0, kFwRbIoVa, fwRbIo.pa, true, false, false);
        for (uint32_t off = 0; ok && off < kFwSuspendSize; off += 4096u) {
            ok = pt.map4k(l0, kFwSuspendVa + off, fwSusp.pa + off, true, false, false);
        }
        if (!ok) {
            csf_log("DPD2329-CS: AS0 aux map failed\n");
            pt.release();
            return;
        }
        snprintf(msg, sizeof(msg), "DPD2329-CS: AS0 aux rbio=%llx susp=%llx\n",
                 static_cast<unsigned long long>(fwRbIo.pa),
                 static_cast<unsigned long long>(fwSusp.pa));
        csf_log(msg);
    }
    pt.flushAll();

    // Configure AS0 (AArch64 4K, non-coherent WB PTW)
    const uint32_t vaBits = mmuFeat & 0xffu;
    const uint32_t inaBits = (vaBits > 0 && vaBits < 55) ? (55u - vaBits) : 7u;
    const uint64_t transcfg = (2ULL << 24) | (1ULL << 30) | 6ULL | (static_cast<uint64_t>(inaBits) << 6);

    wr32(mv, kRegMmuIntClear, 0xffffffffu);
    wr32(mv, kAs0TranstabLo, static_cast<uint32_t>(l0Pa & 0xffffffffULL));
    wr32(mv, kAs0TranstabHi, static_cast<uint32_t>(l0Pa >> 32));
    wr32(mv, kAs0MemattrLo, static_cast<uint32_t>(kMemAttrVal & 0xffffffffULL));
    wr32(mv, kAs0MemattrHi, static_cast<uint32_t>(kMemAttrVal >> 32));
    wr32(mv, kAs0TranscfgLo, static_cast<uint32_t>(transcfg & 0xffffffffULL));
    wr32(mv, kAs0TranscfgHi, static_cast<uint32_t>(transcfg >> 32));
    wr32(mv, kAs0Command, kAsCmdUpdate);
    unsigned ap = 0;
    for (; ap < 200; ++ap) {
        if ((rd32(mv, kAs0Status) & 1u) == 0u) break;
        IOSleep(1);
    }
    snprintf(msg, sizeof(msg), "DPD2329-CSF: AS0 enabled l0=%llx cfg=%llx pt_pages=%u polls=%u st=%x\n",
             static_cast<unsigned long long>(l0Pa),
             static_cast<unsigned long long>(transcfg),
             pt.used, ap, rd32(mv, kAs0Status));
    csf_log(msg);

    // Power up L2 cache
    wr32(mv, kRegL2PwrOnLo, l2Pres);
    unsigned lp = 0;
    for (; lp < 200; ++lp) {
        if ((rd32(mv, kRegL2ReadyLo) & l2Pres) == l2Pres) break;
        IOSleep(1);
    }
    snprintf(msg, sizeof(msg), "DPD2329-CSF: L2 ready=%08x/%08x polls=%u\n",
             rd32(mv, kRegL2ReadyLo), l2Pres, lp);
    csf_log(msg);

    // Start CSF MCU in AUTO mode
    wr32(mv, kRegJobIntClear, 0xffffffffu);
    wr32(mv, kRegJobIntMask, 0xffffffffu);
    wr32(mv, kRegMcuControl, kMcuCtrlAuto);

    unsigned mp = 0;
    uint32_t jraw = 0, mcuSt = 0;
    for (; mp < 1000; ++mp) {
        jraw = rd32(mv, kRegJobIntRawstat);
        mcuSt = rd32(mv, kRegMcuStatus);
        if ((jraw & (1u << 31)) || mcuSt == 3u) break;
        IOSleep(1);
    }

    dcache_civac(sharedSec.va, 4096u);
    const uint32_t glbVer   = u32le(sharedSec.va + 0x00);
    const uint32_t glbFeat  = u32le(sharedSec.va + 0x04);
    const uint32_t glbInVa  = u32le(sharedSec.va + 0x08);
    const uint32_t glbOutVa = u32le(sharedSec.va + 0x0c);
    const uint32_t glbGNum  = u32le(sharedSec.va + 0x10);
    const uint32_t glbGStr  = u32le(sharedSec.va + 0x14);

    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: MCU polls=%u st=%u jraw=%08x mraw=%08x graw=%08x af=%08x/%08x%08x ext=%08x%08x\n",
             mp, mcuSt, jraw, rd32(mv, kRegMmuIntRawstat), rd32(mv, kRegGpuIntRawstat),
             rd32(mv, kAs0FaultStatus), rd32(mv, kAs0FaultAddrHi), rd32(mv, kAs0FaultAddrLo),
             rd32(mv, kRegAs0FaultExtHi), rd32(mv, kRegAs0FaultExtLo));
    csf_log(msg);
    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: GLB ver=%08x feat=%08x in=%08x out=%08x grp=%u stride=0x%x\n",
             glbVer, glbFeat, glbInVa, glbOutVa, glbGNum, glbGStr);
    csf_log(msg);

    if (glbInVa < kCsfSharedVaStart || glbOutVa < kCsfSharedVaStart ||
        (glbInVa - kCsfSharedVaStart) + 0x100 > sharedSec.size ||
        (glbOutVa - kCsfSharedVaStart) + 0x100 > sharedSec.size) {
        csf_log("DPD2329-CSF: GLB in/out VA out of bounds\n");
        return;
    }

    // Clear initial boot interrupts and send GLB_PING + GLB_CFG_ALLOC_EN + timers
    wr32(mv, kRegJobIntClear, 0xffffffffu);
    wr32(mv, kRegMmuIntClear, 0xffffffffu);

    uint8_t *glbIn  = sharedSec.va + (glbInVa  - kCsfSharedVaStart);
    uint8_t *glbOut = sharedSec.va + (glbOutVa - kCsfSharedVaStart);
    dcache_civac(glbOut, 64u);
    const uint32_t outAckPre = u32le(glbOut + 0x00);
    const uint32_t reqMask = kGlbCfgProgTimer | kGlbCfgAllocEn | kGlbCfgPwrOffTimer | kGlbPing;
    const uint32_t nextReq = (outAckPre ^ reqMask) & reqMask;

    auto wrIn32 = [&](uint32_t off, uint32_t val) {
        *reinterpret_cast<volatile uint32_t *>(glbIn + off) = val;
    };
    wrIn32(0x04, reqMask);          // ack_irq_mask
    wrIn32(0x10, 0x00010000u);      // progress_timer
    wrIn32(0x14, 0x000f4240u);      // poweroff_timer (GPU counter)
    wrIn32(0x18, shPres);           // core_en_mask lo (12 cores: 0x007700bb)
    wrIn32(0x1c, 0u);               // core_en_mask hi
    wrIn32(0x00, nextReq);          // req (toggle)
    dcache_clean(glbIn, 128u);

    wr32(mv, kRegCsfDoorbell0, 1u);

    unsigned gp = 0;
    uint32_t outAckPost = outAckPre;
    uint32_t haltSt = 0;
    bool glbAcked = false;
    for (; gp < 500; ++gp) {
        dcache_civac(glbOut, 64u);
        outAckPost = u32le(glbOut + 0x00);
        haltSt = u32le(glbOut + 0x10);
        if ((outAckPost & reqMask) == nextReq) {
            glbAcked = true;
            break;
        }
        IOSleep(1);
    }

    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: GLB-PING ok=%u polls=%u req=%08x ack=%08x->%08x halt=%u jraw=%08x mraw=%08x\n",
             glbAcked ? 1u : 0u, gp, nextReq, outAckPre, outAckPost, haltSt,
             rd32(mv, kRegJobIntRawstat), rd32(mv, kRegMmuIntRawstat));
    csf_log(msg);
    snprintf(msg, sizeof(msg),
             "DPD2329-CSF: READY sh=%08x/%08x ti=%08x/%08x l2=%08x/%08x mcu=%u\n",
             rd32(mv, kRegShaderReadyLo), shPres,
             rd32(mv, kRegTilerReadyLo), rd32(mv, kRegTilerPresLo),
             rd32(mv, kRegL2ReadyLo), l2Pres,
             rd32(mv, kRegMcuStatus));
    csf_log(msg);

    // Dump CSG0 control iface at CSF_GROUP_CONTROL_OFFSET (0x1000) per panthor_fw.c
    uint32_t csgInVa = 0, csgOutVa = 0, csgSuspSz = 0, csgCsi = 0, csgStride = 0;
    if (glbGNum > 0 && 0x1000u + 0x1cu <= sharedSec.size) {
        const uint8_t *c0 = sharedSec.va + 0x1000u;
        dcache_civac(c0, 32u);
        csgInVa = u32le(c0 + 0x04);
        csgOutVa = u32le(c0 + 0x08);
        csgSuspSz = u32le(c0 + 0x0c);
        csgCsi = u32le(c0 + 0x14);
        csgStride = u32le(c0 + 0x18);
        snprintf(msg, sizeof(msg),
                 "DPD2329-CSF: CSG0 feat=%08x in=%08x out=%08x susp=0x%x/0x%x csi=%u stride=0x%x\n",
                 u32le(c0 + 0x00), csgInVa, csgOutVa,
                 csgSuspSz, u32le(c0 + 0x10), csgCsi, csgStride);
        csf_log(msg);
    }

    // Stage 3B-4: AS1 + CSG0 + CSI0 command stream writing 0xdeadbeefcafebabe from GPU silicon
    if (runCs == 1u && glbAcked && csgCsi > 0 && csgSuspSz <= kFwSuspendSize &&
        csgInVa >= kCsfSharedVaStart && csgOutVa >= kCsfSharedVaStart &&
        (csgInVa - kCsfSharedVaStart) + 0x60 <= sharedSec.size &&
        (csgOutVa - kCsfSharedVaStart) + 0x30 <= sharedSec.size &&
        0x1040u + 0x0cu <= sharedSec.size) {
        const uint8_t *cs0Ctrl = sharedSec.va + 0x1040u;
        dcache_civac(cs0Ctrl, 16u);
        const uint32_t cs0Feat  = u32le(cs0Ctrl + 0x00);
        const uint32_t cs0InVa  = u32le(cs0Ctrl + 0x04);
        const uint32_t cs0OutVa = u32le(cs0Ctrl + 0x08);
        snprintf(msg, sizeof(msg), "DPD2329-CS: CSI0 feat=%08x in=%08x out=%08x\n",
                 cs0Feat, cs0InVa, cs0OutVa);
        csf_log(msg);
        if (cs0InVa < kCsfSharedVaStart || cs0OutVa < kCsfSharedVaStart ||
            (cs0InVa - kCsfSharedVaStart) + 0x60 > sharedSec.size ||
            (cs0OutVa - kCsfSharedVaStart) + 0x98 > sharedSec.size) {
            csf_log("DPD2329-CS: CSI0 in/out VA out of bounds\n");
            return;
        }

        // Build AS1 (user/compute VM) with ringbuf + scratch (NC)
        PtAlloc pt1;
        DmaBuf userRb, userScratch;
        if (!pt1.init() || !alloc_dma(4096u, userRb) || !alloc_dma(4096u, userScratch)) {
            csf_log("DPD2329-CS: AS1 alloc failed\n");
            return;
        }
        uint64_t l01Pa = 0;
        uint64_t *l01 = pt1.allocTable(l01Pa);
        if (!l01 ||
            !pt1.map4k(l01, kUserRbVa, userRb.pa, false, true, false) ||
            !pt1.map4k(l01, kUserScratchVa, userScratch.pa, true, false, false)) {
            csf_log("DPD2329-CS: AS1 map failed\n");
            return;
        }
        pt1.flushAll();

        // Emit 5 Mali v12 CSF instructions (Mesa src/panfrost/genxml/v12.xml)
        uint64_t *cmds = reinterpret_cast<uint64_t *>(userRb.va);
        cmds[0] = (1ULL  << 56) | (0ULL << 48) | kUserScratchVa;                     // MOVE48 r0:r1, scratch
        cmds[1] = (2ULL  << 56) | (2ULL << 48) | 0xcafebabeULL;                      // MOVE32 r2, 0xcafebabe
        cmds[2] = (2ULL  << 56) | (3ULL << 48) | 0xdeadbeefULL;                      // MOVE32 r3, 0xdeadbeef
        cmds[3] = (52ULL << 56) | (0ULL << 40) | (2ULL << 32);                       // SYNC_SET64 [r0:r1], r2:r3, System
        cmds[4] = (21ULL << 56) | (2ULL << 48) | (0ULL << 40) | (3ULL << 16) | 8ULL; // STORE_MULTIPLE [r0:r1+8], r2..r3
        dcache_clean(userRb.va, 4096u);
        dcache_clean(userScratch.va, 4096u);

        // Enable AS1
        wr32(mv, kAs1TranstabLo, static_cast<uint32_t>(l01Pa & 0xffffffffULL));
        wr32(mv, kAs1TranstabHi, static_cast<uint32_t>(l01Pa >> 32));
        wr32(mv, kAs1MemattrLo, static_cast<uint32_t>(kMemAttrVal & 0xffffffffULL));
        wr32(mv, kAs1MemattrHi, static_cast<uint32_t>(kMemAttrVal >> 32));
        wr32(mv, kAs1TranscfgLo, static_cast<uint32_t>(transcfg & 0xffffffffULL));
        wr32(mv, kAs1TranscfgHi, static_cast<uint32_t>(transcfg >> 32));
        wr32(mv, kAs1Command, kAsCmdUpdate);
        unsigned a1p = 0;
        for (; a1p < 200; ++a1p) {
            if ((rd32(mv, kAs1Status) & 1u) == 0u) break;
            IOSleep(1);
        }
        snprintf(msg, sizeof(msg), "DPD2329-CS: AS1 enabled l0=%llx rb=%llx sc=%llx polls=%u st=%x\n",
                 static_cast<unsigned long long>(l01Pa),
                 static_cast<unsigned long long>(userRb.pa),
                 static_cast<unsigned long long>(userScratch.pa),
                 a1p, rd32(mv, kAs1Status));
        csf_log(msg);

        // Program ringbuf_input (insert=40, extract=0)
        auto wr64 = [](uint8_t *p, uint32_t off, uint64_t v) {
            *reinterpret_cast<volatile uint64_t *>(p + off) = v;
        };
        auto wr32p = [](uint8_t *p, uint32_t off, uint32_t v) {
            *reinterpret_cast<volatile uint32_t *>(p + off) = v;
        };
        wr64(fwRbIo.va, 0x00, 40ULL); // rb_in->insert = 5 * 8
        wr64(fwRbIo.va, 0x08, 0ULL);  // rb_in->extract = 0
        dcache_clean(fwRbIo.va, 4096u);

        // Program CSI0 input
        uint8_t *cs0In  = sharedSec.va + (cs0InVa  - kCsfSharedVaStart);
        uint8_t *cs0Out = sharedSec.va + (cs0OutVa - kCsfSharedVaStart);
        dcache_civac(cs0Out, 0x80u);
        const uint32_t cs0AckPre = u32le(cs0Out + 0x00);
        const uint32_t cs0Req = 1u | (1u << 4) | (1u << 8) | (1u << 10); // START | EXTRACT_EVT | IDLE_SYNC | IDLE_EMPTY
        wr32p(cs0In, 0x04, (1u << 8) | 0u);  // config: doorbell=1, priority=0
        wr32p(cs0In, 0x0c, 0xffffffffu);     // ack_irq_mask
        wr64 (cs0In, 0x10, kUserRbVa);       // ringbuf_base (AS1 VA)
        wr32p(cs0In, 0x18, 4096u);           // ringbuf_size
        wr64 (cs0In, 0x30, kFwRbIoVa);       // ringbuf_input (AS0 VA)
        wr64 (cs0In, 0x38, kFwRbIoVa + 256); // ringbuf_output (AS0 VA)
        wr32p(cs0In, 0x00, cs0Req);
        dcache_clean(cs0In, 0x80u);

        // Program CSG0 input (AS1 = config 1, 12 cores, doorbell CSI0)
        uint8_t *csgIn  = sharedSec.va + (csgInVa  - kCsfSharedVaStart);
        uint8_t *csgOut = sharedSec.va + (csgOutVa - kCsfSharedVaStart);
        dcache_civac(csgOut, 0x40u);
        const uint32_t csgAckPre = u32le(csgOut + 0x00);
        const uint32_t csgReq = 1u | (1u << 4); // CSG_STATE_START | CSG_ENDPOINT_CONFIG
        wr32p(csgIn, 0x04, 0xffffffffu);                             // ack_irq_mask
        wr32p(csgIn, 0x08, 1u);                                      // doorbell_req bit 0 (CSI0)
        wr64 (csgIn, 0x20, static_cast<uint64_t>(shPres));           // allow_compute
        wr64 (csgIn, 0x28, static_cast<uint64_t>(shPres));           // allow_fragment
        wr32p(csgIn, 0x30, 1u);                                      // allow_other (tiler)
        wr32p(csgIn, 0x34, 12u | (12u << 8) | (1u << 16) | (1u << 28)); // endpoint_req
        wr64 (csgIn, 0x40, kFwSuspendVa);                            // suspend_buf (AS0 VA)
        wr64 (csgIn, 0x48, 0ULL);                                    // protm_suspend_buf
        wr32p(csgIn, 0x50, 1u);                                      // config = AS1
        wr32p(csgIn, 0x00, csgReq);
        dcache_clean(csgIn, 0x80u);

        // Toggle GLB doorbell_req bit 0 (CSG0) and ring DB0 + DB1!
        wrIn32(0x08, 1u);
        dcache_clean(glbIn, 128u);
        wr32(mv, kRegCsfDoorbell0, 1u);
        wr32(mv, kRegCsfDoorbell1, 1u);

        unsigned cp = 0;
        uint64_t sc0 = 0, sc1 = 0, rbExt = 0;
        uint32_t csgAckPost = csgAckPre, cs0AckPost = cs0AckPre;
        for (; cp < 1000; ++cp) {
            dcache_civac(userScratch.va, 64u);
            dcache_civac(fwRbIo.va + 256, 64u);
            dcache_civac(csgOut, 64u);
            dcache_civac(cs0Out, 0xa0u);
            sc0 = *reinterpret_cast<volatile uint64_t *>(userScratch.va + 0);
            sc1 = *reinterpret_cast<volatile uint64_t *>(userScratch.va + 8);
            rbExt = *reinterpret_cast<volatile uint64_t *>(fwRbIo.va + 256);
            csgAckPost = u32le(csgOut + 0x00);
            cs0AckPost = u32le(cs0Out + 0x00);
            if (sc0 == 0xdeadbeefcafebabeULL && sc1 == 0xdeadbeefcafebabeULL) break;
            IOSleep(1);
        }

        snprintf(msg, sizeof(msg),
                 "DPD2329-CS: polls=%u ext=%llu sc0=%016llx sc1=%016llx csgAck=%08x cs0Ack=%08x\n",
                 cp, static_cast<unsigned long long>(rbExt),
                 static_cast<unsigned long long>(sc0),
                 static_cast<unsigned long long>(sc1),
                 csgAckPost, cs0AckPost);
        csf_log(msg);
        snprintf(msg, sizeof(msg),
                 "DPD2329-CS: cs0 fault=%08x fatal=%08x finfo=%08x%08x cmdptr=%08x%08x blk=%x\n",
                 u32le(cs0Out + 0x80), u32le(cs0Out + 0x84),
                 u32le(cs0Out + 0x8c), u32le(cs0Out + 0x88),
                 u32le(cs0Out + 0x44), u32le(cs0Out + 0x40),
                 u32le(cs0Out + 0x60));
        csf_log(msg);
        snprintf(msg, sizeof(msg),
                 "DPD2329-CS: jraw=%08x mraw=%08x as1f=%08x/%08x%08x sh=%08x\n",
                 rd32(mv, kRegJobIntRawstat), rd32(mv, kRegMmuIntRawstat),
                 rd32(mv, kAs1FaultStatus), rd32(mv, kAs1FaultAddrHi), rd32(mv, kAs1FaultAddrLo),
                 rd32(mv, kRegShaderReadyLo));
        csf_log(msg);
    }

    // Note: intentionally keep pages mapped & MCU alive during test; RGU resets cleanly on reboot.
    (void)nSecs;
}
