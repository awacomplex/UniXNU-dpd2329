// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Stage 2A full driver probe for vivo Pad3 Pro (DPD2329 / MT6989 / NT36532E):
//   - spi6@11016000 (mediatek,mt6989-spi, IPM/enhance_timing variant, pad-select=1, tickdly=2)
//   - pericfg_ao@11036000 (CLK_PERI_SPI6 = peraop_spi6_b)
//   - gpio@10005000 (GPIO 231..234 mode 2 = SPI6_CLK/CSB/MO/MI, GPIO 4 mode 0 = EINT4)
//   - Novatek NT36532E-cascade (id=0e0004326503, 40x60 THP, no_flash=1)
//
// Boot-args:
//   dpd2329-touch=1           dump GPIO, pericfg_ao, and spi6 registers to pstore
//   dpd2329-touch-pinmux=1    set GPIO 231..234 -> mode 2 before spi6 probe
//   dpd2329-touch-id=1        configure spi6 FIFO mode 0 and run nvt_identify()
//   dpd2329-touch-fw=1        load /chosen/nvt-fw, download FW, start scanning
//   dpd2329-touch-poll=1      poll THP frames & run NvtTouchCore after FW boot
//   dpd2329-touch-evbuf=ADDR  optional override for event_buf (e.g. 0x125800)
//   dpd2329-touch-sck=N       SPI_CFG2 SCK half-period ticks (default 64; 16=~3MHz)
//   dpd2329-touch-cg-off=N    optional pericfg_ao CG_CLR offset (requires cg-bit)
//   dpd2329-touch-cg-bit=B    bit index (0..31) to clear in pericfg_ao CG_CLR

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
extern void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));

// Shared seqlock state for Stage 2B IOHIDDevice consumer.
volatile uint32_t dpd2329_touch_seq = 0;
volatile uint32_t dpd2329_touch_count = 0;
volatile uint32_t dpd2329_touch_frames = 0;
volatile uint32_t dpd2329_touch_valid = 0;
volatile int dpd2329_touch_xs[12] = {};
volatile int dpd2329_touch_ys[12] = {};
volatile int dpd2329_touch_ids[12] = {};
volatile int dpd2329_touch_max_x = 30960;
volatile int dpd2329_touch_max_y = 20640;
}

namespace {

constexpr uint64_t kSpi6Base = 0x11016000ULL;
constexpr uint64_t kPeriAoBase = 0x11036000ULL;
constexpr uint64_t kGpioBase = 0x10005000ULL;
constexpr uint64_t kMmioWindow = 0x1000ULL;

constexpr uint32_t SPI_CFG0_REG = 0x0000;
constexpr uint32_t SPI_CFG1_REG = 0x0004;
constexpr uint32_t SPI_TX_DATA_REG = 0x0010;
constexpr uint32_t SPI_RX_DATA_REG = 0x0014;
constexpr uint32_t SPI_CMD_REG = 0x0018;
constexpr uint32_t SPI_STATUS0_REG = 0x001c;
constexpr uint32_t SPI_STATUS1_REG = 0x0020;
constexpr uint32_t SPI_PAD_SEL_REG = 0x0024;
constexpr uint32_t SPI_CFG2_REG = 0x0028;
constexpr uint32_t SPI_CFG3_IPM_REG = 0x0040;

constexpr uint32_t SPI_CMD_ACT = 1u << 0;
constexpr uint32_t SPI_CMD_RESUME = 1u << 1;
constexpr uint32_t SPI_CMD_RST = 1u << 2;
constexpr uint32_t SPI_CMD_PAUSE_EN = 1u << 4;
constexpr uint32_t SPI_CMD_TXMSBF = 1u << 12;
constexpr uint32_t SPI_CMD_RXMSBF = 1u << 13;
constexpr uint32_t SPI_CMD_FINISH_IE = 1u << 16;
constexpr uint32_t SPI_CMD_PAUSE_IE = 1u << 17;
constexpr uint32_t SPI_CMD_IPM_TICKDLY_SHIFT = 22;

constexpr size_t kFifoBytes = 32;

constexpr uint32_t GPIO_MODE0_REG = 0x0300;
constexpr uint32_t GPIO_MODE28_REG = 0x04c0;
constexpr uint32_t GPIO_MODE29_REG = 0x04d0;
constexpr uint32_t GPIO_DIR0_REG = 0x0000;
constexpr uint32_t GPIO_DIN0_REG = 0x0200;

static volatile uint32_t gStarted = 0;

static void ts_log(const char *s) {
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

static void delay_ms_cb(void *, unsigned ms) {
    if (ms > 0) {
        IOSleep(ms);
    }
}

struct MtkSpiCtx {
    uintptr_t spi;
    uint32_t sck_ticks;
    uint32_t timeouts;
    uint32_t idle_fallbacks;
};

static int mtk_spi_wait_done(MtkSpiCtx *ctx, uint32_t want_mask, size_t len, size_t off) {
    uint32_t st = 0, st1 = 0, cmd = 0;
    unsigned idle_streak = 0;
    for (unsigned i = 0; i < 400000; ++i) {
        st = rd32(ctx->spi, SPI_STATUS0_REG);
        if (st & want_mask) {
            return 0;
        }
        st1 = rd32(ctx->spi, SPI_STATUS1_REG);
        cmd = rd32(ctx->spi, SPI_CMD_REG);
        if ((st1 & 1u) && !(cmd & (SPI_CMD_ACT | SPI_CMD_RESUME))) {
            if (++idle_streak >= 64u) {
                ctx->idle_fallbacks++;
                return 0;
            }
        } else {
            idle_streak = 0;
        }
        if ((i & 0x3ffu) == 0x3ffu) {
            IODelay(1);
        }
    }
    ctx->timeouts++;
    if (ctx->timeouts <= 8) {
        char tmsg[192];
        snprintf(tmsg, sizeof(tmsg),
                 "DPD2329-TS-TO: #%u len=%u off=%u want=0x%x st0=%08x st1=%08x cmd=%08x cfg1=%08x\n",
                 ctx->timeouts, static_cast<unsigned>(len), static_cast<unsigned>(off), want_mask,
                 st, st1, cmd, rd32(ctx->spi, SPI_CFG1_REG));
        ts_log(tmsg);
    }
    return -1;
}

static void mtk_spi_hw_reset(MtkSpiCtx *ctx) {
    wr32(ctx->spi, SPI_CMD_REG, SPI_CMD_RST);
    IODelay(5);
    wr32(ctx->spi, SPI_CMD_REG, 0u);
    (void)rd32(ctx->spi, SPI_STATUS0_REG);
    (void)rd32(ctx->spi, SPI_STATUS1_REG);
}

static int mtk_spi_xfer_cb(void *vctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    auto *ctx = reinterpret_cast<MtkSpiCtx *>(vctx);
    if (!len || len > (64u * 1024u)) {
        return -1;
    }

    const uint32_t sck = ctx->sck_ticks ? ctx->sck_ticks : 64u;
    wr32(ctx->spi, SPI_CFG0_REG, (2u << 16) | 2u);
    wr32(ctx->spi, SPI_CFG2_REG, (sck << 16) | sck);
    wr32(ctx->spi, SPI_PAD_SEL_REG, 1u);
    wr32(ctx->spi, SPI_CFG3_IPM_REG, 0u);

    const uint32_t base_cmd = SPI_CMD_TXMSBF | SPI_CMD_RXMSBF
                            | SPI_CMD_FINISH_IE | SPI_CMD_PAUSE_IE
                            | (2u << SPI_CMD_IPM_TICKDLY_SHIFT);
    size_t off = 0;
    bool first = true;

    while (off < len) {
        const size_t chunk = (len - off > kFifoBytes) ? kFifoBytes : (len - off);
        const bool last = (off + chunk == len);
        const uint32_t cfg1 = 1u | (static_cast<uint32_t>(chunk - 1) << 16);
        wr32(ctx->spi, SPI_CFG1_REG, cfg1);

        size_t full_words = chunk / 4;
        for (size_t w = 0; w < full_words; ++w) {
            uint32_t val = 0;
            if (tx) memcpy(&val, tx + off + w * 4, 4);
            wr32(ctx->spi, SPI_TX_DATA_REG, val);
        }
        if (chunk % 4) {
            uint32_t val = 0;
            if (tx) memcpy(&val, tx + off + full_words * 4, chunk % 4);
            wr32(ctx->spi, SPI_TX_DATA_REG, val);
        }

        uint32_t cmd = base_cmd | (last ? 0u : SPI_CMD_PAUSE_EN);
        if (first) {
            wr32(ctx->spi, SPI_CMD_REG, cmd | SPI_CMD_ACT);
            first = false;
        } else {
            wr32(ctx->spi, SPI_CMD_REG, cmd | SPI_CMD_RESUME);
        }

        if (mtk_spi_wait_done(ctx, last ? 0x1u : 0x2u, len, off)) {
            mtk_spi_hw_reset(ctx);
            return -1;
        }

        if (rx) {
            for (size_t w = 0; w < full_words; ++w) {
                uint32_t val = rd32(ctx->spi, SPI_RX_DATA_REG);
                memcpy(rx + off + w * 4, &val, 4);
            }
            if (chunk % 4) {
                uint32_t val = rd32(ctx->spi, SPI_RX_DATA_REG);
                memcpy(rx + off + full_words * 4, &val, chunk % 4);
            }
        } else {
            size_t drain = (chunk + 3) / 4;
            for (size_t w = 0; w < drain; ++w) {
                (void)rd32(ctx->spi, SPI_RX_DATA_REG);
            }
        }
        off += chunk;
    }
    return 0;
}

static bool load_chosen_fw(const uint8_t **out_data, size_t *out_size) {
    *out_data = nullptr;
    *out_size = 0;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) {
        return false;
    }
    OSData *fw = OSDynamicCast(OSData, chosen->getProperty("nvt-fw"));
    if (fw && fw->getLength() >= 0x40) {
        const uint32_t len = fw->getLength();
        uint8_t *copy = reinterpret_cast<uint8_t *>(IOMalloc(len));
        if (copy) {
            memcpy(copy, fw->getBytesNoCopy(), len);
            *out_data = copy;
            *out_size = len;
            chosen->release();
            return true;
        }
    }
    chosen->release();
    return false;
}

static void publish_contacts(const struct nvt_contact *contacts, int count) {
    const uint32_t s = dpd2329_touch_seq;
    dpd2329_touch_seq = s + 1;
    __asm__ volatile("dmb ishst" ::: "memory");
    if (count < 0) count = 0;
    if (count > 12) count = 12;
    dpd2329_touch_count = static_cast<uint32_t>(count);
    for (int i = 0; i < count; ++i) {
        dpd2329_touch_ids[i] = contacts[i].tracking_id;
        dpd2329_touch_xs[i] = contacts[i].x;
        dpd2329_touch_ys[i] = contacts[i].y;
    }
    __asm__ volatile("dmb ishst" ::: "memory");
    dpd2329_touch_seq = s + 2;
}

static void touch_probe_thread(void *, wait_result_t) {
    IOSleep(2000);

    IODeviceMemory *mSpi = IODeviceMemory::withRange(kSpi6Base, kMmioWindow);
    IODeviceMemory *mPeri = IODeviceMemory::withRange(kPeriAoBase, kMmioWindow);
    IODeviceMemory *mGpio = IODeviceMemory::withRange(kGpioBase, kMmioWindow);
    if (!mSpi || !mPeri || !mGpio) {
        ts_log("DPD2329-TS: IODeviceMemory::withRange failed\n");
        OSSafeReleaseNULL(mSpi);
        OSSafeReleaseNULL(mPeri);
        OSSafeReleaseNULL(mGpio);
        return;
    }

    IOMemoryMap *spiMap = mSpi->map(kIOMapAnywhere | kIOMapInhibitCache);
    IOMemoryMap *periMap = mPeri->map(kIOMapAnywhere | kIOMapInhibitCache);
    IOMemoryMap *gpioMap = mGpio->map(kIOMapAnywhere | kIOMapInhibitCache);
    mSpi->release();
    mPeri->release();
    mGpio->release();
    if (!spiMap || !periMap || !gpioMap) {
        ts_log("DPD2329-TS: MMIO map failed\n");
        OSSafeReleaseNULL(spiMap);
        OSSafeReleaseNULL(periMap);
        OSSafeReleaseNULL(gpioMap);
        return;
    }

    const uintptr_t spi = static_cast<uintptr_t>(spiMap->getVirtualAddress());
    const uintptr_t peri = static_cast<uintptr_t>(periMap->getVirtualAddress());
    const uintptr_t gpio = static_cast<uintptr_t>(gpioMap->getVirtualAddress());

    char msg[320];
    snprintf(msg, sizeof(msg),
             "DPD2329-TS-GPIO: m0=%08x m28=%08x m29=%08x dir0=%08x din0=%08x (g4=%u g231=%u g232=%u g233=%u g234=%u)\n",
             rd32(gpio, GPIO_MODE0_REG), rd32(gpio, GPIO_MODE28_REG),
             rd32(gpio, GPIO_MODE29_REG), rd32(gpio, GPIO_DIR0_REG),
             rd32(gpio, GPIO_DIN0_REG),
             (rd32(gpio, GPIO_MODE0_REG) >> 16) & 0xfu,
             (rd32(gpio, GPIO_MODE28_REG) >> 28) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 0) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 4) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 8) & 0xfu);
    ts_log(msg);

    snprintf(msg, sizeof(msg),
             "DPD2329-TS-SPI: cfg0=%08x cfg1=%08x cfg2=%08x cfg3=%08x cmd=%08x st0=%08x st1=%08x pad=%08x\n",
             rd32(spi, SPI_CFG0_REG), rd32(spi, SPI_CFG1_REG), rd32(spi, SPI_CFG2_REG),
             rd32(spi, SPI_CFG3_IPM_REG), rd32(spi, SPI_CMD_REG), rd32(spi, SPI_STATUS0_REG),
             rd32(spi, SPI_STATUS1_REG), rd32(spi, SPI_PAD_SEL_REG));
    ts_log(msg);

    uint32_t doPinmux = 0;
    PE_parse_boot_argn("dpd2329-touch-pinmux", &doPinmux, sizeof(doPinmux));
    if (doPinmux == 1u) {
        wr32(gpio, GPIO_MODE28_REG + 8u, 0xfu << 28);
        wr32(gpio, GPIO_MODE28_REG + 4u, 0x2u << 28);
        wr32(gpio, GPIO_MODE29_REG + 8u, 0x00000fffu);
        wr32(gpio, GPIO_MODE29_REG + 4u, 0x00000222u);
        snprintf(msg, sizeof(msg),
                 "DPD2329-TS-PINMUX: after m28=%08x m29=%08x\n",
                 rd32(gpio, GPIO_MODE28_REG), rd32(gpio, GPIO_MODE29_REG));
        ts_log(msg);
    }

    uint32_t cgOff = 0, cgBit = 32;
    if (PE_parse_boot_argn("dpd2329-touch-cg-off", &cgOff, sizeof(cgOff)) &&
        PE_parse_boot_argn("dpd2329-touch-cg-bit", &cgBit, sizeof(cgBit)) &&
        cgOff < 0x100u && (cgOff & 3u) == 0 && cgBit < 32u) {
        wr32(peri, cgOff, 1u << cgBit);
        snprintf(msg, sizeof(msg),
                 "DPD2329-TS-CG: wrote off=0x%x bit=%u -> peri[0x10..20]=%08x %08x\n",
                 cgOff, cgBit, rd32(peri, 0x10), rd32(peri, 0x20));
        ts_log(msg);
    }

    uint32_t doId = 0, doFw = 0, doPoll = 0;
    PE_parse_boot_argn("dpd2329-touch-id", &doId, sizeof(doId));
    PE_parse_boot_argn("dpd2329-touch-fw", &doFw, sizeof(doFw));
    PE_parse_boot_argn("dpd2329-touch-poll", &doPoll, sizeof(doPoll));
    if (doFw == 1u || doPoll == 1u) doId = 1u;
    if (doId != 1u) {
        spiMap->release();
        periMap->release();
        gpioMap->release();
        return;
    }

    uint32_t sck = 64u;
    PE_parse_boot_argn("dpd2329-touch-sck", &sck, sizeof(sck));
    MtkSpiCtx ctx = {spi, sck, 0, 0};
    mtk_spi_hw_reset(&ctx);

    uint8_t *scratch = reinterpret_cast<uint8_t *>(IOMalloc(NVT_TRANSFER_LEN + 8));
    uint8_t *rxbuf = reinterpret_cast<uint8_t *>(IOMalloc(NVT_READ_MAX + 8));
    if (!scratch || !rxbuf) {
        ts_log("DPD2329-TS: buffer alloc failed\n");
        if (scratch) IOFree(scratch, NVT_TRANSFER_LEN + 8);
        if (rxbuf) IOFree(rxbuf, NVT_READ_MAX + 8);
        spiMap->release();
        periMap->release();
        gpioMap->release();
        return;
    }

    const struct nvt_bus bus = {&ctx, mtk_spi_xfer_cb, delay_ms_cb};
    struct nvt_chip chip;
    memset(&chip, 0, sizeof(chip));
    chip.bus = &bus;
    chip.scratch = scratch;
    chip.rxbuf = rxbuf;

    const int id_rc = nvt_identify(&chip);
    struct nvt_map customMap;
    uint32_t evbufOverride = 0;
    if (id_rc == 0 && chip.map && PE_parse_boot_argn("dpd2329-touch-evbuf", &evbufOverride, sizeof(evbufOverride)) && evbufOverride != 0) {
        customMap = *chip.map;
        customMap.event_buf = evbufOverride;
        chip.map = &customMap;
    }
    snprintf(msg, sizeof(msg),
             "DPD2329-TS-ID: rc=%d id=%02x%02x%02x%02x%02x%02x casc=%d map=%s ev=0x%x to=%u sck=%u\n",
             id_rc,
             chip.id[0], chip.id[1], chip.id[2], chip.id[3], chip.id[4], chip.id[5],
             chip.cascade, chip.map ? chip.map->name : "-",
             chip.map ? chip.map->event_buf : 0u, ctx.timeouts, sck);
    ts_log(msg);

    if (id_rc == 0 && doFw == 1u) {
        const uint8_t *fwData = nullptr;
        size_t fwSize = 0;
        if (!load_chosen_fw(&fwData, &fwSize)) {
            ts_log("DPD2329-TS-FW: /chosen/nvt-fw missing!\n");
        } else {
            struct nvt_fw fw;
            int prc = nvt_fw_parse(&fw, fwData, fwSize);
            snprintf(msg, sizeof(msg),
                     "DPD2329-TS-FW: rc=%d len=%u parts=%u casc2=%d ilm=0x%x/0x%x dlm=0x%x/0x%x\n",
                     prc, static_cast<unsigned>(fwSize), fw.count, fw.cascade_2nd_header,
                     fw.part[0].sram_addr, fw.part[0].size,
                     fw.part[1].sram_addr, fw.part[1].size);
            ts_log(msg);

            if (prc == 0) {
                int drc = nvt_download_firmware(&chip, &fw);
                snprintf(msg, sizeof(msg),
                         "DPD2329-TS-DL: rc=%d att=%u stg=%u polls=%u wait=0x%02x rst=%02x%02x%02x%02x%02x crc_v=%d crc_f=0x%02x sram_v=%d ok=%u%u%u bad=%u/%u to=%u fb=%u\n",
                         drc, chip.dl_attempt, chip.dl_stage, chip.dl_polls, chip.dl_wait_value,
                         chip.dl_reset_state[0], chip.dl_reset_state[1], chip.dl_reset_state[2],
                         chip.dl_reset_state[3], chip.dl_reset_state[4],
                         chip.crc_valid, chip.crc_flags,
                         chip.sram_valid, chip.sram_ok[0], chip.sram_ok[1], chip.sram_ok[2],
                         chip.sram_bad[0], chip.sram_bad[1], ctx.timeouts, ctx.idle_fallbacks);
                ts_log(msg);

                if (drc == 0) {
                    struct nvt_fw_info info;
                    uint32_t doThp = 0;
                    PE_parse_boot_argn("dpd2329-touch-thp", &doThp, sizeof(doThp));
                    int irc = doThp ? nvt_start_scanning(&chip, &info) : nvt_get_fw_info(&chip, &info);
                    snprintf(msg, sizeof(msg),
                             "DPD2329-TS-INFO: rc=%d thp=%u ver=0x%02x type=0x%02x x=%u y=%u abs=%ux%u pid=0x%04x def=%d\n",
                             irc, doThp, info.fw_ver, info.fw_type, info.x_num, info.y_num,
                             info.abs_x_max, info.abs_y_max, info.pid, info.defaulted);
                    ts_log(msg);

                    // Dump raw event buffer (standard 65B Novatek coord packet + host cmd/reset/info)
                    auto dump_hex = [&](const char *tag, uint32_t addr, size_t n) {
                        uint8_t b[64];
                        if (n > sizeof(b)) n = sizeof(b);
                        int r = nvt_read(&chip, addr, b, n);
                        char line[256];
                        int at = snprintf(line, sizeof(line), "%s @0x%x rc=%d:", tag, addr, r);
                        if (r == 0) {
                            for (size_t i = 0; i < n && at < (int)sizeof(line) - 4; ++i) {
                                at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", b[i]);
                            }
                        }
                        if (at < (int)sizeof(line) - 2) {
                            line[at++] = '\n';
                            line[at] = '\0';
                        }
                        ts_log(line);
                    };
                    dump_hex("DPD2329-TS-RAW0", chip.map->event_buf, 32);
                    dump_hex("DPD2329-TS-RAW1", chip.map->event_buf + 32, 32);
                    dump_hex("DPD2329-TS-RAW2", chip.map->event_buf + 64, 32);
                    dump_hex("DPD2329-TS-RAW3", chip.map->event_buf + 96, 32);
                    dump_hex("DPD2329-TS-THPH", chip.map->event_buf + 256, 32);

                    if (doPoll == 1u && doThp == 0u) {
                        // Standard Novatek coordinate packet polling at event_buf (65 bytes).
                        uint8_t prev[65] = {};
                        uint8_t cur[65] = {};
                        int init_r = nvt_read(&chip, chip.map->event_buf, prev, sizeof(prev));
                        uint32_t polls = 0, changes = 0, logTick = 0;
                        uint32_t irqLo = 0;
                        while (true) {
                            IOSleep(10);
                            polls++;
                            if (((rd32(gpio, GPIO_DIN0_REG) >> 4) & 1u) == 0u) irqLo++;
                            int rr = nvt_read(&chip, chip.map->event_buf, cur, sizeof(cur));
                            if (rr == 0 && (init_r != 0 || memcmp(cur, prev, sizeof(cur)) != 0)) {
                                init_r = 0;
                                memcpy(prev, cur, sizeof(cur));
                                changes++;
                                if (changes <= 8) {
                                    snprintf(msg, sizeof(msg),
                                             "DPD2329-TS-CHG: #%u irqLo=%u b=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                                             changes, irqLo,
                                             cur[0], cur[1], cur[2], cur[3], cur[4], cur[5],
                                             cur[6], cur[7], cur[8], cur[9], cur[10], cur[11]);
                                    ts_log(msg);
                                }
                                // Decode DPD2329 NT36532E 16-bit BE super-res 6-byte slots:
                                //   b[0]: (id<<3)|status (1=down, 2=move, 0xff=up)
                                //   b[1..2]: X (0..20640, 0.1 px portrait short edge)
                                //   b[3..4]: Y (0..30960, 0.1 px portrait long edge)
                                //   b[5]: area/width
                                struct nvt_contact contacts[10];
                                int nc = 0;
                                for (int slot = 0; slot < 10; ++slot) {
                                    const uint8_t *p = cur + slot * 6;
                                    const uint8_t st = p[0] & 0x07u;
                                    if (p[0] != 0xffu && (st == 0x01u || st == 0x02u)) {
                                        contacts[nc].slot = slot;
                                        contacts[nc].tracking_id = (p[0] >> 3) - 1;
                                        contacts[nc].x = (static_cast<int>(p[1]) << 8) | p[2];
                                        contacts[nc].y = (static_cast<int>(p[3]) << 8) | p[4];
                                        contacts[nc].peak = p[5];
                                        contacts[nc].area = p[5];
                                        contacts[nc].weight = p[5];
                                        nc++;
                                    }
                                }
                                dpd2329_touch_max_x = 20640;
                                dpd2329_touch_max_y = 30960;
                                publish_contacts(contacts, nc);
                            }
                            if (++logTick >= 500u) {
                                logTick = 0;
                                snprintf(msg, sizeof(msg),
                                         "DPD2329-TS-CPOLL: p=%u chg=%u irqLo=%u b0=%02x b1=%02x b60=%02x to=%u fb=%u\n",
                                         polls, changes, irqLo, cur[0], cur[1], cur[60], ctx.timeouts, ctx.idle_fallbacks);
                                ts_log(msg);
                            }
                        }
                    } else if (doPoll == 1u) {
                        uint8_t *frame = reinterpret_cast<uint8_t *>(IOMalloc(NVT_THP_FRAME_LEN + 16));
                        int16_t *matrix = reinterpret_cast<int16_t *>(IOMalloc(NVT_NODES * sizeof(int16_t)));
                        struct nvt_touch_core *core = reinterpret_cast<struct nvt_touch_core *>(IOMalloc(sizeof(struct nvt_touch_core)));
                        if (frame && matrix && core) {
                            nvt_touch_reset(core);
                            uint32_t polls = 0, good = 0, bad = 0, logTick = 0;
                            int lastCnt = 0, lastX = 0, lastY = 0, fMin = 0, fMax = 0;
                            unsigned lastCntr = 0, lastType = 0;
                            uint8_t hdr[NVT_THP_PEEK_LEN];
                            while (true) {
                                IOSleep(10);
                                polls++;
                                int hrc = nvt_peek_frame_header(&chip, hdr);
                                if (hrc == 0 && nvt_peek_valid(hdr)) {
                                    unsigned cntr = nvt_peek_counter(hdr);
                                    if (cntr != lastCntr || good == 0) {
                                        lastCntr = cntr;
                                        lastType = nvt_peek_type(hdr);
                                        if (nvt_read_frame(&chip, frame) == 0 && nvt_frame_header_valid(frame)) {
                                            nvt_frame_matrix(frame, matrix);
                                            fMin = matrix[0];
                                            fMax = matrix[0];
                                            for (int i = 1; i < NVT_NODES; ++i) {
                                                if (matrix[i] < fMin) fMin = matrix[i];
                                                if (matrix[i] > fMax) fMax = matrix[i];
                                            }
                                            struct nvt_contact contacts[NVT_SLOTS];
                                            int nc = nvt_touch_process(core, matrix, nvt_frame_type(frame), contacts, NVT_SLOTS);
                                            good++;
                                            dpd2329_touch_frames = good;
                                            dpd2329_touch_valid = nvt_frame_header_valid(frame) ? 1u : 0u;
                                            if (nc >= 0) {
                                                lastCnt = nc;
                                                if (nc > 0) {
                                                    lastX = contacts[0].x;
                                                    lastY = contacts[0].y;
                                                }
                                                publish_contacts(contacts, nc);
                                            }
                                        } else {
                                            bad++;
                                        }
                                    }
                                } else {
                                    bad++;
                                }
                                if (++logTick >= 500u) {
                                    logTick = 0;
                                    snprintf(msg, sizeof(msg),
                                             "DPD2329-TS-POLL: p=%u ok=%u bad=%u ref=%d typ=%u cntr=%u mm=%d/%d nc=%d xy=%d,%d to=%u\n",
                                             polls, good, bad, core->have_reference, lastType, lastCntr,
                                             fMin, fMax, lastCnt, lastX, lastY, ctx.timeouts);
                                    ts_log(msg);
                                }
                            }
                        } else {
                            ts_log("DPD2329-TS-POLL: alloc failed\n");
                        }
                        if (frame) IOFree(frame, NVT_THP_FRAME_LEN + 16);
                        if (matrix) IOFree(matrix, NVT_NODES * sizeof(int16_t));
                        if (core) IOFree(core, sizeof(struct nvt_touch_core));
                    }
                }
            }
            IOFree(const_cast<uint8_t *>(fwData), fwSize);
        }
    }

    IOFree(scratch, NVT_TRANSFER_LEN + 8);
    IOFree(rxbuf, NVT_READ_MAX + 8);
    spiMap->release();
    periMap->release();
    gpioMap->release();
}

} // namespace

extern "C" void dpd2329_touch_start(void) {
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("dpd2329-touch", &enabled, sizeof(enabled)) || enabled != 1u) {
        return;
    }
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(touch_probe_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        ts_log("DPD2329-TS: kernel_thread_start failed\n");
    }
}
