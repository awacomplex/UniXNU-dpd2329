// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// vivo Pad3 Pro (DPD2329 / MT8796 / MT6989) native UFS host driver for
// macOS 27.3 (arm64e, TARGET_OS_OSX=1).
//
// Register-level MT6989 UFSHCI bring-up adapted from UniXNU-rothko's
// NativeMtkUfs.cpp (hardware-verified bases on DPD2329 /proc/device-tree:
// ufshci@112b0000, ufscfg_ao@112b8000, ufscfg_pdn@112bb000, topckgen@10000000,
// mediatek,ufs-rtff-mtcmos, LUN 2 /dev/block/sdc94 "ubuntu" 64.000 GiB).
//
// Unlike the iPadOS 17 hardcoded vtable shim, NativeMtkUfsBlock genuinely
// inherits from IOBlockStorageDevice (IOStorageFamily-337.100.1 compiled with
// TARGET_OS_OSX=1 and registered late below the original class), so every
// arm64e PAC-signed vtable call matches macOS 27.3 natively.
//
// Phase 3A safety: strictly read-only. Every write request is refused.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

extern "C" void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
extern "C" volatile uint32_t dpd2329_pstore_drops __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_gic_boot[8] __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_gic_stride __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_core_timer[16] __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_core_sgi[16] __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_smp_running __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_smp_step[16] __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_smp_fail[16] __attribute__((weak_import));
extern "C" volatile int32_t armcpu_smp_psci_rc[16] __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_irq_phase __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_irq_id __attribute__((weak_import));
extern "C" volatile uint64_t armcpu_spi_storm_count __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_spi_storm_id __attribute__((weak_import));
extern "C" volatile uint64_t armcpu_spi_unhandled __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_spi_unhandled_id __attribute__((weak_import));
extern "C" void armcpu_sgi_selfprobe(uint64_t *out) __attribute__((weak_import));
extern "C" unsigned armcpu_stats_row(unsigned index, char *row, unsigned size) __attribute__((weak_import));

#define ufslog(...)                                                             \
  do {                                                                          \
    char _ufs_msg[384];                                                         \
    snprintf(_ufs_msg, sizeof(_ufs_msg), __VA_ARGS__);                          \
    printf("%s", _ufs_msg);                                                     \
  } while (0)

extern "C" {
volatile uint32_t dpd2329_ufs_stage = 0;
volatile uint32_t dpd2329_ufs_reads = 0;
volatile uint32_t dpd2329_ufs_writes = 0;
volatile uint32_t dpd2329_ufs_errors = 0;
volatile uint32_t dpd2329_ufs_version = 0;
volatile uint32_t dpd2329_ufs_hcs = 0;
volatile uint32_t dpd2329_ufs_hcap = 0;
volatile uint32_t dpd2329_ufs_block_requests = 0;
volatile uint64_t dpd2329_ufs_bytes = 0;
volatile uint64_t dpd2329_ufs_last_lba = 0;
volatile uint32_t dpd2329_ufs_last_blocks = 0;
const char *volatile dpd2329_ufs_last_win = "-";
volatile uint32_t dpd2329_io_active = 0;
volatile uint32_t dpd2329_io_stage = 0;
volatile uint32_t dpd2329_io_dir = 0;
volatile uint32_t dpd2329_io_syncs = 0;
volatile uint32_t dpd2329_io_bad = 0;
}

extern "C" void dpd2329_ufs_heartbeat(uint32_t ticks, unsigned long fb_va, unsigned long fb_bytes) {
  static bool gGicLogged = false;
  static bool gSgiProbed = false;
  uint64_t mpidr = 0;
  __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
  const unsigned wdtCpu = static_cast<unsigned>((mpidr >> 8) & 0xFU);
  const uint32_t drops = &dpd2329_pstore_drops ? dpd2329_pstore_drops : 0U;
  char msg[320];
  snprintf(msg, sizeof(msg),
           "DPD2329-HB: t=%us c=%u d=%u r=%u w=%u req=%u syn=%u bad=%u act=%u st=%u/%u b=%lluMiB e=%u last=%s:%llu+%u\n",
           ticks / 2U, wdtCpu, drops,
           dpd2329_ufs_reads, dpd2329_ufs_writes, dpd2329_ufs_block_requests,
           dpd2329_io_syncs, dpd2329_io_bad, dpd2329_io_active,
           dpd2329_io_stage, dpd2329_io_dir,
           static_cast<unsigned long long>(dpd2329_ufs_bytes >> 20),
           dpd2329_ufs_errors,
           dpd2329_ufs_last_win ? dpd2329_ufs_last_win : "-",
           static_cast<unsigned long long>(dpd2329_ufs_last_lba),
           dpd2329_ufs_last_blocks);
  if (&dpd2329_pstore_puts) {
    dpd2329_pstore_puts(msg);
  } else {
    printf("%s", msg);
  }
  if (!gGicLogged && &armcpu_gic_boot && &armcpu_gic_stride) {
    gGicLogged = true;
    snprintf(msg, sizeof(msg),
             "DPD2329-GIC: igrp=%x isen=%x ctlr=%x typer=%x gmod=%x pmr=%x igen=%x sre=%x stride=%x\n",
             armcpu_gic_boot[0], armcpu_gic_boot[1], armcpu_gic_boot[2], armcpu_gic_boot[3],
             armcpu_gic_boot[4], armcpu_gic_boot[5], armcpu_gic_boot[6], armcpu_gic_boot[7],
             armcpu_gic_stride);
    if (&dpd2329_pstore_puts) dpd2329_pstore_puts(msg);
  }
  if (!gSgiProbed && ticks >= 10U && &armcpu_sgi_selfprobe) {
    unsigned doProbe = 0;
    PE_parse_boot_argn("dpd2329-sgi-probe", &doProbe, sizeof(doProbe));
    gSgiProbed = true;
    if (doProbe) {
      uint64_t out[10] = {};
      armcpu_sgi_selfprobe(out);
      snprintf(msg, sizeof(msg),
               "DPD2329-SGI: mpidr=%llx g1=%llx g0=%llx pmr=%llx ig=%llx sre=%llx ctlr=%llx rpr=%llx sgi=%llu pmr_t=%llu\n",
               static_cast<unsigned long long>(out[0]), static_cast<unsigned long long>(out[1]),
               static_cast<unsigned long long>(out[2]), static_cast<unsigned long long>(out[3]),
               static_cast<unsigned long long>(out[4]), static_cast<unsigned long long>(out[5]),
               static_cast<unsigned long long>(out[6]), static_cast<unsigned long long>(out[7]),
               static_cast<unsigned long long>(out[8]), static_cast<unsigned long long>(out[9]));
      if (&dpd2329_pstore_puts) dpd2329_pstore_puts(msg);
    }
  }
  if (&armcpu_smp_running && &armcpu_smp_step && &armcpu_core_timer && &armcpu_core_sgi) {
    snprintf(msg, sizeof(msg),
             "DPD2329-SMP: run=%u st=%u/%u/%u/%u/%u/%u/%u/%u f=%u/%u/%u/%u/%u/%u/%u/%u t=%u/%u/%u/%u/%u/%u/%u/%u i=%u/%u/%u/%u/%u/%u/%u/%u irq=%u/%u strm=%llu(%u) unh=%llu(%u)\n",
             armcpu_smp_running,
             armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
             armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
             &armcpu_smp_fail ? armcpu_smp_fail[0] : 0U, &armcpu_smp_fail ? armcpu_smp_fail[1] : 0U,
             &armcpu_smp_fail ? armcpu_smp_fail[2] : 0U, &armcpu_smp_fail ? armcpu_smp_fail[3] : 0U,
             &armcpu_smp_fail ? armcpu_smp_fail[4] : 0U, &armcpu_smp_fail ? armcpu_smp_fail[5] : 0U,
             &armcpu_smp_fail ? armcpu_smp_fail[6] : 0U, &armcpu_smp_fail ? armcpu_smp_fail[7] : 0U,
             armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
             armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7],
             armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2], armcpu_core_sgi[3],
             armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7],
             &armcpu_irq_phase ? armcpu_irq_phase : 0U, &armcpu_irq_id ? armcpu_irq_id : 0U,
             static_cast<unsigned long long>(&armcpu_spi_storm_count ? armcpu_spi_storm_count : 0ULL),
             &armcpu_spi_storm_id ? armcpu_spi_storm_id : 0U,
             static_cast<unsigned long long>(&armcpu_spi_unhandled ? armcpu_spi_unhandled : 0ULL),
             &armcpu_spi_unhandled_id ? armcpu_spi_unhandled_id : 0U);
    if (&dpd2329_pstore_puts) dpd2329_pstore_puts(msg);
  }
  if (&armcpu_stats_row) {
    char row[256] = {};
    if (armcpu_stats_row(0, row, sizeof(row) - 2) > 0) {
      size_t n = strlen(row);
      row[n++] = '\n';
      row[n] = '\0';
      if (&dpd2329_pstore_puts) dpd2329_pstore_puts(row);
    }
  }
  (void)fb_va;
  (void)fb_bytes;
}

namespace {

// Verified on DPD2329 /proc/device-tree:
//   /proc/device-tree/soc/ufshci@112b0000      (reg 0x112b0000 size 0x2a00)
//   /proc/device-tree/soc/topckgen@10000000    (mediatek,topckgen)
//   /proc/device-tree/syscon@112b8000          (mediatek,mt6989-ufscfg_ao)
//   /proc/device-tree/syscon@112bb000          (mediatek,mt6989-ufscfg_pdn)
constexpr uint64_t kUfsBase = 0x112B0000ULL;
constexpr IOByteCount kUfsWindow = 0x2A00;
constexpr uint64_t kClockBase = 0x10000000ULL;
constexpr IOByteCount kClockWindow = 0x2000;
constexpr uint64_t kAoBase = 0x112B8000ULL;
constexpr uint64_t kPdnBase = 0x112BB000ULL;
constexpr IOByteCount kSysconWindow = 0x1000;

// Verified DPD2329 /dev/block/sdc94 ("ubuntu", 64.000 GiB, 4096 B sector).
constexpr uint64_t kTargetFirstLba = 14453752ULL;
constexpr uint64_t kTargetLastLba = 31230967ULL;
constexpr uint8_t kUserLun = 2;

// UFSHCI registers.
constexpr unsigned kCcap = 0x00;
constexpr unsigned kVersion = 0x08;
constexpr unsigned kAhit = 0x18;
constexpr unsigned kIs = 0x20;
constexpr unsigned kIe = 0x24;
constexpr unsigned kHcs = 0x30;
constexpr unsigned kHce = 0x34;
constexpr unsigned kUecpa = 0x38;
constexpr unsigned kUecdl = 0x3C;
constexpr unsigned kUecn = 0x40;
constexpr unsigned kUect = 0x44;
constexpr unsigned kUecdme = 0x48;
constexpr unsigned kUtrlBaseLo = 0x50;
constexpr unsigned kUtrlBaseHi = 0x54;
constexpr unsigned kUtrlDoorbell = 0x58;
constexpr unsigned kUtrlRunStop = 0x60;
constexpr unsigned kUtmrBaseLo = 0x70;
constexpr unsigned kUtmrBaseHi = 0x74;
constexpr unsigned kUtmrRunStop = 0x80;
constexpr unsigned kUicCmd = 0x90;
constexpr unsigned kUicArg1 = 0x94;
constexpr unsigned kUicArg2 = 0x98;
constexpr unsigned kUicArg3 = 0x9C;
constexpr unsigned kXoufsCtrl = 0x140;
constexpr unsigned kRefClkCtrl = 0x144;
constexpr unsigned kMtkHwVer = 0x2240;

constexpr uint32_t kCcapNutrs = 0x1FU;
constexpr uint32_t kCcapNutmrs = 0x7U;
constexpr uint32_t kCcapDma64 = 1U << 24;

constexpr uint32_t kHcsDevicePresent = 1U << 0;
constexpr uint32_t kHcsUtrlReady = 1U << 1;
constexpr uint32_t kHcsUtmrReady = 1U << 2;
constexpr uint32_t kHcsUicReady = 1U << 3;
constexpr uint32_t kHcsListsReady = kHcsUtrlReady | kHcsUtmrReady | kHcsUicReady;

constexpr uint32_t kIsUtpComplete = 1U << 0;
constexpr uint32_t kIsUicError = 1U << 2;
constexpr uint32_t kIsUicComplete = 1U << 10;
constexpr uint32_t kIsDeviceFatal = 1U << 11;
constexpr uint32_t kIsControllerFatal = 1U << 16;
constexpr uint32_t kIsSysbusFatal = 1U << 17;
constexpr uint32_t kIsCryptoFatal = 1U << 18;
constexpr uint32_t kIsFatalMask = kIsDeviceFatal | kIsControllerFatal |
                                  kIsSysbusFatal | kIsCryptoFatal;
constexpr uint32_t kIsUicEventBits = kIsUicError | (1U << 4) | (1U << 5) |
                                     (1U << 6) | kIsUicComplete;
constexpr uint32_t kUicMask = 0x470U;

constexpr uint32_t kXoufsCtrlHcePre = 1U << 7;
constexpr uint32_t kRefClkRequest = 1U << 0;
constexpr uint32_t kRefClkAck = 1U << 1;

// TOPCKGEN offsets relative to 0x10000000.
constexpr unsigned kTopCfgUpdate1 = 0x0008;
constexpr unsigned kTopCfg12 = 0x00C0;
constexpr unsigned kTopCfg12Clr = 0x00C8;
constexpr uint32_t kTopMuxGateUfs = 1U << 31;
constexpr uint32_t kTopMuxGateAes = 1U << 23;
constexpr uint32_t kTopMuxUpdateUfs = 1U << 16;
constexpr uint32_t kTopMuxUpdateAes = 1U << 15;

// MediaTek SiP / SMCCC.
constexpr uint64_t kMtkSipFunction = 0xC2000276ULL;
constexpr uint64_t kSipDeviceReset = 1ULL << 1;
constexpr uint64_t kSipRefClkNotification = 1ULL << 3;
constexpr uint64_t kSipRtffMtcmos = 1ULL << 9;

// UPIU / UTP constants.
constexpr uint32_t kUpiuCommand = 0x01;
constexpr uint32_t kUpiuNopOut = 0x00;
constexpr uint32_t kUpiuQueryRequest = 0x16;
constexpr uint32_t kUpiuNopIn = 0x20;
constexpr uint32_t kUpiuQueryResponse = 0x36;
constexpr uint32_t kUpiuQueryFuncRead = 0x01;
constexpr uint32_t kUpiuQueryFuncWrite = 0x81;
constexpr uint32_t kUpiuCmdFlagsRead = 0x40;
constexpr uint32_t kUpiuCmdFlagsWrite = 0x20;

constexpr uint32_t kQueryReadDesc = 0x01;
constexpr uint32_t kQueryReadFlag = 0x05;
constexpr uint32_t kQuerySetFlag = 0x06;
constexpr uint32_t kFlagDeviceInit = 0x01;

constexpr uint8_t kDescDevice = 0x00;
constexpr uint8_t kDescUnit = 0x02;
[[maybe_unused]] constexpr uint8_t kDescGeometry = 0x07;

constexpr uint32_t kUicDmeGet = 0x01;
constexpr uint32_t kUicDmeSet = 0x02;
constexpr uint32_t kUicLinkStartup = 0x16;

constexpr uint32_t kUtpNoData = 0x00000000;
constexpr uint32_t kUtpDeviceToHost = 0x04000000;
constexpr uint32_t kUtpHostToDevice = 0x02000000;
constexpr uint32_t kUtpReqDescIntCmd = 0x01000000;
constexpr uint32_t kOcsInvalid = 0x0F;
constexpr uint32_t kOcsMask = 0x0F;

constexpr uint16_t kPaLocalVerInfo = 0x15A9;
constexpr uint16_t kVsUniProPowerDownControl = 0xD0A8;
constexpr uint16_t kPaLocalTxLccEnable = 0x155E;
constexpr uint16_t kVsSavePowerControl = 0xD0A6;
constexpr uint16_t kVsDebugClockEnable = 0xD0A1;
constexpr uint16_t kPaActiveTxDataLanes = 0x1560;
constexpr uint16_t kPaConnectedTxDataLanes = 0x1561;
constexpr uint16_t kPaTxGear = 0x1568;
constexpr uint16_t kPaTxTermination = 0x1569;
constexpr uint16_t kPaHsSeries = 0x156A;
constexpr uint16_t kPaPowerMode = 0x1571;
constexpr uint16_t kPaActiveRxDataLanes = 0x1580;
constexpr uint16_t kPaConnectedRxDataLanes = 0x1581;
constexpr uint16_t kPaRxGear = 0x1583;
constexpr uint16_t kPaRxTermination = 0x1584;
constexpr uint16_t kPaMaxRxHsGear = 0x1587;
constexpr uint16_t kPaPowerModeUserData0 = 0x15B0;
constexpr uint16_t kPaTxHsAdaptType = 0x15D4;
constexpr uint16_t kDmeLocalFc0ProtectionTimeout = 0xD041;
constexpr uint16_t kDmeLocalTc0ReplayTimeout = 0xD042;
constexpr uint16_t kDmeLocalAfc0ReqTimeout = 0xD043;
constexpr uint32_t kDlFc0ProtectionTimeout = 8191;
constexpr uint32_t kDlTc0ReplayTimeout = 65535;
constexpr uint32_t kDlAfc0ReqTimeout = 32767;
constexpr uint32_t kFastMode = 1;
constexpr uint32_t kHcsUpmcrsShift = 8;
constexpr uint32_t kHcsUpmcrsMask = 0x7;
constexpr uint32_t kPwrOk = 0x0;

// Host memory layout.
constexpr unsigned kTrdOffset = 0;
constexpr unsigned kTrdSize = 32;
constexpr unsigned kUtmrOffset = 1024;
constexpr unsigned kUcdOffset = 2048;
constexpr unsigned kUcdPayload = 1024;
constexpr unsigned kUcdPrdOffset = 1024;
constexpr unsigned kUcdDirtyBytes = kUcdPayload + 16;
constexpr unsigned kUcdStride = 2048;
constexpr unsigned kUpiuResponseOffset = 512;
constexpr unsigned kUpiuResponseHeader = 32;
constexpr unsigned kUpiuSizeDwords = kUpiuResponseOffset / 4;
constexpr unsigned kUpiuOffsetDwords = kUpiuResponseOffset / 4;
constexpr unsigned kPrdOffsetDwords = kUcdPrdOffset / 4;
constexpr uint32_t kDataBytes = 128 * 1024;

constexpr unsigned kDeviceDescNumLu = 0x06;
constexpr unsigned kDeviceDescSpecVersion = 0x10;
constexpr unsigned kDeviceDescManufacturer = 0x18;
constexpr unsigned kUnitDescType = 0x01;
constexpr unsigned kUnitDescIndex = 0x02;
constexpr unsigned kUnitDescEnable = 0x03;
constexpr unsigned kUnitDescBootLun = 0x04;
constexpr unsigned kUnitDescWriteProtect = 0x05;
constexpr unsigned kUnitDescQueueDepth = 0x06;
constexpr unsigned kUnitDescBlockSize = 0x0A;
constexpr unsigned kUnitDescBlockCount = 0x0B;

inline uint32_t readReg(uintptr_t base, unsigned offset) {
  return *reinterpret_cast<volatile uint32_t *>(base + offset);
}
inline void writeReg(uintptr_t base, unsigned offset, uint32_t value) {
  *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
}
inline void dmaBarrier() { __asm__ volatile("dsb sy" ::: "memory"); }

void cleanDcache(const void *start, size_t length) {
  uintptr_t addr = reinterpret_cast<uintptr_t>(start) & ~static_cast<uintptr_t>(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; addr < end; addr += 64) {
    __asm__ volatile("dc cvac, %0" :: "r"(addr) : "memory");
  }
  dmaBarrier();
}

void invalidateDcache(const void *start, size_t length) {
  uintptr_t addr = reinterpret_cast<uintptr_t>(start) & ~static_cast<uintptr_t>(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; addr < end; addr += 64) {
    __asm__ volatile("dc ivac, %0" :: "r"(addr) : "memory");
  }
  dmaBarrier();
}

uint64_t deadlineAfterUs(uint32_t us) {
  uint64_t d = 0;
  clock_interval_to_deadline(us, kMicrosecondScale, &d);
  return d;
}

uint64_t deadlineAfterMs(uint32_t ms) {
  uint64_t d = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &d);
  return d;
}

uint16_t getBe16(const uint8_t *at) {
  return static_cast<uint16_t>((static_cast<uint16_t>(at[0]) << 8) | at[1]);
}
uint32_t getBe32(const uint8_t *at) {
  return (static_cast<uint32_t>(at[0]) << 24) |
         (static_cast<uint32_t>(at[1]) << 16) |
         (static_cast<uint32_t>(at[2]) << 8) | at[3];
}
uint64_t getBe64(const uint8_t *at) {
  return (static_cast<uint64_t>(getBe32(at)) << 32) | getBe32(at + 4);
}
uint32_t getLe32(const uint8_t *at) {
  return static_cast<uint32_t>(at[0]) |
         (static_cast<uint32_t>(at[1]) << 8) |
         (static_cast<uint32_t>(at[2]) << 16) |
         (static_cast<uint32_t>(at[3]) << 24);
}
uint64_t getLe64(const uint8_t *at) {
  return static_cast<uint64_t>(getLe32(at)) |
         (static_cast<uint64_t>(getLe32(at + 4)) << 32);
}
void putLe32(uint8_t *at, uint32_t v) {
  at[0] = static_cast<uint8_t>(v);
  at[1] = static_cast<uint8_t>(v >> 8);
  at[2] = static_cast<uint8_t>(v >> 16);
  at[3] = static_cast<uint8_t>(v >> 24);
}
void putBe32(uint8_t *at, uint32_t v) {
  at[0] = static_cast<uint8_t>(v >> 24);
  at[1] = static_cast<uint8_t>(v >> 16);
  at[2] = static_cast<uint8_t>(v >> 8);
  at[3] = static_cast<uint8_t>(v);
}

uint32_t gptCrc32(const uint8_t *data, uint32_t length) {
  uint32_t crc = 0xFFFFFFFFU;
  while (length--) {
    crc ^= *data++;
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

static inline uint32_t rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32 - n));
}

struct Sha256State {
  uint32_t h[8];
  uint64_t bytes;
};

void sha256Block(Sha256State *s, const uint8_t *in) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  uint32_t w[64];
  for (unsigned i = 0; i < 16; ++i) {
    w[i] = getBe32(in + 4 * i);
  }
  for (unsigned i = 16; i < 64; ++i) {
    const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
  uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
  for (unsigned i = 0; i < 64; ++i) {
    const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    const uint32_t ch = (e & f) ^ ((~e) & g);
    const uint32_t t1 = h + S1 + ch + k[i] + w[i];
    const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
  s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void computeSha256(const uint8_t *data, uint32_t len, uint8_t out[32]) {
  Sha256State s;
  s.h[0] = 0x6a09e667; s.h[1] = 0xbb67ae85; s.h[2] = 0x3c6ef372; s.h[3] = 0xa54ff53a;
  s.h[4] = 0x510e527f; s.h[5] = 0x9b05688c; s.h[6] = 0x1f83d9ab; s.h[7] = 0x5be0cd19;
  s.bytes = len;
  uint32_t i = 0;
  for (; i + 64 <= len; i += 64) {
    sha256Block(&s, data + i);
  }
  uint8_t tail[128];
  bzero(tail, sizeof(tail));
  const uint32_t rest = len - i;
  memcpy(tail, data + i, rest);
  tail[rest] = 0x80;
  const uint32_t total = (rest + 1 + 8 <= 64) ? 64 : 128;
  const uint64_t bits = s.bytes * 8ULL;
  for (unsigned b = 0; b < 8; ++b) {
    tail[total - 1 - b] = static_cast<uint8_t>(bits >> (8 * b));
  }
  sha256Block(&s, tail);
  if (total == 128) {
    sha256Block(&s, tail + 64);
  }
  for (unsigned k = 0; k < 8; ++k) {
    out[4 * k + 0] = static_cast<uint8_t>(s.h[k] >> 24);
    out[4 * k + 1] = static_cast<uint8_t>(s.h[k] >> 16);
    out[4 * k + 2] = static_cast<uint8_t>(s.h[k] >> 8);
    out[4 * k + 3] = static_cast<uint8_t>(s.h[k]);
  }
}

static inline uint64_t mtkSip(uint64_t command, uint64_t arg0, uint64_t arg1) {
  register uint64_t x0 __asm__("x0") = kMtkSipFunction;
  register uint64_t x1 __asm__("x1") = command;
  register uint64_t x2 __asm__("x2") = arg0;
  register uint64_t x3 __asm__("x3") = arg1;
  register uint64_t x4 __asm__("x4") = 0;
  register uint64_t x5 __asm__("x5") = 0;
  register uint64_t x6 __asm__("x6") = 0;
  register uint64_t x7 __asm__("x7") = 0;
  __asm__ volatile("smc #0"
                   : "+r"(x0)
                   : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7)
                   : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                     "x16", "x17", "memory");
  return x0;
}

bool nameEqualsAscii(const uint8_t *utf16, const char *ascii) {
  for (unsigned i = 0; i < 36; ++i) {
    const uint16_t ch = static_cast<uint16_t>(utf16[2 * i] | (utf16[2 * i + 1] << 8));
    const uint16_t want = ascii[i] ? static_cast<uint16_t>(ascii[i]) : 0;
    if (ch != want) {
      return false;
    }
    if (!ascii[i]) {
      for (unsigned j = i + 1; j < 36; ++j) {
        if (utf16[2 * j] || utf16[2 * j + 1]) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

struct WindowInfo {
  const char *name;
  bool valid;
  bool writable;
  uint64_t baseLba;
  uint64_t blocks;
};

struct MtkUfsHost {
  IOMemoryMap *ufsMap = nullptr;
  IOMemoryMap *clockMap = nullptr;
  IOMemoryMap *aoMap = nullptr;
  IOMemoryMap *pdnMap = nullptr;
  uintptr_t ufs = 0;
  uintptr_t clock = 0;
  uintptr_t ao = 0;
  uintptr_t pdn = 0;

  IOBufferMemoryDescriptor *hostMem = nullptr;
  IOBufferMemoryDescriptor *dataMem = nullptr;
  uint8_t *hostPtr = nullptr;
  uint64_t hostPhys = 0;
  uint32_t hostBytes = 0;
  uint8_t *dataPtr = nullptr;
  uint64_t dataPhys = 0;

  IOLock *utpGate = nullptr;
  uint32_t nutrs = 0;
  uint32_t nutmrs = 0;
  uint32_t blockSize = 0;
  uint64_t capacityBlocks = 0;
  uint8_t lastSenseKey = 0xFF;
  bool utpReady = false;

  WindowInfo windows[4] = {
      {"OS", false, false, 0, 0},
      {"SystemOS", false, false, 0, 0},
      {"App", false, false, 0, 0},
      {"Data", false, true, 0, 0},
  };
  bool dataWritableVerified = false;
  uint64_t dataFirstLba = 0;
  uint64_t dataLastLba = 0;

  uint8_t *utrdAt(unsigned tag) const { return hostPtr + kTrdOffset + tag * kTrdSize; }
  uint8_t *ucdAt(unsigned tag) const { return hostPtr + kUcdOffset + tag * kUcdStride; }
  uint64_t ucdPhys(unsigned tag) const { return hostPhys + kUcdOffset + tag * kUcdStride; }
  uint32_t utpCmdType(bool dm) const { return dpd2329_ufs_version > 0x110U ? 1U : (dm ? 2U : 0U); }

  bool waitMask(uintptr_t base, unsigned off, uint32_t mask, uint32_t val,
                uint32_t timeoutUs, uint32_t stepUs) {
    const uint64_t deadline = deadlineAfterUs(timeoutUs);
    for (;;) {
      if ((readReg(base, off) & mask) == val) {
        return true;
      }
      if (mach_absolute_time() >= deadline) {
        return false;
      }
      IODelay(stepUs);
    }
  }

  void drainUic() {
    const uint32_t st = readReg(ufs, kIs);
    const uint32_t clr = st & kIsUicEventBits;
    if (clr) {
      writeReg(ufs, kIs, clr);
      dmaBarrier();
    }
  }

  bool uicCmd(uint8_t op, uint32_t a1, uint32_t a2, uint32_t a3,
              uint32_t *res, uint32_t *val) {
    if (!waitMask(ufs, kHcs, kHcsUicReady, kHcsUicReady, 100000, 10)) {
      ufslog("DPD2329-UFS: UIC 0x%02x not ready HCS=0x%08x\n", op, readReg(ufs, kHcs));
      return false;
    }
    writeReg(ufs, kIs, kIsUicComplete | kIsUicError);
    writeReg(ufs, kUicArg1, a1);
    writeReg(ufs, kUicArg2, a2);
    writeReg(ufs, kUicArg3, a3);
    dmaBarrier();
    writeReg(ufs, kUicCmd, op);
    dmaBarrier();
    const uint64_t deadline = deadlineAfterMs(5000);
    bool done = false;
    uint32_t seen = 0;
    for (;;) {
      const uint32_t st = readReg(ufs, kIs);
      seen |= st;
      if (st & kIsUicError) {
        (void)readReg(ufs, kUecpa);
        (void)readReg(ufs, kUecdl);
        (void)readReg(ufs, kUecn);
        (void)readReg(ufs, kUect);
        (void)readReg(ufs, kUecdme);
        writeReg(ufs, kIs, kIsUicError);
      }
      if (st & kIsUicComplete) {
        done = true;
        break;
      }
      if (mach_absolute_time() >= deadline) {
        break;
      }
      IODelay(10);
    }
    const uint32_t r2 = readReg(ufs, kUicArg2);
    const uint32_t r3 = readReg(ufs, kUicArg3);
    if (done) {
      writeReg(ufs, kIs, kIsUicComplete);
    }
    drainUic();
    if (res) *res = r2 & 0xFFU;
    if (val) *val = r3;
    if (!done) {
      ufslog("DPD2329-UFS: UIC 0x%02x timeout IS=0x%08x HCS=0x%08x\n",
             op, seen, readReg(ufs, kHcs));
      return false;
    }
    if (r2 & 0xFFU) {
      ufslog("DPD2329-UFS: UIC 0x%02x error arg2=0x%08x\n", op, r2);
      return false;
    }
    return true;
  }

  bool dmeGet(uint16_t idn, uint8_t sel, uint32_t *val) {
    uint32_t r = 0xFF;
    return uicCmd(kUicDmeGet, (static_cast<uint32_t>(idn) << 16) | sel, 0, 0, &r, val) && r == 0;
  }
  bool dmeSet(uint16_t idn, uint8_t sel, uint32_t val) {
    uint32_t r = 0xFF;
    return uicCmd(kUicDmeSet, (static_cast<uint32_t>(idn) << 16) | sel, 0, val, &r, nullptr) && r == 0;
  }

  bool mapAll() {
    IODeviceMemory *mUfs = IODeviceMemory::withRange(kUfsBase, kUfsWindow);
    IODeviceMemory *mClk = IODeviceMemory::withRange(kClockBase, kClockWindow);
    IODeviceMemory *mAo = IODeviceMemory::withRange(kAoBase, kSysconWindow);
    IODeviceMemory *mPdn = IODeviceMemory::withRange(kPdnBase, kSysconWindow);
    if (!mUfs || !mClk || !mAo || !mPdn) {
      OSSafeReleaseNULL(mUfs);
      OSSafeReleaseNULL(mClk);
      OSSafeReleaseNULL(mAo);
      OSSafeReleaseNULL(mPdn);
      return false;
    }
    ufsMap = mUfs->map(kIOMapAnywhere | kIOMapInhibitCache);
    clockMap = mClk->map(kIOMapAnywhere | kIOMapInhibitCache);
    aoMap = mAo->map(kIOMapAnywhere | kIOMapInhibitCache);
    pdnMap = mPdn->map(kIOMapAnywhere | kIOMapInhibitCache);
    mUfs->release(); mClk->release(); mAo->release(); mPdn->release();
    if (!ufsMap || !clockMap || !aoMap || !pdnMap) {
      return false;
    }
    ufs = static_cast<uintptr_t>(ufsMap->getVirtualAddress());
    clock = static_cast<uintptr_t>(clockMap->getVirtualAddress());
    ao = static_cast<uintptr_t>(aoMap->getVirtualAddress());
    pdn = static_cast<uintptr_t>(pdnMap->getVirtualAddress());
    dpd2329_ufs_stage = 2;
    ufslog("DPD2329-UFS: stage 2 MMIO mapped\n");
    return true;
  }

  bool enableClocks() {
    writeReg(clock, kTopCfg12Clr, kTopMuxGateUfs | kTopMuxGateAes);
    writeReg(clock, kTopCfgUpdate1, kTopMuxUpdateUfs | kTopMuxUpdateAes);
    dmaBarrier();
    const bool muxOk = waitMask(clock, kTopCfg12, kTopMuxGateUfs | kTopMuxGateAes, 0, 10000, 10);
    writeReg(ao, 0x0C, 0x30FU);
    writeReg(pdn, 0x0C, 0x2BU);
    dmaBarrier();
    const bool aoOk = (readReg(ao, 0x04) & 0x30FU) == 0;
    const bool pdnOk = (readReg(pdn, 0x04) & 0x2BU) == 0;
    ufslog("DPD2329-UFS: stage 3 clocks mux=%d ao=%d pdn=%d cfg12=0x%08x pdn_sta=0x%08x\n",
           muxOk ? 1 : 0, aoOk ? 1 : 0, pdnOk ? 1 : 0,
           readReg(clock, kTopCfg12), readReg(pdn, 0x04));
    if (!muxOk || !aoOk || !pdnOk) {
      return false;
    }
    dpd2329_ufs_stage = 3;
    return true;
  }

  bool requestRefClk() {
    const uint64_t off = mtkSip(kSipRtffMtcmos, 0, 0);
    const uint64_t on = mtkSip(kSipRtffMtcmos, 1, 0);
    ufslog("DPD2329-UFS: RTFF MTCMOS off=0x%llx on=0x%llx\n",
           static_cast<unsigned long long>(off), static_cast<unsigned long long>(on));
    if (off || on) {
      return false;
    }
    const uint64_t pre = mtkSip(kSipRefClkNotification, 1, 0);
    writeReg(ufs, kRefClkCtrl, readReg(ufs, kRefClkCtrl) | kRefClkRequest);
    dmaBarrier();
    if (!waitMask(ufs, kRefClkCtrl, kRefClkRequest | kRefClkAck,
                  kRefClkRequest | kRefClkAck, 3000, 100)) {
      ufslog("DPD2329-UFS: stage 4 refclk ACK timeout ctrl=0x%08x\n", readReg(ufs, kRefClkCtrl));
      return false;
    }
    IODelay(32);
    const uint64_t post = mtkSip(kSipRefClkNotification, 1, 1);
    ufslog("DPD2329-UFS: stage 4 refclk ok pre=0x%llx post=0x%llx ctrl=0x%08x\n",
           static_cast<unsigned long long>(pre), static_cast<unsigned long long>(post),
           readReg(ufs, kRefClkCtrl));
    if (post) {
      return false;
    }
    dpd2329_ufs_stage = 4;
    return true;
  }

  void readCaps() {
    const uint32_t cap = readReg(ufs, kCcap);
    const uint32_t ver = readReg(ufs, kVersion);
    const uint32_t hcs = readReg(ufs, kHcs);
    const uint32_t hw = readReg(ufs, kMtkHwVer);
    dpd2329_ufs_hcap = cap;
    dpd2329_ufs_version = ver;
    dpd2329_ufs_hcs = hcs;
    nutrs = (cap & kCcapNutrs) + 1U;
    nutmrs = ((cap >> 16) & kCcapNutmrs) + 1U;
    ufslog("DPD2329-UFS: ver=0x%04x CCAP=0x%08x HCS=0x%08x HW=0x%08x nutrs=%u nutmrs=%u\n",
           ver, cap, hcs, hw, nutrs, nutmrs);
  }

  void pulseHostResets() {
    writeReg(pdn, 0x48, 4);
    writeReg(pdn, 0x48, 2);
    writeReg(pdn, 0x48, 1);
    dmaBarrier();
    IODelay(100);
    writeReg(pdn, 0x4C, 1);
    writeReg(pdn, 0x4C, 2);
    writeReg(pdn, 0x4C, 4);
    dmaBarrier();
  }

  bool resetDevHost() {
    writeReg(ufs, kHce, 0);
    dmaBarrier();
    if (!waitMask(ufs, kHce, 1, 0, 100000, 100)) {
      ufslog("DPD2329-UFS: stage 5 HBA stop timeout HCE=0x%08x\n", readReg(ufs, kHce));
      return false;
    }
    const uint64_t lo = mtkSip(kSipDeviceReset, 0, 0);
    IODelay(10);
    const uint64_t hi = mtkSip(kSipDeviceReset, 1, 0);
    IOSleep(100);
    pulseHostResets();
    dpd2329_ufs_stage = 5;
    ufslog("DPD2329-UFS: stage 5 resets done (lo=0x%llx hi=0x%llx)\n",
           static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi));
    return true;
  }

  bool allocHostMem() {
    if (nutrs < 2 || nutrs > 32 || nutmrs < 1 || nutmrs > 8) {
      return false;
    }
    hostBytes = (kUcdOffset + nutrs * kUcdStride + 4095U) & ~4095U;
    hostMem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        hostBytes, 4096);
    dataMem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kDataBytes, 4096);
    if (!hostMem || !dataMem) {
      return false;
    }
    IOByteCount hl = 0, dl = 0;
    hostPhys = hostMem->getPhysicalSegment(0, &hl);
    dataPhys = dataMem->getPhysicalSegment(0, &dl);
    hostPtr = static_cast<uint8_t *>(hostMem->getBytesNoCopy());
    dataPtr = static_cast<uint8_t *>(dataMem->getBytesNoCopy());
    if (!hostPtr || !dataPtr || !hostPhys || !dataPhys ||
        hl < hostBytes || dl < kDataBytes || (hostPhys & 4095U) || (dataPhys & 4095U)) {
      return false;
    }
    if (!(dpd2329_ufs_hcap & kCcapDma64) &&
        (hostPhys + hostBytes > 0x100000000ULL || dataPhys + kDataBytes > 0x100000000ULL)) {
      ufslog("DPD2329-UFS: CCAP lacks DMA64 but buffers > 4 GiB\n");
      return false;
    }
    bzero(hostPtr, hostBytes);
    bzero(dataPtr, kDataBytes);
    for (unsigned tag = 0; tag < nutrs; ++tag) {
      uint32_t *w = reinterpret_cast<uint32_t *>(utrdAt(tag));
      const uint64_t ucd = ucdPhys(tag);
      w[0] = 0; w[1] = 0; w[2] = kOcsInvalid; w[3] = 0;
      w[4] = static_cast<uint32_t>(ucd);
      w[5] = static_cast<uint32_t>(ucd >> 32);
      w[6] = kUpiuSizeDwords | (kUpiuOffsetDwords << 16);
      w[7] = kPrdOffsetDwords << 16;
    }
    cleanDcache(hostPtr, hostBytes);
    cleanDcache(dataPtr, kDataBytes);
    return true;
  }

  bool enableHce() {
    for (unsigned i = 0; i < 3; ++i) {
      if (readReg(ufs, kHce) & 1U) {
        writeReg(ufs, kHce, 0);
        dmaBarrier();
        if (!waitMask(ufs, kHce, 1, 0, 100000, 1000)) {
          continue;
        }
      }
      pulseHostResets();
      writeReg(ufs, kXoufsCtrl, readReg(ufs, kXoufsCtrl) | kXoufsCtrlHcePre);
      writeReg(ufs, 0x160, (readReg(ufs, 0x160) & ~(0x7FFFU << 8)) | 0x453000U);
      writeReg(ufs, kIs, 0xFFFFFFFFU);
      writeReg(ufs, kHce, 1);
      dmaBarrier();
      IODelay(600);
      if (waitMask(ufs, kHce, 1, 1, 50000, 1000)) {
        writeReg(ufs, kIe, kUicMask);
        dmaBarrier();
        return true;
      }
    }
    return false;
  }

  bool linkUp() {
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
      if (attempt > 0 && !enableHce()) {
        return false;
      }
      uint32_t ver = 0, sp = 0, omc = 0;
      if (!dmeGet(kPaLocalVerInfo, 0, &ver) ||
          !dmeSet(kVsUniProPowerDownControl, 0, 0) ||
          !dmeSet(kPaLocalTxLccEnable, 0, 0) ||
          !dmeGet(kVsSavePowerControl, 0, &sp) ||
          !dmeSet(kVsSavePowerControl, 0, sp & ~(1U << 6)) ||
          !dmeGet(0xD09E, 0, &omc) ||
          !dmeSet(0xD09E, 0, omc | 0x10U)) {
        ufslog("DPD2329-UFS: pre-link DME failed attempt %u\n", attempt + 1);
        continue;
      }
      uint32_t r = 0xFF;
      const bool ok = uicCmd(kUicLinkStartup, 0, 0, 0, &r, nullptr);
      const uint32_t hcs = readReg(ufs, kHcs);
      dpd2329_ufs_hcs = hcs;
      ufslog("DPD2329-UFS: link attempt %u ok=%d r=0x%02x HCS=0x%08x\n",
             attempt + 1, ok ? 1 : 0, r, hcs);
      if (ok && r == 0 && (hcs & kHcsDevicePresent)) {
        if (dmeGet(kVsSavePowerControl, 0, &sp)) {
          (void)dmeSet(kVsSavePowerControl, 0, sp | (1U << 0) | (1U << 2) | (1U << 3));
        }
        uint32_t dc = 0;
        if (dmeGet(kVsDebugClockEnable, 0, &dc)) {
          (void)dmeSet(kVsDebugClockEnable, 0, dc & ~(1U << 5));
        }
        (void)readReg(ufs, kUecpa);
        const uint64_t utmrPhys = hostPhys + kUtmrOffset;
        writeReg(ufs, kUtrlBaseLo, static_cast<uint32_t>(hostPhys));
        writeReg(ufs, kUtrlBaseHi, static_cast<uint32_t>(hostPhys >> 32));
        writeReg(ufs, kUtmrBaseLo, static_cast<uint32_t>(utmrPhys));
        writeReg(ufs, kUtmrBaseHi, static_cast<uint32_t>(utmrPhys >> 32));
        dmaBarrier();
        if (!waitMask(ufs, kHcs, kHcsListsReady, kHcsListsReady, 100000, 100)) {
          return false;
        }
        writeReg(ufs, kUtmrRunStop, 1);
        writeReg(ufs, kUtrlRunStop, 1);
        dmaBarrier();
        utpReady = true;
        dpd2329_ufs_stage = 7;
        ufslog("DPD2329-UFS: stage 7 link up + UTP operational\n");
        return true;
      }
    }
    return false;
  }

  bool runUtp(unsigned tag, uint32_t cmdType, uint32_t dir, uint32_t prdBytes,
              uint32_t timeoutMs, uint32_t *ocs) {
    if (!utpReady || tag >= nutrs || prdBytes > kDataBytes) {
      return false;
    }
    uint8_t *utrd = utrdAt(tag);
    uint8_t *ucd = ucdAt(tag);
    uint32_t *w = reinterpret_cast<uint32_t *>(utrd);
    w[0] = (cmdType << 28) | dir | kUtpReqDescIntCmd;
    w[1] = 0;
    w[2] = kOcsInvalid;
    w[3] = 0;
    w[4] = static_cast<uint32_t>(ucdPhys(tag));
    w[5] = static_cast<uint32_t>(ucdPhys(tag) >> 32);
    w[6] = kUpiuSizeDwords | (kUpiuOffsetDwords << 16);
    w[7] = (prdBytes ? 1U : 0U) | (kPrdOffsetDwords << 16);
    if (prdBytes) {
      uint32_t *prd = reinterpret_cast<uint32_t *>(ucd + kUcdPrdOffset);
      prd[0] = static_cast<uint32_t>(dataPhys);
      prd[1] = static_cast<uint32_t>(dataPhys >> 32);
      prd[2] = 0;
      prd[3] = prdBytes - 1U;
    }
    cleanDcache(utrd, kTrdSize);
    cleanDcache(ucd, kUcdDirtyBytes);
    if (prdBytes) {
      cleanDcache(dataPtr, prdBytes);
    }
    writeReg(ufs, kIs, kIsUtpComplete);
    dmaBarrier();
    writeReg(ufs, kUtrlDoorbell, 1U << tag);
    dmaBarrier();

    const uint64_t deadline = deadlineAfterMs(timeoutMs);
    bool done = false;
    uint32_t fatal = 0;
    uint32_t ocsVal = kOcsInvalid;
    for (;;) {
      const uint32_t st = readReg(ufs, kIs);
      fatal = st & kIsFatalMask;
      invalidateDcache(utrd, kTrdSize);
      ocsVal = *reinterpret_cast<const volatile uint32_t *>(utrd + 8) & kOcsMask;
      if (ocsVal != kOcsInvalid) {
        done = true;
        break;
      }
      if (fatal || mach_absolute_time() >= deadline) {
        break;
      }
      __asm__ volatile("yield" ::: "memory");
    }
    invalidateDcache(utrd, kTrdSize);
    invalidateDcache(ucd, kUcdDirtyBytes);
    if (prdBytes) {
      invalidateDcache(dataPtr, prdBytes);
    }
    if (done) {
      writeReg(ufs, kIs, kIsUtpComplete);
    }
    drainUic();
    ocsVal = *reinterpret_cast<const volatile uint32_t *>(utrd + 8) & kOcsMask;
    if (ocs) *ocs = ocsVal;
    if (fatal || !done) {
      dpd2329_ufs_errors = dpd2329_ufs_errors + 1;
      utpReady = false;
      ufslog("DPD2329-UFS: UTP tag %u failed done=%d fatal=0x%08x ocs=0x%x IS=0x%08x\n",
             tag, done ? 1 : 0, fatal, ocsVal, readReg(ufs, kIs));
      return false;
    }
    return true;
  }

  bool sendNop() {
    const unsigned tag = nutrs - 1;
    uint8_t *ucd = ucdAt(tag);
    bzero(ucd, kUcdPayload);
    ucd[0] = kUpiuNopOut;
    ucd[3] = static_cast<uint8_t>(tag);
    uint32_t ocs = kOcsInvalid;
    if (!runUtp(tag, utpCmdType(true), kUtpNoData, 0, 50, &ocs) || ocs != 0) {
      return false;
    }
    const uint8_t *rsp = ucd + kUpiuResponseOffset;
    return rsp[0] == kUpiuNopIn && rsp[6] == 0;
  }

  bool sendQuery(bool write, uint8_t op, uint8_t idn, uint8_t idx, uint8_t sel,
                 uint16_t len, uint32_t val, uint32_t *outVal,
                 uint8_t *desc, uint32_t descMax, uint32_t *descLen) {
    const unsigned tag = nutrs - 1;
    uint8_t *ucd = ucdAt(tag);
    bzero(ucd, kUcdPayload);
    ucd[0] = kUpiuQueryRequest;
    ucd[3] = static_cast<uint8_t>(tag);
    ucd[5] = static_cast<uint8_t>(write ? kUpiuQueryFuncWrite : kUpiuQueryFuncRead);
    ucd[12] = op;
    ucd[13] = idn;
    ucd[14] = idx;
    ucd[15] = sel;
    ucd[18] = static_cast<uint8_t>(len >> 8);
    ucd[19] = static_cast<uint8_t>(len);
    if (write) putBe32(ucd + 20, val);
    uint32_t ocs = kOcsInvalid;
    if (!runUtp(tag, utpCmdType(true), kUtpNoData, 0, 1500, &ocs) || ocs != 0) {
      return false;
    }
    const uint8_t *rsp = ucd + kUpiuResponseOffset;
    if (rsp[0] != kUpiuQueryResponse || rsp[6] != 0) {
      return false;
    }
    if (outVal) *outVal = getBe32(rsp + 20);
    if (desc && descLen) {
      const uint32_t sl = (static_cast<uint32_t>(rsp[10]) << 8) | rsp[11];
      if (sl > descMax || sl > (512U - kUpiuResponseHeader)) {
        return false;
      }
      memcpy(desc, rsp + kUpiuResponseHeader, sl);
      *descLen = sl;
    }
    return true;
  }

  bool readDesc(uint8_t idn, uint8_t idx, uint8_t *out, uint32_t max, uint32_t *len) {
    for (unsigned i = 0; i < 3; ++i) {
      if (sendQuery(false, kQueryReadDesc, idn, idx, 0, 0x00FF, 0, nullptr, out, max, len)) {
        return true;
      }
    }
    return false;
  }

  bool readDescriptors() {
    bool nop = false;
    for (unsigned i = 0; i < 10; ++i) {
      if (sendNop()) { nop = true; break; }
      IODelay(1000);
    }
    if (!nop) {
      ufslog("DPD2329-UFS: NOP failed\n");
      return false;
    }
    bool setOk = false;
    for (unsigned i = 0; i < 3; ++i) {
      if (sendQuery(true, kQuerySetFlag, kFlagDeviceInit, 0, 0, 0, 0, nullptr, nullptr, 0, nullptr)) {
        setOk = true;
        break;
      }
    }
    if (!setOk) return false;
    const uint64_t dl = deadlineAfterMs(1500);
    bool cleared = false;
    for (;;) {
      uint32_t fv = 0;
      if (!sendQuery(false, kQueryReadFlag, kFlagDeviceInit, 0, 0, 0, 0, &fv, nullptr, 0, nullptr)) {
        return false;
      }
      if ((fv & 0xFFU) == 0) { cleared = true; break; }
      if (mach_absolute_time() >= dl) break;
      IOSleep(10);
    }
    if (!cleared) return false;

    uint8_t dev[0x100] = {};
    uint8_t unit[0x100] = {};
    uint32_t devLen = 0, unitLen = 0;
    if (!readDesc(kDescDevice, 0, dev, sizeof(dev), &devLen) || devLen < 0x1A) return false;
    if (!readDesc(kDescUnit, kUserLun, unit, sizeof(unit), &unitLen) || unitLen < 0x13) return false;
    if (unit[kUnitDescType] != kDescUnit || unit[kUnitDescIndex] != kUserLun ||
        unit[kUnitDescEnable] == 0 || unit[kUnitDescBootLun] != 0) {
      ufslog("DPD2329-UFS: invalid LU%u descriptor\n", kUserLun);
      return false;
    }
    const uint8_t exp = unit[kUnitDescBlockSize];
    const uint64_t blocks = getBe64(unit + kUnitDescBlockCount);
    if (exp < 9 || exp > 20 || blocks == 0) return false;
    blockSize = 1U << exp;
    capacityBlocks = blocks;
    writeReg(ufs, kAhit, 0);
    dmaBarrier();
    dpd2329_ufs_stage = 8;
    ufslog("DPD2329-UFS: stage 8 spec=0x%04x manf=0x%04x numLU=%u LU%u bs=%u blocks=%llu wp=%u qd=%u\n",
           getBe16(dev + kDeviceDescSpecVersion), getBe16(dev + kDeviceDescManufacturer),
           dev[kDeviceDescNumLu], kUserLun, blockSize,
           static_cast<unsigned long long>(capacityBlocks),
           unit[kUnitDescWriteProtect], unit[kUnitDescQueueDepth]);
    return true;
  }

  bool readBlocksLocked(uint64_t lba, uint32_t blocks, void *out) {
    lastSenseKey = 0xFF;
    if (!utpReady || !blockSize || blocks == 0 || blocks > 0xFFFFU) return false;
    if (lba > 0xFFFFFFFFULL || blocks - 1ULL > 0xFFFFFFFFULL - lba) return false;
    if (lba >= capacityBlocks || blocks > capacityBlocks - lba) return false;
    const uint64_t bytes64 = static_cast<uint64_t>(blocks) * blockSize;
    if (bytes64 == 0 || bytes64 > kDataBytes || bytes64 > 0xFFFFFFFFULL) return false;
    const uint32_t bytes = static_cast<uint32_t>(bytes64);

    const unsigned tag = 0;
    uint8_t *ucd = ucdAt(tag);
    bzero(ucd, kUcdPayload);
    ucd[0] = kUpiuCommand;
    ucd[1] = kUpiuCmdFlagsRead;
    ucd[2] = kUserLun;
    ucd[3] = static_cast<uint8_t>(tag);
    putBe32(ucd + 12, bytes);
    uint8_t *cdb = ucd + 16;
    cdb[0] = 0x28;  // READ(10)
    cdb[2] = static_cast<uint8_t>(lba >> 24);
    cdb[3] = static_cast<uint8_t>(lba >> 16);
    cdb[4] = static_cast<uint8_t>(lba >> 8);
    cdb[5] = static_cast<uint8_t>(lba);
    cdb[7] = static_cast<uint8_t>(blocks >> 8);
    cdb[8] = static_cast<uint8_t>(blocks);

    uint32_t ocs = kOcsInvalid;
    if (!runUtp(tag, utpCmdType(false), kUtpDeviceToHost, bytes, 5000, &ocs) || ocs != 0) {
      return false;
    }
    const uint8_t *rsp = ucd + kUpiuResponseOffset;
    if (rsp[0] != 0x21 || rsp[2] != kUserLun || rsp[3] != tag || rsp[6] != 0 || rsp[7] != 0) {
      const uint32_t senseLen = getBe16(rsp + 32);
      uint8_t key = 0xFF, asc = 0xFF, ascq = 0xFF;
      if (senseLen >= 4 && senseLen <= 18) {
        const uint8_t *s = rsp + 34;
        const uint8_t code = s[0] & 0x7FU;
        if ((code == 0x70 || code == 0x71) && senseLen >= 14) {
          key = s[2] & 0x0FU; asc = s[12]; ascq = s[13];
        } else if ((code == 0x72 || code == 0x73) && senseLen >= 4) {
          key = s[1] & 0x0FU; asc = s[2]; ascq = s[3];
        }
        lastSenseKey = key;
      }
      dpd2329_ufs_errors = dpd2329_ufs_errors + 1;
      ufslog("DPD2329-UFS: READ(10) lba=%llu blocks=%u rsp=%02x scsi=%02x sense=%02x/%02x/%02x (len=%u)\n",
             static_cast<unsigned long long>(lba), blocks, rsp[6], rsp[7], key, asc, ascq, senseLen);
      return false;
    }
    if (out) {
      memmove(out, dataPtr, bytes);
    }
    dpd2329_ufs_reads = dpd2329_ufs_reads + 1;
    return true;
  }

  bool writeBlocksLocked(uint64_t lba, uint32_t blocks, const void *in) {
    lastSenseKey = 0xFF;
    // Triple hard safety fence: ONLY the verified Data window inside sdc94 is ever writable.
    if (!dataWritableVerified || !utpReady || !blockSize || !in || blocks == 0 || blocks > 0xFFFFU) {
      return false;
    }
    if (lba < dataFirstLba || lba > dataLastLba || blocks > dataLastLba - lba + 1ULL) {
      ufslog("DPD2329-UFS: WRITE REFUSED lba=%llu+%u outside Data [%llu..%llu]\n",
             static_cast<unsigned long long>(lba), blocks,
             static_cast<unsigned long long>(dataFirstLba),
             static_cast<unsigned long long>(dataLastLba));
      return false;
    }
    if (lba <= kTargetFirstLba || lba > kTargetLastLba || blocks > kTargetLastLba - lba + 1ULL) {
      return false;
    }
    if (lba > 0xFFFFFFFFULL || blocks - 1ULL > 0xFFFFFFFFULL - lba) {
      return false;
    }
    const uint64_t bytes64 = static_cast<uint64_t>(blocks) * blockSize;
    if (bytes64 == 0 || bytes64 > kDataBytes || bytes64 > 0xFFFFFFFFULL) {
      return false;
    }
    const uint32_t bytes = static_cast<uint32_t>(bytes64);
    if (in != dataPtr) {
      memmove(dataPtr, in, bytes);
    }

    const uint32_t wseq = dpd2329_ufs_writes + 1;
    if (wseq <= 16 && &dpd2329_pstore_puts) {
      char wb[96];
      snprintf(wb, sizeof(wb), "DPD2329-W#%u IN lba=%llu+%u\n",
               wseq, static_cast<unsigned long long>(lba), blocks);
      dpd2329_pstore_puts(wb);
    }

    const unsigned tag = 0;
    uint8_t *ucd = ucdAt(tag);
    bzero(ucd, kUcdPayload);
    ucd[0] = kUpiuCommand;
    ucd[1] = kUpiuCmdFlagsWrite;
    ucd[2] = kUserLun;
    ucd[3] = static_cast<uint8_t>(tag);
    putBe32(ucd + 12, bytes);
    uint8_t *cdb = ucd + 16;
    cdb[0] = 0x2A;  // WRITE(10)
    cdb[2] = static_cast<uint8_t>(lba >> 24);
    cdb[3] = static_cast<uint8_t>(lba >> 16);
    cdb[4] = static_cast<uint8_t>(lba >> 8);
    cdb[5] = static_cast<uint8_t>(lba);
    cdb[7] = static_cast<uint8_t>(blocks >> 8);
    cdb[8] = static_cast<uint8_t>(blocks);

    uint32_t ocs = kOcsInvalid;
    const bool utpOk = runUtp(tag, utpCmdType(false), kUtpHostToDevice, bytes, 5000, &ocs);
    if (!utpOk || ocs != 0) {
      if (&dpd2329_pstore_puts) {
        char eb[96];
        snprintf(eb, sizeof(eb), "DPD2329-W#%u UTP_FAIL ok=%d ocs=0x%x\n",
                 wseq, utpOk ? 1 : 0, ocs);
        dpd2329_pstore_puts(eb);
      }
      return false;
    }
    const uint8_t *rsp = ucd + kUpiuResponseOffset;
    if (rsp[0] != 0x21 || rsp[2] != kUserLun || rsp[3] != tag || rsp[6] != 0 || rsp[7] != 0) {
      dpd2329_ufs_errors = dpd2329_ufs_errors + 1;
      if (&dpd2329_pstore_puts) {
        char eb[128];
        snprintf(eb, sizeof(eb), "DPD2329-W#%u RSP_ERR lba=%llu+%u rsp=%02x scsi=%02x\n",
                 wseq, static_cast<unsigned long long>(lba), blocks, rsp[6], rsp[7]);
        dpd2329_pstore_puts(eb);
      }
      return false;
    }
    dpd2329_ufs_writes = dpd2329_ufs_writes + 1;
    if (wseq <= 16 && &dpd2329_pstore_puts) {
      char wb[96];
      snprintf(wb, sizeof(wb), "DPD2329-W#%u OK\n", wseq);
      dpd2329_pstore_puts(wb);
    }
    return true;
  }

  bool readBlocks(uint64_t lba, uint32_t blocks, void *out) {
    IOLockLock(utpGate);
    const bool ok = readBlocksLocked(lba, blocks, out);
    IOLockUnlock(utpGate);
    return ok;
  }

  bool discoverShngroot() {
    static uint8_t gpt[4096];
    static uint8_t entries[65536];
    static uint8_t manifest[4096];
    static uint8_t probe[4096];

    if (blockSize != 4096 || capacityBlocks <= kTargetLastLba) {
      ufslog("DPD2329-UFS: bad LU2 geometry bs=%u blocks=%llu\n",
             blockSize, static_cast<unsigned long long>(capacityBlocks));
      return false;
    }
    bool gptOk = false;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
      if (readBlocks(1, 1, gpt)) {
        gptOk = true;
        break;
      }
      if (lastSenseKey != 0x06) {
        break;
      }
      ufslog("DPD2329-UFS: LU%u UNIT ATTENTION cleared, retrying GPT read (%u/3)\n",
             kUserLun, attempt + 1);
      IOSleep(20);
    }
    if (!gptOk || memcmp(gpt, "EFI PART", 8) != 0) {
      ufslog("DPD2329-UFS: primary GPT unreadable (ok=%d)\n", gptOk ? 1 : 0);
      return false;
    }
    dpd2329_ufs_stage = 9;
    ufslog("DPD2329-UFS: stage 9 primary GPT read ok\n");

    const uint32_t hdrBytes = getLe32(gpt + 12);
    const uint32_t hdrCrc = getLe32(gpt + 16);
    const uint64_t entLba = getLe64(gpt + 72);
    const uint32_t entCount = getLe32(gpt + 80);
    const uint32_t entBytes = getLe32(gpt + 84);
    const uint32_t entCrc = getLe32(gpt + 88);
    if (hdrBytes < 92 || hdrBytes > 512 || entBytes < 128 || entBytes > 512 ||
        entCount == 0 || entCount > sizeof(entries) / entBytes ||
        entLba < 2 || entLba >= kTargetFirstLba) {
      ufslog("DPD2329-UFS: GPT geometry rejected\n");
      return false;
    }
    putLe32(gpt + 16, 0);
    const uint32_t gotHdrCrc = gptCrc32(gpt, hdrBytes);
    putLe32(gpt + 16, hdrCrc);
    if (gotHdrCrc != hdrCrc) {
      ufslog("DPD2329-UFS: GPT header CRC mismatch\n");
      return false;
    }
    const uint32_t entTotal = entCount * entBytes;
    const uint32_t entBlocks = (entTotal + 4095U) / 4096U;
    if (!readBlocks(entLba, entBlocks, entries) || gptCrc32(entries, entTotal) != entCrc) {
      ufslog("DPD2329-UFS: GPT entries CRC mismatch\n");
      return false;
    }
    bool foundPart = false;
    for (uint32_t i = 0; i < entCount; ++i) {
      const uint8_t *e = entries + static_cast<uint64_t>(i) * entBytes;
      if (!nameEqualsAscii(e + 56, "ubuntu") && !nameEqualsAscii(e + 56, "unixnu")) {
        continue;
      }
      const uint64_t first = getLe64(e + 32);
      const uint64_t last = getLe64(e + 40);
      ufslog("DPD2329-UFS: GPT entry %u lba=%llu..%llu\n",
             i + 1, static_cast<unsigned long long>(first), static_cast<unsigned long long>(last));
      if (first != kTargetFirstLba || last != kTargetLastLba || foundPart) {
        ufslog("DPD2329-UFS: target partition bounds mismatch\n");
        return false;
      }
      foundPart = true;
    }
    if (!foundPart) {
      ufslog("DPD2329-UFS: no ubuntu/unixnu GPT entry found\n");
      return false;
    }

    const uint64_t partBytes = (kTargetLastLba - kTargetFirstLba + 1ULL) * 4096ULL;
    if (!readBlocks(kTargetFirstLba, 1, manifest)) {
      ufslog("DPD2329-UFS: SHNGROOT manifest unreadable\n");
      return false;
    }
    const uint32_t ver = getLe32(manifest + 8);
    if (memcmp(manifest, "SHNGROOT", 8) != 0 || (ver != 1 && ver != 2)) {
      ufslog("DPD2329-UFS: no SHNGROOT v1/v2 manifest (%02x %02x %02x %02x ver=%u)\n",
             manifest[0], manifest[1], manifest[2], manifest[3], ver);
      return false;
    }
    uint8_t digest[32];
    computeSha256(manifest, 4064, digest);
    if (memcmp(digest, manifest + 4064, 32) != 0) {
      ufslog("DPD2329-UFS: SHNGROOT SHA-256 mismatch\n");
      return false;
    }
    const uint32_t count = getLe32(manifest + 12);
    if (count == 0 || 24 + count * 128U > 4064U) {
      ufslog("DPD2329-UFS: SHNGROOT count %u rejected\n", count);
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      const uint8_t *e = manifest + 24 + 128U * i;
      char name[33];
      memcpy(name, e, 32);
      name[32] = 0;
      const uint64_t off = getLe64(e + 32);
      const uint64_t sz = getLe64(e + 40);
      const uint32_t flags = getLe32(e + 52);
      ufslog("DPD2329-UFS: manifest '%s' off=0x%llx sz=0x%llx flags=%u\n",
             name, static_cast<unsigned long long>(off),
             static_cast<unsigned long long>(sz), flags);
      if ((off % 4096ULL) || (sz % 4096ULL) || sz == 0 || off < 4096ULL ||
          off > partBytes || sz > partBytes - off) {
        continue;
      }
      for (WindowInfo &w : windows) {
        if (strcmp(name, w.name) != 0 || w.valid) {
          continue;
        }
        const uint32_t reqFlag = w.writable ? 2U : 1U;
        if (!(flags & reqFlag)) {
          ufslog("DPD2329-UFS: %s rejected flags=%u (want %u)\n", w.name, flags, reqFlag);
          continue;
        }
        const uint64_t lba = kTargetFirstLba + off / 4096ULL;
        if (!readBlocks(lba, 1, probe) || memcmp(probe + 0x20, "NXSB", 4) != 0 ||
            getLe32(probe + 0x24) != 4096U) {
          ufslog("DPD2329-UFS: %s at lba %llu is not 4K APFS (NXSB)\n",
                 w.name, static_cast<unsigned long long>(lba));
          continue;
        }
        const uint64_t nxBlocks = getLe64(probe + 0x28);
        if (nxBlocks == 0 || nxBlocks > sz / 4096ULL) {
          ufslog("DPD2329-UFS: %s NXSB block count %llu exceeds region\n",
                 w.name, static_cast<unsigned long long>(nxBlocks));
          continue;
        }
        w.valid = true;
        w.baseLba = lba;
        w.blocks = nxBlocks;
        if (w.writable) {
          dataFirstLba = lba;
          dataLastLba = lba + nxBlocks - 1ULL;
          dataWritableVerified = true;
        }
        ufslog("DPD2329-UFS: verified %s APFS (%s) lba=%llu blocks=%llu (%llu MiB)\n",
               w.name, w.writable ? "RW" : "RO",
               static_cast<unsigned long long>(w.baseLba),
               static_cast<unsigned long long>(w.blocks),
               static_cast<unsigned long long>((w.blocks * 4096ULL) >> 20));
      }
    }
    return windows[0].valid;
  }

  bool gearUpHighSpeed() {
    uint32_t reqGear = 3;
    PE_parse_boot_argn("dpd2329-hs", &reqGear, sizeof(reqGear));
    if (reqGear == 0) {
      ufslog("DPD2329-UFS: HS disabled by dpd2329-hs=0 (staying at PWM)\n");
      return true;
    }
    uint32_t maxRx = 0, connTx = 1, connRx = 1, curMode = 0;
    (void)dmeGet(kPaMaxRxHsGear, 0, &maxRx);
    (void)dmeGet(kPaConnectedTxDataLanes, 0, &connTx);
    (void)dmeGet(kPaConnectedRxDataLanes, 0, &connRx);
    (void)dmeGet(kPaPowerMode, 0, &curMode);
    uint32_t lanes = (connTx < connRx) ? connTx : connRx;
    if (lanes == 0) lanes = 1;
    if (lanes > 2) lanes = 2;
    uint32_t topGear = reqGear;
    if (maxRx > 0 && topGear > maxRx) topGear = maxRx;
    if (topGear > 3) topGear = 3;
    ufslog("DPD2329-UFS: HS probe cur=0x%x maxRx=%u conn=%u/%u lanes=%u req=%u top=%u\n",
           curMode, maxRx, connTx, connRx, lanes, reqGear, topGear);

    for (uint32_t gear = topGear; gear >= 1; --gear) {
      for (uint32_t series = 2; series >= 1; --series) {
        (void)dmeSet(kPaRxGear, 0, gear);
        (void)dmeSet(kPaActiveRxDataLanes, 0, lanes);
        (void)dmeSet(kPaRxTermination, 0, 1);
        (void)dmeSet(kPaTxGear, 0, gear);
        (void)dmeSet(kPaActiveTxDataLanes, 0, lanes);
        (void)dmeSet(kPaTxTermination, 0, 1);
        (void)dmeSet(kPaHsSeries, 0, series);
        (void)dmeSet(kPaTxHsAdaptType, 0, 3);  // PA_NO_ADAPT
        (void)dmeSet(kPaPowerModeUserData0 + 0, 0, kDlFc0ProtectionTimeout);
        (void)dmeSet(kPaPowerModeUserData0 + 1, 0, kDlTc0ReplayTimeout);
        (void)dmeSet(kPaPowerModeUserData0 + 2, 0, kDlAfc0ReqTimeout);
        (void)dmeSet(kPaPowerModeUserData0 + 3, 0, kDlFc0ProtectionTimeout);
        (void)dmeSet(kPaPowerModeUserData0 + 4, 0, kDlTc0ReplayTimeout);
        (void)dmeSet(kPaPowerModeUserData0 + 5, 0, kDlAfc0ReqTimeout);
        (void)dmeSet(kDmeLocalFc0ProtectionTimeout, 0, kDlFc0ProtectionTimeout);
        (void)dmeSet(kDmeLocalTc0ReplayTimeout, 0, kDlTc0ReplayTimeout);
        (void)dmeSet(kDmeLocalAfc0ReqTimeout, 0, kDlAfc0ReqTimeout);

        const uint32_t mode = (kFastMode << 4) | kFastMode;
        uint32_t res = 0xFF;
        const bool ok = uicCmd(kUicDmeSet, static_cast<uint32_t>(kPaPowerMode) << 16, 0, mode, &res, nullptr);
        if (!ok || res != 0) {
          ufslog("DPD2329-UFS: HS-G%u Rate-%c DME_SET failed ok=%d res=0x%x\n",
                 gear, series == 2 ? 'B' : 'A', ok ? 1 : 0, res);
          continue;
        }
        const uint64_t dl = deadlineAfterMs(200);
        uint32_t upmcrs = 1;
        for (;;) {
          upmcrs = (readReg(ufs, kHcs) >> kHcsUpmcrsShift) & kHcsUpmcrsMask;
          if (upmcrs == kPwrOk || mach_absolute_time() >= dl) break;
          __asm__ volatile("yield" ::: "memory");
        }
        uint32_t now = 0;
        (void)dmeGet(kPaPowerMode, 0, &now);
        ufslog("DPD2329-UFS: HS-G%u Rate-%c lanes=%u UPMCRS=%u PA_PWRMODE=0x%x\n",
               gear, series == 2 ? 'B' : 'A', lanes, upmcrs, now);
        if (now == mode && (upmcrs == kPwrOk || upmcrs == 1)) {
          IOSleep(10);
          return true;
        }
      }
    }
    ufslog("DPD2329-UFS: HS gear-up unavailable, staying at PWM\n");
    return false;
  }

  bool bringUp() {
    utpGate = IOLockAlloc();
    if (!utpGate) return false;
    if (!mapAll()) return false;
    if (!enableClocks()) return false;
    if (!requestRefClk()) return false;
    readCaps();
    if (!resetDevHost()) return false;
    if (!allocHostMem()) return false;
    if (!enableHce()) return false;
    dpd2329_ufs_stage = 6;
    ufslog("DPD2329-UFS: stage 6 HCE=0x%08x HCS=0x%08x IE=0x%08x\n",
           readReg(ufs, kHce), readReg(ufs, kHcs), readReg(ufs, kIe));
    if (!linkUp()) return false;
    if (!readDescriptors()) return false;
    (void)gearUpHighSpeed();
    if (!discoverShngroot()) return false;
    return true;
  }
};

MtkUfsHost gHost;

constexpr const char *kApfsContentHint = "7C3457EF-0000-11AA-AA11-00306543ECAC";

}  // namespace

class NativeMtkUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeMtkUfsBlock)

  const char *fName = "OS";
  uint64_t fBaseLba = 0;
  uint64_t fBlocks = 0;
  bool fWritable = false;
  bool fOnline = false;
  char fProduct[32] = "DPD2329-UFS";

 public:
  void configureWindow(const char *name, uint64_t baseLba, uint64_t blocks, bool writable) {
    fName = name;
    fBaseLba = baseLba;
    fBlocks = blocks;
    fWritable = writable;
    snprintf(fProduct, sizeof(fProduct), "DPD2329-%s", name);
  }

  bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
    if (!IOBlockStorageDevice::start(provider)) {
      return false;
    }
    if (fBlocks == 0) {
      return false;
    }
    setProperty(kIOBlockStorageDeviceTypeKey, kIOBlockStorageDeviceTypeGeneric);
    setProperty("Physical Interconnect", "UFS");
    setProperty("Physical Interconnect Location", "Internal");
    fOnline = true;
    registerService();
    return true;
  }

  IOReturn doEjectMedia(void) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) APPLE_KEXT_OVERRIDE { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const APPLE_KEXT_OVERRIDE { return 0; }
  IOReturn doLockUnlockMedia(bool) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
  IOReturn doSynchronizeCache(void) APPLE_KEXT_OVERRIDE {
    const uint32_t n = __atomic_fetch_add(&dpd2329_io_syncs, 1, __ATOMIC_RELAXED) + 1;
    if (n <= 8 && &dpd2329_pstore_puts) {
      char sb[64];
      snprintf(sb, sizeof(sb), "DPD2329-SYNC#%u [%s]\n", n, fName);
      dpd2329_pstore_puts(sb);
    }
    return kIOReturnSuccess;
  }
  char *getVendorString(void) APPLE_KEXT_OVERRIDE { return const_cast<char *>("UniXNU"); }
  char *getProductString(void) APPLE_KEXT_OVERRIDE { return fProduct; }
  char *getRevisionString(void) APPLE_KEXT_OVERRIDE { return const_cast<char *>("3A"); }
  char *getAdditionalDeviceInfoString(void) APPLE_KEXT_OVERRIDE {
    return const_cast<char *>("MT6989 UFS");
  }
  IOReturn reportBlockSize(UInt64 *blockSize) APPLE_KEXT_OVERRIDE {
    if (!blockSize) return kIOReturnBadArgument;
    *blockSize = 4096ULL;
    return kIOReturnSuccess;
  }
  IOReturn reportEjectability(bool *isEjectable) APPLE_KEXT_OVERRIDE {
    if (!isEjectable) return kIOReturnBadArgument;
    *isEjectable = false;
    return kIOReturnSuccess;
  }
  IOReturn reportLockability(bool *isLockable) APPLE_KEXT_OVERRIDE {
    if (!isLockable) return kIOReturnBadArgument;
    *isLockable = false;
    return kIOReturnSuccess;
  }
  IOReturn reportMaxValidBlock(UInt64 *maxBlock) APPLE_KEXT_OVERRIDE {
    if (!maxBlock) return kIOReturnBadArgument;
    *maxBlock = fBlocks ? (fBlocks - 1ULL) : 0;
    return kIOReturnSuccess;
  }
  IOReturn reportMediaState(bool *mediaPresent, bool *changedState) APPLE_KEXT_OVERRIDE {
    if (!mediaPresent) return kIOReturnBadArgument;
    *mediaPresent = fOnline;
    if (changedState) *changedState = false;
    return kIOReturnSuccess;
  }
  IOReturn reportPollRequirements(bool *pollRequired, bool *pollIsExpensive) APPLE_KEXT_OVERRIDE {
    if (pollRequired) *pollRequired = false;
    if (pollIsExpensive) *pollIsExpensive = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *isRemovable) APPLE_KEXT_OVERRIDE {
    if (!isRemovable) return kIOReturnBadArgument;
    *isRemovable = false;
    return kIOReturnSuccess;
  }
  IOReturn reportWriteProtection(bool *isWriteProtected) APPLE_KEXT_OVERRIDE {
    if (!isWriteProtected) return kIOReturnBadArgument;
    *isWriteProtected = !fWritable;
    return kIOReturnSuccess;
  }
  IOReturn getWriteCacheState(bool *enabled) APPLE_KEXT_OVERRIDE {
    if (!enabled) return kIOReturnBadArgument;
    *enabled = false;
    return kIOReturnSuccess;
  }
  IOReturn setWriteCacheState(bool) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
  IOReturn doDiscard(UInt64 blk, UInt64 cnt) APPLE_KEXT_OVERRIDE {
    if (&dpd2329_pstore_puts) {
      char db[96];
      snprintf(db, sizeof(db), "DPD2329-DISCARD [%s] %llu+%llu\n",
               fName, static_cast<unsigned long long>(blk), static_cast<unsigned long long>(cnt));
      dpd2329_pstore_puts(db);
    }
    return kIOReturnNotWritable;
  }

  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                            IOStorageAttributes *,
                            IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE {
    if (!buffer || !completion || !completion->action || nblks == 0) {
      const uint32_t b = __atomic_fetch_add(&dpd2329_io_bad, 1, __ATOMIC_RELAXED) + 1;
      if (b <= 8 && &dpd2329_pstore_puts) {
        dpd2329_pstore_puts("DPD2329-BAD: null/zero\n");
      }
      return kIOReturnBadArgument;
    }
    if (!fOnline || !gHost.utpReady) {
      const uint32_t b = __atomic_fetch_add(&dpd2329_io_bad, 1, __ATOMIC_RELAXED) + 1;
      if (b <= 8 && &dpd2329_pstore_puts) {
        dpd2329_pstore_puts("DPD2329-BAD: notready\n");
      }
      return kIOReturnNotReady;
    }
    if (block >= fBlocks || nblks > fBlocks - block || nblks > 0xFFFFFFFFULL / 4096ULL ||
        buffer->getLength() < nblks * 4096ULL) {
      const uint32_t b = __atomic_fetch_add(&dpd2329_io_bad, 1, __ATOMIC_RELAXED) + 1;
      if (b <= 8 && &dpd2329_pstore_puts) {
        char bb[128];
        snprintf(bb, sizeof(bb), "DPD2329-BAD: range [%s] %llu+%llu len=%llu\n",
                 fName, static_cast<unsigned long long>(block),
                 static_cast<unsigned long long>(nblks),
                 static_cast<unsigned long long>(buffer->getLength()));
        dpd2329_pstore_puts(bb);
      }
      return kIOReturnBadArgument;
    }
    const uint32_t dirRaw = static_cast<uint32_t>(buffer->getDirection());
    const bool isWrite = (dirRaw == kIODirectionOut);
    if (isWrite && !fWritable) {
      __atomic_fetch_add(&dpd2329_io_bad, 1, __ATOMIC_RELAXED);
      return kIOReturnNotWritable;
    }
    if (!isWrite && dirRaw != kIODirectionIn) {
      const uint32_t b = __atomic_fetch_add(&dpd2329_io_bad, 1, __ATOMIC_RELAXED) + 1;
      if (b <= 8 && &dpd2329_pstore_puts) {
        char bb[96];
        snprintf(bb, sizeof(bb), "DPD2329-BAD: dir=%u [%s] %llu+%llu\n",
                 dirRaw, fName, static_cast<unsigned long long>(block),
                 static_cast<unsigned long long>(nblks));
        dpd2329_pstore_puts(bb);
      }
      return kIOReturnBadArgument;
    }
    __atomic_fetch_add(&dpd2329_io_active, 1, __ATOMIC_RELAXED);
    dpd2329_io_dir = isWrite ? 1U : 0U;
    dpd2329_io_stage = 1;
    const uint32_t req =
        __atomic_fetch_add(&dpd2329_ufs_block_requests, 1, __ATOMIC_RELAXED) + 1;
    dpd2329_ufs_last_win = fName;
    dpd2329_ufs_last_lba = block;
    dpd2329_ufs_last_blocks = static_cast<uint32_t>(nblks);
    __atomic_fetch_add(&dpd2329_ufs_bytes, nblks * 4096ULL, __ATOMIC_RELAXED);
    if (req <= 24) {
      ufslog("DPD2329-UFS: [%s] %s req=%u block=%llu nblks=%llu\n",
             fName, isWrite ? "W" : "R", req, static_cast<unsigned long long>(block),
             static_cast<unsigned long long>(nblks));
    }

    const uint64_t totalBytes = nblks * 4096ULL;
    const uint32_t maxBlocks = kDataBytes / 4096U;
    uint64_t done = 0;
    IOReturn result = kIOReturnSuccess;

    while (done < totalBytes) {
      const uint64_t remBlocks = (totalBytes - done) / 4096ULL;
      const uint32_t count = remBlocks > maxBlocks ? maxBlocks : static_cast<uint32_t>(remBlocks);
      const uint32_t chunk = count * 4096U;
      const uint64_t lba = fBaseLba + block + done / 4096ULL;

      dpd2329_io_stage = 2;
      IOLockLock(gHost.utpGate);
      bool ok = false;
      if (isWrite) {
        dpd2329_io_stage = 3;
        if (buffer->readBytes(done, gHost.dataPtr, chunk) == chunk) {
          dpd2329_io_stage = 4;
          ok = gHost.writeBlocksLocked(lba, count, gHost.dataPtr);
        } else {
          result = kIOReturnIOError;
        }
      } else {
        dpd2329_io_stage = 5;
        ok = gHost.readBlocksLocked(lba, count, nullptr);
        dpd2329_io_stage = 6;
        if (ok && buffer->writeBytes(done, gHost.dataPtr, chunk) != chunk) {
          ok = false;
          result = kIOReturnIOError;
        }
      }
      dpd2329_io_stage = 7;
      IOLockUnlock(gHost.utpGate);
      if (!ok) {
        if (result == kIOReturnSuccess) result = kIOReturnError;
        break;
      }
      done += chunk;
    }
    dpd2329_io_stage = 8;
    completion->action(completion->target, completion->parameter, result, done);
    dpd2329_io_stage = 9;
    __atomic_fetch_sub(&dpd2329_io_active, 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
  }

  uint64_t windowSizeBytes() const { return fBlocks * 4096ULL; }
  const char *windowName() const { return fName; }
  bool isWritable() const { return fWritable; }
};

OSDefineMetaClassAndStructors(NativeMtkUfsBlock, IOBlockStorageDevice)

namespace {

NativeMtkUfsBlock *gDevices[4] = {};

void markApfsMediaThread(void *, wait_result_t) {
  bool marked[4] = {false, false, false, false};
  for (unsigned attempt = 0; attempt < 50; ++attempt) {
    unsigned remaining = 0;
    for (unsigned i = 0; i < 4; ++i) {
      if (!gDevices[i] || marked[i]) continue;
      ++remaining;
      const uint64_t wantBytes = gDevices[i]->windowSizeBytes();
      OSDictionary *matching = IOService::serviceMatching("IOMedia");
      if (!matching) continue;
      OSIterator *it = IOService::getMatchingServices(matching);
      matching->release();
      if (!it) continue;
      while (OSObject *obj = it->getNextObject()) {
        IOService *media = OSDynamicCast(IOService, obj);
        if (!media) continue;
        IOService *drv = media->getProvider();
        IOService *dev = drv ? drv->getProvider() : nullptr;
        if (dev != gDevices[i]) continue;
        OSNumber *sz = OSDynamicCast(OSNumber, media->getProperty("Size"));
        if (!sz || sz->unsigned64BitValue() != wantBytes) continue;
        const OSSymbol *cat = OSSymbol::withCString("IOStorage");
        if (cat) {
          IOService *holder = media->copyClientWithCategory(cat);
          if (holder) {
            const char *cls = holder->getMetaClass() ? holder->getMetaClass()->getClassName() : "";
            if (strncmp(cls, "AppleAPFS", 9) == 0) {
              holder->release();
              cat->release();
              marked[i] = true;
              break;
            }
            holder->terminate(kIOServiceSynchronous);
            holder->release();
          }
          cat->release();
        }
        media->setProperty("Whole", kOSBooleanFalse);
        media->setProperty("Leaf", kOSBooleanTrue);
        media->setProperty("Content", "Apple_APFS_Container");
        media->setProperty("Content Hint", kApfsContentHint);
        media->setProperty("Read-Only", gDevices[i]->isWritable() ? kOSBooleanFalse : kOSBooleanTrue);
        media->setProperty("Writable", gDevices[i]->isWritable() ? kOSBooleanTrue : kOSBooleanFalse);
        media->registerService();
        marked[i] = true;
        ufslog("DPD2329-UFS: marked %s IOMedia (%llu bytes, %s) as Apple_APFS_Container\n",
               gDevices[i]->windowName(), static_cast<unsigned long long>(wantBytes),
               gDevices[i]->isWritable() ? "RW" : "RO");
        break;
      }
      it->release();
    }
    if (remaining == 0) {
      break;
    }
    IOSleep(200);
  }
}

}  // namespace

extern "C" bool dpd2329_ufs_bringup_and_publish(IOService *provider) {
  ufslog("DPD2329-UFS: starting MT6989 native UFS (read-only Phase 3A)\n");
  if (!gHost.bringUp()) {
    ufslog("DPD2329-UFS: bringUp stopped at stage %u\n", dpd2329_ufs_stage);
    return false;
  }
  unsigned published = 0;
  for (unsigned i = 0; i < 4; ++i) {
    if (!gHost.windows[i].valid) continue;
    NativeMtkUfsBlock *dev =
        OSDynamicCast(NativeMtkUfsBlock, OSMetaClass::allocClassWithName("NativeMtkUfsBlock"));
    if (!dev) {
      ufslog("DPD2329-UFS: alloc failed for %s\n", gHost.windows[i].name);
      continue;
    }
    dev->configureWindow(gHost.windows[i].name, gHost.windows[i].baseLba,
                         gHost.windows[i].blocks, gHost.windows[i].writable);
    if (!dev->init(nullptr) || !dev->attach(provider) || !dev->start(provider)) {
      ufslog("DPD2329-UFS: start failed for %s\n", gHost.windows[i].name);
      dev->release();
      continue;
    }
    gDevices[i] = dev;
    ++published;
    ufslog("DPD2329-UFS: published window %s (%s lba=%llu blocks=%llu)\n",
           gHost.windows[i].name, gHost.windows[i].writable ? "RW" : "RO",
           static_cast<unsigned long long>(gHost.windows[i].baseLba),
           static_cast<unsigned long long>(gHost.windows[i].blocks));
  }
  if (published == 0) {
    return false;
  }
  dpd2329_ufs_stage = 10;
  ufslog("DPD2329-UFS: stage 10 complete (%u window(s) published)\n", published);
  thread_t th = nullptr;
  if (kernel_thread_start(markApfsMediaThread, nullptr, &th) == KERN_SUCCESS) {
    thread_deallocate(th);
  }
  return true;
}

#include <IOKit/IOBSD.h>
#include <sys/param.h>
#include <sys/types.h>

namespace {
bool isPinnedReadOnlyUuid(const char *uuid) {
  static const char *const kPinned[3] = {
      "84581E99-85BE-4957-AC53-2947E887B3E4",  // OS (Macintosh HD)
      "6678E466-2F88-4C56-9408-DC7361BAA0BA",  // Cryptex1,SystemOS
      "F2AEA010-C8EB-4AF8-92A9-4B90781CD668",  // Cryptex1,AppOS
  };
  for (const char *p : kPinned) {
    if (strcmp(uuid, p) == 0) {
      return true;
    }
  }
  return false;
}

bool isPinnedAnyUuid(const char *uuid) {
  return isPinnedReadOnlyUuid(uuid) ||
         strcmp(uuid, "9B1E4C20-7D3A-4E81-A5B2-1234567890AB") == 0;  // persistent Data
}

bool chainReachesDpd2329Ufs(IOService *media) {
  unsigned depth = 0;
  for (IOService *cur = media; cur && depth < 64; cur = cur->getProvider(), ++depth) {
    for (NativeMtkUfsBlock *dev : gDevices) {
      if (dev && cur == dev) {
        return true;
      }
    }
  }
  return false;
}
}  // namespace

extern "C" int native_verified_block_root_authorized(dev_t device) {
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *props = OSDictionary::withCapacity(2);
  OSNumber *mjr = OSNumber::withNumber(static_cast<unsigned>(major(static_cast<uint32_t>(device))), 32);
  OSNumber *mnr = OSNumber::withNumber(static_cast<unsigned>(minor(static_cast<uint32_t>(device))), 32);
  bool ready = matching && props && mjr && mnr &&
               props->setObject(kIOBSDMajorKey, mjr) &&
               props->setObject(kIOBSDMinorKey, mnr) &&
               matching->setObject("IOPropertyMatch", props);
  OSSafeReleaseNULL(mnr);
  OSSafeReleaseNULL(mjr);
  OSSafeReleaseNULL(props);
  OSIterator *it = ready ? IOService::getMatchingServices(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!it) {
    return 0;
  }
  unsigned matches = 0;
  int authorized = 0;
  while (OSObject *obj = it->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, obj);
    if (!media) continue;
    if (++matches != 1) {
      authorized = 0;
      break;
    }
    OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
    if (uuid && uuid->getLength() == 36 &&
        isPinnedReadOnlyUuid(uuid->getCStringNoCopy()) &&
        chainReachesDpd2329Ufs(media)) {
      authorized = 1;
    }
  }
  it->release();
  return (matches == 1) ? authorized : 0;
}

extern "C" int native_verified_block_volume_device(const char *uuid, dev_t *device,
                                                   char *path, size_t size) {
  if (!uuid || !device || !path || size < 10 || strlen(uuid) != 36) {
    return 0;
  }
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *props = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  bool ready = matching && props && wanted &&
               props->setObject("UUID", wanted) &&
               matching->setObject("IOPropertyMatch", props);
  OSSafeReleaseNULL(wanted);
  OSSafeReleaseNULL(props);
  OSIterator *it = ready ? IOService::getMatchingServices(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!it) {
    return 0;
  }
  unsigned matches = 0;
  int ok = 0;
  dev_t cand = NODEV;
  char candPath[64] = {};
  while (OSObject *obj = it->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, obj);
    if (!media) continue;
    if (++matches != 1) {
      ok = 0;
      break;
    }
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!name || !mjr || !mnr || !name->getLength() ||
        name->getLength() >= sizeof(candPath) - 6 || name->getLength() >= size - 6) {
      continue;
    }
    cand = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
    if (!chainReachesDpd2329Ufs(media) || !isPinnedAnyUuid(uuid)) {
      continue;
    }
    snprintf(candPath, sizeof(candPath), "/dev/%s", name->getCStringNoCopy());
    ok = 1;
  }
  it->release();
  if (!ok || matches != 1) {
    return 0;
  }
  *device = cand;
  strlcpy(path, candPath, size);
  return 1;
}
