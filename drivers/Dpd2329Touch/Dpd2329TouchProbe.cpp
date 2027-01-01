// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Stage 2A unattended probe for vivo Pad3 Pro (DPD2329 / MT6989 / NT36532E):
//   - spi6@11016000 (mediatek,mt6989-spi, IPM/enhance_timing variant, pad-select=1, tickdly=2)
//   - pericfg_ao@11036000 (CLK_PERI_SPI6 = peraop_spi6_b)
//   - gpio@10005000 (GPIO 231..234 mode 2 = SPI6_CLK/CSB/MO/MI, GPIO 4 mode 0 = EINT4)
//   - Novatek NT36532E (nvt_trimid=FFFFFF326503, 40x60 THP, no_flash=1)
//
// Boot-args (all default 0 / safe read-only):
//   dpd2329-touch=1           dump GPIO, pericfg_ao, and spi6 registers to pstore
//   dpd2329-touch-id=1        configure spi6 FIFO mode 0 and run nvt_identify()
//   dpd2329-touch-pinmux=1    set GPIO 231..234 -> mode 2 before spi6 probe
//   dpd2329-touch-cg-off=N    pericfg_ao CG_CLR offset to write (requires cg-bit)
//   dpd2329-touch-cg-bit=B    bit index (0..31) to clear in pericfg_ao CG_CLR
//   dpd2329-touch-sck=N       SPI_CFG2 SCK half-period ticks (default 64)

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
#include "NvtProtocol.h"
extern void dpd2329_pstore_puts(const char *s) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kSpi6Base = 0x11016000ULL;
constexpr uint64_t kPeriAoBase = 0x11036000ULL;
constexpr uint64_t kGpioBase = 0x10005000ULL;
constexpr uint64_t kMmioWindow = 0x1000ULL;

// MediaTek spi-mt65xx.c register offsets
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
constexpr uint32_t SPI_CMD_IPM_TICKDLY_SHIFT = 22;

constexpr size_t kFifoBytes = 32;

// MT6989 GPIO mode registers: 8 pins/reg, 4 bits/pin, SET=+4, CLR=+8
constexpr uint32_t GPIO_MODE0_REG = 0x0300;   // GPIO 0..7 (GPIO 4 = bits 19:16)
constexpr uint32_t GPIO_MODE28_REG = 0x04c0;  // GPIO 224..231 (GPIO 231 = bits 31:28)
constexpr uint32_t GPIO_MODE29_REG = 0x04d0;  // GPIO 232..239 (GPIO 232..234 = bits 11:0)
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
};

static int mtk_spi_wait_done(MtkSpiCtx *ctx, uint32_t want_mask) {
    for (unsigned i = 0; i < 100000; ++i) {
        uint32_t st = rd32(ctx->spi, SPI_STATUS0_REG);
        if (st & want_mask) {
            return 0;
        }
        if ((i & 0x3ffu) == 0x3ffu) {
            IODelay(1);
        }
    }
    ctx->timeouts++;
    return -1;
}

static void mtk_spi_hw_reset(MtkSpiCtx *ctx) {
    uint32_t cmd = rd32(ctx->spi, SPI_CMD_REG);
    wr32(ctx->spi, SPI_CMD_REG, cmd | SPI_CMD_RST);
    IODelay(5);
    wr32(ctx->spi, SPI_CMD_REG, cmd & ~SPI_CMD_RST);
    (void)rd32(ctx->spi, SPI_STATUS0_REG);
    (void)rd32(ctx->spi, SPI_STATUS1_REG);
}

static int mtk_spi_xfer_cb(void *vctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    auto *ctx = reinterpret_cast<MtkSpiCtx *>(vctx);
    if (!len || len > (64u * 1024u)) {
        return -1;
    }

    // Configure SPI6: mode 0, MSB first, FIFO (no DMA), pad-select=1, tickdly=2
    const uint32_t sck = ctx->sck_ticks ? ctx->sck_ticks : 64u;
    wr32(ctx->spi, SPI_CFG0_REG, (2u << 16) | 2u);            // cs_setup=2, cs_hold=2
    wr32(ctx->spi, SPI_CFG2_REG, (sck << 16) | sck);          // sck_low, sck_high
    wr32(ctx->spi, SPI_PAD_SEL_REG, 1u);
    wr32(ctx->spi, SPI_CFG3_IPM_REG, 0u);                     // full-duplex

    // Base command: mode 0 (CPOL=0, CPHA=0), MSB first, tickdly=2, no DMA/IRQs
    const uint32_t base_cmd = SPI_CMD_TXMSBF | SPI_CMD_RXMSBF | (2u << SPI_CMD_IPM_TICKDLY_SHIFT);
    size_t off = 0;
    bool first = true;

    while (off < len) {
        const size_t chunk = (len - off > kFifoBytes) ? kFifoBytes : (len - off);
        const bool last = (off + chunk == len);
        const uint32_t cfg1 = (1u & 0xffu)                       // cs_idle=1
                            | (0u << 8)                          // packet_loop=0 (1 loop)
                            | (static_cast<uint32_t>(chunk - 1) << 16);
        wr32(ctx->spi, SPI_CFG1_REG, cfg1);

        // Load TX FIFO in 32-bit little-endian words (matching spi-mt65xx FIFO mode)
        size_t full_words = chunk / 4;
        for (size_t w = 0; w < full_words; ++w) {
            uint32_t val = 0;
            if (tx) {
                memcpy(&val, tx + off + w * 4, 4);
            }
            wr32(ctx->spi, SPI_TX_DATA_REG, val);
        }
        if (chunk % 4) {
            uint32_t val = 0;
            if (tx) {
                memcpy(&val, tx + off + full_words * 4, chunk % 4);
            }
            wr32(ctx->spi, SPI_TX_DATA_REG, val);
        }

        uint32_t cmd = base_cmd;
        if (!last) {
            cmd |= SPI_CMD_PAUSE_EN;
        }
        if (first) {
            wr32(ctx->spi, SPI_CMD_REG, cmd | SPI_CMD_ACT);
            first = false;
        } else {
            wr32(ctx->spi, SPI_CMD_REG, cmd | SPI_CMD_RESUME);
        }

        // bit 0 = finish (last chunk), bit 1 = pause (intermediate chunk)
        if (mtk_spi_wait_done(ctx, last ? 0x1u : 0x2u)) {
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

static void touch_probe_thread(void *, wait_result_t) {
    // Wait briefly so display & early boot settle cleanly.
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
             rd32(gpio, GPIO_MODE0_REG),
             rd32(gpio, GPIO_MODE28_REG),
             rd32(gpio, GPIO_MODE29_REG),
             rd32(gpio, GPIO_DIR0_REG),
             rd32(gpio, GPIO_DIN0_REG),
             (rd32(gpio, GPIO_MODE0_REG) >> 16) & 0xfu,
             (rd32(gpio, GPIO_MODE28_REG) >> 28) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 0) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 4) & 0xfu,
             (rd32(gpio, GPIO_MODE29_REG) >> 8) & 0xfu);
    ts_log(msg);

    snprintf(msg, sizeof(msg),
             "DPD2329-TS-PERI: 00=%08x 04=%08x 08=%08x 0c=%08x 10=%08x 14=%08x 18=%08x 1c=%08x\n",
             rd32(peri, 0x00), rd32(peri, 0x04), rd32(peri, 0x08), rd32(peri, 0x0c),
             rd32(peri, 0x10), rd32(peri, 0x14), rd32(peri, 0x18), rd32(peri, 0x1c));
    ts_log(msg);

    snprintf(msg, sizeof(msg),
             "DPD2329-TS-PERI2: 20=%08x 24=%08x 28=%08x 2c=%08x 30=%08x 34=%08x 38=%08x 3c=%08x\n",
             rd32(peri, 0x20), rd32(peri, 0x24), rd32(peri, 0x28), rd32(peri, 0x2c),
             rd32(peri, 0x30), rd32(peri, 0x34), rd32(peri, 0x38), rd32(peri, 0x3c));
    ts_log(msg);

    snprintf(msg, sizeof(msg),
             "DPD2329-TS-SPI: cfg0=%08x cfg1=%08x cfg2=%08x cfg3=%08x cmd=%08x st0=%08x st1=%08x pad=%08x\n",
             rd32(spi, SPI_CFG0_REG), rd32(spi, SPI_CFG1_REG), rd32(spi, SPI_CFG2_REG),
             rd32(spi, SPI_CFG3_IPM_REG), rd32(spi, SPI_CMD_REG), rd32(spi, SPI_STATUS0_REG),
             rd32(spi, SPI_STATUS1_REG), rd32(spi, SPI_PAD_SEL_REG));
    ts_log(msg);

    // Optional pinmux setup (GPIO 231..234 -> mode 2).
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

    // Optional pericfg_ao clock gate clear (only when explicitly requested by boot-arg).
    uint32_t cgOff = 0, cgBit = 32;
    if (PE_parse_boot_argn("dpd2329-touch-cg-off", &cgOff, sizeof(cgOff)) &&
        PE_parse_boot_argn("dpd2329-touch-cg-bit", &cgBit, sizeof(cgBit)) &&
        cgOff < 0x100u && (cgOff & 3u) == 0 && cgBit < 32u) {
        wr32(peri, cgOff, 1u << cgBit);
        snprintf(msg, sizeof(msg),
                 "DPD2329-TS-CG: wrote off=0x%x bit=%u -> peri[0x10..1c]=%08x %08x %08x %08x\n",
                 cgOff, cgBit,
                 rd32(peri, 0x10), rd32(peri, 0x14), rd32(peri, 0x18), rd32(peri, 0x1c));
        ts_log(msg);
    }

    uint32_t doId = 0;
    PE_parse_boot_argn("dpd2329-touch-id", &doId, sizeof(doId));
    if (doId != 1u) {
        ts_log("DPD2329-TS: read-only probe done (pass dpd2329-touch-id=1 to run nvt_identify)\n");
        spiMap->release();
        periMap->release();
        gpioMap->release();
        return;
    }

    uint32_t sck = 64u;
    PE_parse_boot_argn("dpd2329-touch-sck", &sck, sizeof(sck));
    MtkSpiCtx ctx = {spi, sck, 0};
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

    const int rc = nvt_identify(&chip);
    snprintf(msg, sizeof(msg),
             "DPD2329-TS-ID: rc=%d id=%02x%02x%02x%02x%02x%02x casc=%d map=%s to=%u sck=%u\n",
             rc,
             chip.id[0], chip.id[1], chip.id[2], chip.id[3], chip.id[4], chip.id[5],
             chip.cascade, chip.map ? chip.map->name : "-", ctx.timeouts, sck);
    ts_log(msg);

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
