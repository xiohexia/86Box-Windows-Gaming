/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200 / Rage6) -- device shell.
 *
 *          PCI/AGP configuration space, BAR0 (64 MB LFB), BAR1 (256 B I/O),
 *          BAR2 (64 KB MMIO), Memory Controller, PCI GART (AIC) registers,
 *          GPIO DDC2 / EDID, interrupt controller, reset, and PCI/AGP board
 *          definitions.
 */
#define HAVE_STDARG_H
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#    include <emmintrin.h>
#    define RADEON_LFB_SSE2 1
#endif
#include <wchar.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/plat.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/i2c.h>
#include <86box/vid_ddc.h>
#include "cpu.h"
#include <86box/vid_ati_radeon.h>
#include <86box/snapshot.h>
#include <86box/plat_unused.h>

#ifdef ENABLE_RADEON_LOG
int radeon_do_log = ENABLE_RADEON_LOG;
#else
int radeon_do_log = 0;
#endif

void
radeon_log(const char *fmt, ...)
{
    va_list ap;

    if (radeon_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}

static video_timings_t timing_radeon_pci = { .type = VIDEO_PCI, .write_b = 2, .write_w = 2, .write_l = 1, .read_b = 20, .read_w = 20, .read_l = 21 };
static video_timings_t timing_radeon_agp = { .type = VIDEO_AGP, .write_b = 2, .write_w = 2, .write_l = 1, .read_b = 20, .read_w = 20, .read_l = 21 };

/* ------------------------------------------------------------------ */
/* Interrupts.                                                         */
/* ------------------------------------------------------------------ */
void
radeon_gen_int_update(radeon_t *dev)
{
    if (dev->pci_slot == 0xff)
        return;
    if (dev->gen_int_cntl & dev->gen_int_status)
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

void
radeon_gen_int_raise(radeon_t *dev, uint32_t bit)
{
    dev->gen_int_status |= bit;
    if (dev->gen_int_cntl & bit)
        radeon_gen_int_update(dev);
}

static void
radeon_log_rom_rd(uint32_t base, int bits, uint32_t addr, uint32_t val)
{
    static uint32_t last_base = 0;
    static uint32_t cnt       = 0;

    if (!radeon_do_log || base < 0x100000u)
        return;
    if (base != last_base) {
        last_base = base;
        cnt       = 0;
    }
    if (cnt < 6u) {
        cnt++;
        radeon_log("RADEON ROM RD%d: [0x%08x] -> 0x%08x\n", bits, addr, val);
    }
}

static uint8_t
radeon_rom_readb(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    if (addr < dev->bios_rom.mapping.base || addr >= dev->bios_rom.mapping.base + dev->bios_rom.sz)
        return 0xff;
    uint8_t v = dev->bios_rom.rom[(addr - dev->bios_rom.mapping.base) & dev->bios_rom.mask];
    radeon_log_rom_rd(dev->bios_rom.mapping.base, 8, addr, v);
    return v;
}

static uint16_t
radeon_rom_readw(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    if (addr < dev->bios_rom.mapping.base || addr + 1u >= dev->bios_rom.mapping.base + dev->bios_rom.sz)
        return 0xffff;
    uint16_t v = *(const uint16_t *) &dev->bios_rom.rom[(addr - dev->bios_rom.mapping.base) & dev->bios_rom.mask];
    radeon_log_rom_rd(dev->bios_rom.mapping.base, 16, addr, v);
    return v;
}

static uint32_t
radeon_rom_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    if (addr < dev->bios_rom.mapping.base || addr + 3u >= dev->bios_rom.mapping.base + dev->bios_rom.sz)
        return 0xffffffffu;
    uint32_t v = *(const uint32_t *) &dev->bios_rom.rom[(addr - dev->bios_rom.mapping.base) & dev->bios_rom.mask];
    radeon_log_rom_rd(dev->bios_rom.mapping.base, 32, addr, v);
    return v;
}

/* ------------------------------------------------------------------ */
/* Linear Framebuffer (BAR0).                                          */
/* ------------------------------------------------------------------ */
static __attribute__((noinline)) void
radeon_lfb_sync_rt_slow(radeon_t *dev, uint32_t off, int is_write)
{
    if (dev->r3d.async_rb_pending
        && off >= dev->r3d.async_rb_vram
        && off < dev->r3d.async_rb_vram + dev->r3d.async_rb_size) {
        radeon_3d_finish_async(dev);
    }
    if (dev->r3d.rt_fast_clear
        && ((off - dev->r3d.fc_vram_start) < dev->r3d.fc_vram_size)) {
        radeon_2d_materialize_fast_clear(dev);
    }
    if (off >= dev->r3d.col_vram_start && off < dev->r3d.col_vram_end) {
        radeon_3d_flush_target_vram(dev, dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK);
        if (is_write)
            dev->r3d.rt_dirty_from_vram = 1;
    } else if (is_write && off >= dev->r3d.zb_vram_start && off < dev->r3d.zb_vram_end) {
        dev->r3d.zb_dirty_from_vram = 1;
        dev->r3d.zb_fast_clear      = 0;
    }
    for (int s = 0; s < 2; s++) {
        if (dev->r3d.direct_fb[s].valid
            && off >= dev->r3d.direct_fb[s].vram
            && off < dev->r3d.direct_fb[s].vram + dev->r3d.direct_fb[s].size) {
            radeon_3d_materialize_direct_fb_slot(dev, s);
        }
    }
    if (dev->r3d.vk) {
        uint32_t fb_start = radeon_mc_fb_start(dev);
        if (is_write && (radeon_vk_live_rt_2mb_mask & (1ull << ((off >> 21) & 63u))) != 0u)
            radeon_vk_sync_and_invalidate_vram_range(dev, fb_start + off, fb_start + off + 4u);
        else if (!is_write && (radeon_vk_dirty_rt_2mb_mask & (1ull << ((off >> 21) & 63u))) != 0u)
            radeon_vk_sync_vram_range(dev, fb_start + off, fb_start + off + 4u);
    }
}

/* Slow path for CPU LFB reads: serve reads from zero-copy direct_fb[s]
   staging memory directly without materializing the entire framebuffer into
   svga.vram (ATI's OpenGL ICD performs a 4-byte frontbuffer read at offset 0
   every frame to flush PCI/AGP write-combining). */
static __attribute__((noinline)) const uint8_t *
radeon_lfb_read_sync_slow(radeon_t *dev, uint32_t off, uint32_t len)
{
    if (dev->r3d.async_rb_pending
        && off >= dev->r3d.async_rb_vram
        && off < dev->r3d.async_rb_vram + dev->r3d.async_rb_size) {
        radeon_3d_finish_async(dev);
    }
    int in_fc  = dev->r3d.rt_fast_clear
        && ((off - dev->r3d.fc_vram_start) < dev->r3d.fc_vram_size);
    int in_col = (off >= dev->r3d.col_vram_start && off < dev->r3d.col_vram_end);
    if (!in_fc && !in_col) {
        for (int s = 0; s < 2; s++) {
            const radeon_direct_fb_t *dfb = &dev->r3d.direct_fb[s];
            if (dfb->valid && dfb->ptr != NULL
                && off >= dfb->vram && off + len <= dfb->vram + dfb->size) {
                uint32_t rel       = off - dfb->vram;
                uint32_t row_bytes = dfb->w * 4u;
                if (dfb->stride == row_bytes)
                    return ((const uint8_t *) dfb->ptr) + rel;
                if (dfb->stride > 0u) {
                    uint32_t y = rel / dfb->stride;
                    uint32_t x = rel - y * dfb->stride;
                    if (y < dfb->h && x + len <= row_bytes)
                        return ((const uint8_t *) dfb->ptr) + y * row_bytes + x;
                }
            }
        }
    }
    if (in_fc)
        radeon_2d_materialize_fast_clear(dev);
    if (in_col)
        radeon_3d_flush_target_vram(dev, dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK);
    for (int s = 0; s < 2; s++) {
        if (dev->r3d.direct_fb[s].valid
            && off >= dev->r3d.direct_fb[s].vram
            && off < dev->r3d.direct_fb[s].vram + dev->r3d.direct_fb[s].size) {
            radeon_3d_materialize_direct_fb_slot(dev, s);
        }
    }
    if (dev->r3d.vk && (radeon_vk_dirty_rt_2mb_mask & radeon_vram_2mb_range_mask(off, off + len)) != 0u) {
        uint32_t fb_start = radeon_mc_fb_start(dev);
        radeon_vk_sync_vram_range(dev, fb_start + off, fb_start + off + len);
    }
    return &dev->svga.vram[off];
}

static inline const uint8_t *
radeon_lfb_read_ptr(radeon_t *dev, uint32_t off, uint32_t len)
{
    if (__builtin_expect(
            ((off - dev->r3d.col_vram_start) < (dev->r3d.col_vram_end - dev->r3d.col_vram_start))
            || (dev->r3d.direct_fb[0].valid && ((off - dev->r3d.direct_fb[0].vram) < dev->r3d.direct_fb[0].size))
            || (dev->r3d.direct_fb[1].valid && ((off - dev->r3d.direct_fb[1].vram) < dev->r3d.direct_fb[1].size))
            || (dev->r3d.async_rb_pending && ((off - dev->r3d.async_rb_vram) < dev->r3d.async_rb_size))
            || (dev->r3d.rt_fast_clear && ((off - dev->r3d.fc_vram_start) < dev->r3d.fc_vram_size))
            || ((radeon_vk_dirty_rt_2mb_mask & (1ull << ((off >> 21) & 63u))) != 0u),
            0)) {
        return radeon_lfb_read_sync_slow(dev, off, len);
    }
    return &dev->svga.vram[off];
}

static inline void
radeon_lfb_sync_rt(radeon_t *dev, uint32_t off, int is_write)
{
    if (is_write) {
        const uint32_t blk = (off >> 16) & RADEON_VRAM_BLOCK_MASK;
        if (dev->r3d.lfb_last_dirty_block != blk) {
            dev->r3d.lfb_last_dirty_block = blk;
            dev->r3d.vram_block_gen[blk]++;
            dev->r3d.tex_gen++;
        }
    }
    /* Fast guard: unsigned (off - start) < len halves comparisons per check. */
    const uint64_t rt_mask = is_write ? radeon_vk_live_rt_2mb_mask : radeon_vk_dirty_rt_2mb_mask;
    if (__builtin_expect(
            ((off - dev->r3d.col_vram_start) < (dev->r3d.col_vram_end - dev->r3d.col_vram_start))
            || (is_write && ((off - dev->r3d.zb_vram_start) < (dev->r3d.zb_vram_end - dev->r3d.zb_vram_start)))
            || (dev->r3d.direct_fb[0].valid && ((off - dev->r3d.direct_fb[0].vram) < dev->r3d.direct_fb[0].size))
            || (dev->r3d.direct_fb[1].valid && ((off - dev->r3d.direct_fb[1].vram) < dev->r3d.direct_fb[1].size))
            || (dev->r3d.async_rb_pending && ((off - dev->r3d.async_rb_vram) < dev->r3d.async_rb_size))
            || (dev->r3d.rt_fast_clear && ((off - dev->r3d.fc_vram_start) < dev->r3d.fc_vram_size))
            || ((rt_mask & (1ull << ((off >> 21) & 63u))) != 0u),
            0)) {
        radeon_lfb_sync_rt_slow(dev, off, is_write);
    }
}

static __attribute__((noinline)) void
radeon_lfb_sync_rt_range_slow(radeon_t *dev, uint32_t off, uint32_t end, int is_write)
{
    if (dev->r3d.async_rb_pending
        && off < dev->r3d.async_rb_vram + dev->r3d.async_rb_size
        && end > dev->r3d.async_rb_vram)
        radeon_3d_finish_async(dev);
    if (dev->r3d.rt_fast_clear
        && off < dev->r3d.fc_vram_start + dev->r3d.fc_vram_size
        && end > dev->r3d.fc_vram_start)
        radeon_2d_materialize_fast_clear(dev);
    if (off < dev->r3d.col_vram_end && end > dev->r3d.col_vram_start) {
        radeon_3d_flush_target_vram(dev, dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK);
        if (is_write)
            dev->r3d.rt_dirty_from_vram = 1;
    } else if (is_write && off < dev->r3d.zb_vram_end && end > dev->r3d.zb_vram_start) {
        dev->r3d.zb_dirty_from_vram = 1;
        dev->r3d.zb_fast_clear      = 0;
    }
    for (int s = 0; s < 2; s++) {
        if (dev->r3d.direct_fb[s].valid
            && off < dev->r3d.direct_fb[s].vram + dev->r3d.direct_fb[s].size
            && end > dev->r3d.direct_fb[s].vram)
            radeon_3d_materialize_direct_fb_slot(dev, s);
    }
    if (dev->r3d.vk) {
        uint64_t rmask    = radeon_vram_2mb_range_mask(off, end);
        uint32_t fb_start = radeon_mc_fb_start(dev);
        if (is_write && (radeon_vk_live_rt_2mb_mask & rmask) != 0u)
            radeon_vk_sync_and_invalidate_vram_range(dev, fb_start + off, fb_start + end);
        else if (!is_write && (radeon_vk_dirty_rt_2mb_mask & rmask) != 0u)
            radeon_vk_sync_vram_range(dev, fb_start + off, fb_start + end);
    }
}

static inline void
radeon_lfb_sync_rt_range(radeon_t *dev, uint32_t off, uint32_t end, int is_write)
{
    const uint64_t rt_mask = is_write ? radeon_vk_live_rt_2mb_mask : radeon_vk_dirty_rt_2mb_mask;
    if (__builtin_expect(
            (off < dev->r3d.col_vram_end && end > dev->r3d.col_vram_start)
            || (is_write && off < dev->r3d.zb_vram_end && end > dev->r3d.zb_vram_start)
            || (dev->r3d.direct_fb[0].valid && off < dev->r3d.direct_fb[0].vram + dev->r3d.direct_fb[0].size
                && end > dev->r3d.direct_fb[0].vram)
            || (dev->r3d.direct_fb[1].valid && off < dev->r3d.direct_fb[1].vram + dev->r3d.direct_fb[1].size
                && end > dev->r3d.direct_fb[1].vram)
            || (dev->r3d.async_rb_pending && off < dev->r3d.async_rb_vram + dev->r3d.async_rb_size
                && end > dev->r3d.async_rb_vram)
            || (dev->r3d.rt_fast_clear && off < dev->r3d.fc_vram_start + dev->r3d.fc_vram_size
                && end > dev->r3d.fc_vram_start)
            || ((rt_mask & radeon_vram_2mb_range_mask(off, end)) != 0u),
            0)) {
        radeon_lfb_sync_rt_range_slow(dev, off, end, is_write);
    }
}

static uint8_t
radeon_lfb_readb(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size)
        return 0xff;
    return *radeon_lfb_read_ptr(dev, off, 1u);
}

static uint16_t
radeon_lfb_readw(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 1 >= dev->vram_size)
        return 0xffff;
    uint16_t v;
    memcpy(&v, radeon_lfb_read_ptr(dev, off, 2u), 2u);
    return v;
}

static uint32_t
radeon_lfb_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 3 >= dev->vram_size)
        return 0xffffffffu;
    uint32_t v;
    memcpy(&v, radeon_lfb_read_ptr(dev, off, 4u), 4u);
    return v;
}

static void
radeon_lfb_writeb(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size)
        return;
    radeon_lfb_sync_rt(dev, off, 1);
    dev->svga.vram[off]              = val;
    dev->svga.changedvram[off >> 12] = dev->svga.monitor->mon_changeframecount;
}

static void
radeon_lfb_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 1 >= dev->vram_size)
        return;
    radeon_lfb_sync_rt(dev, off, 1);
    *(uint16_t *) &dev->svga.vram[off] = val;
    dev->svga.changedvram[off >> 12]   = dev->svga.monitor->mon_changeframecount;
}

static void
radeon_lfb_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 3 >= dev->vram_size)
        return;
    radeon_lfb_sync_rt(dev, off, 1);
    *(uint32_t *) &dev->svga.vram[off] = val;
    dev->svga.changedvram[off >> 12]   = dev->svga.monitor->mon_changeframecount;
}

static __inline void
radeon_lfb_copy_dwords(void *dst, const void *src, uint32_t len)
{
    if (len == 8u) {
        memcpy(dst, src, 8);
        return;
    }
#ifdef RADEON_LFB_SSE2
    if (len <= 128u) {
        uint8_t       *d = (uint8_t *) dst;
        const uint8_t *s = (const uint8_t *) src;
        while (len >= 32u) {
            __m128i v0 = _mm_loadu_si128((const __m128i *) (s + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *) (s + 16));
            _mm_storeu_si128((__m128i *) (d + 0), v0);
            _mm_storeu_si128((__m128i *) (d + 16), v1);
            s += 32;
            d += 32;
            len -= 32u;
        }
        if (len >= 16u) {
            _mm_storeu_si128((__m128i *) d, _mm_loadu_si128((const __m128i *) s));
            s += 16;
            d += 16;
            len -= 16u;
        }
        while (len >= 4u) {
            uint32_t v;
            memcpy(&v, s, 4);
            memcpy(d, &v, 4);
            s += 4;
            d += 4;
            len -= 4u;
        }
        return;
    }
#endif
    memcpy(dst, src, len);
}

static uint32_t
radeon_lfb_write_l_run(uint32_t addr, const uint32_t *src, uint32_t n, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size || n == 0u)
        return 0u;
    uint32_t avail_dw = (dev->vram_size - off) >> 2;
    if (n > avail_dw)
        n = avail_dw;
    if (n == 0u)
        return 0u;

    uint32_t len = n << 2;
    uint32_t end = off + len;

    radeon_lfb_sync_rt_range(dev, off, end, 1);

    radeon_lfb_copy_dwords(&dev->svga.vram[off], src, len);
    const uint32_t p0 = off >> 12;
    const uint32_t p1 = (end - 1u) >> 12;
    if (__builtin_expect(p0 == p1, 1)) {
        if (dev->svga.changedvram[p0] != dev->svga.monitor->mon_changeframecount)
            dev->svga.changedvram[p0] = dev->svga.monitor->mon_changeframecount;
        const uint32_t blk = (off >> 16) & RADEON_VRAM_BLOCK_MASK;
        if (dev->r3d.lfb_last_dirty_block != blk) {
            dev->r3d.lfb_last_dirty_block = blk;
            dev->r3d.vram_block_gen[blk]++;
            dev->r3d.tex_gen++;
        }
    } else {
        for (uint32_t p = p0; p <= p1; p++)
            dev->svga.changedvram[p] = dev->svga.monitor->mon_changeframecount;
        dev->r3d.lfb_last_dirty_block = 0xffffffffu;
        radeon_mark_vram_dirty_blocks(dev, off, len);
        dev->r3d.tex_gen++;
    }
    return n;
}

static uint32_t
radeon_lfb_read_l_run(uint32_t addr, uint32_t *dst, uint32_t n, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size || n == 0u)
        return 0u;
    uint32_t avail_dw = (dev->vram_size - off) >> 2;
    if (n > avail_dw)
        n = avail_dw;
    if (n == 0u)
        return 0u;

    uint32_t len = n << 2;
    uint32_t end = off + len;

    radeon_lfb_sync_rt_range(dev, off, end, 0);

    radeon_lfb_copy_dwords(dst, &dev->svga.vram[off], len);
    return n;
}

static uint32_t
radeon_lfb_copy_l_run(uint32_t dst_addr, uint32_t src_addr, uint32_t n, void *priv)
{
    radeon_t *dev  = (radeon_t *) priv;
    uint32_t  doff = dst_addr - dev->lfb_base;
    uint32_t  soff = src_addr - dev->lfb_base;

    if (doff >= dev->vram_size || soff >= dev->vram_size || n == 0u)
        return 0u;
    uint32_t d_avail = (dev->vram_size - doff) >> 2;
    uint32_t s_avail = (dev->vram_size - soff) >> 2;
    if (n > d_avail)
        n = d_avail;
    if (n > s_avail)
        n = s_avail;
    if (n == 0u)
        return 0u;

    uint32_t len  = n << 2;
    uint32_t dend = doff + len;
    uint32_t send = soff + len;

    if (doff > soff && doff < send)
        return 0u;

    radeon_lfb_sync_rt_range(dev, soff, send, 0);
    radeon_lfb_sync_rt_range(dev, doff, dend, 1);

    memmove(&dev->svga.vram[doff], &dev->svga.vram[soff], len);
    uint32_t p0 = doff >> 12;
    uint32_t p1 = (dend - 1u) >> 12;
    for (uint32_t p = p0; p <= p1; p++)
        dev->svga.changedvram[p] = dev->svga.monitor->mon_changeframecount;
    radeon_mark_vram_dirty_blocks(dev, doff, len);
    dev->r3d.tex_gen++;
    return n;
}

/* ------------------------------------------------------------------ */
/* GPIO DDC2 / EDID bit-bang helper.                                   */
/* ------------------------------------------------------------------ */
static void
radeon_ddc_drive(radeon_t *dev, uint32_t reg, uint32_t clk_a, uint32_t clk_en,
                 uint32_t dat_a, uint32_t dat_en)
{
    int scl = 1;
    int sda = 1;

    /* Catalyst writes GPIO_VGA_DDC with GPIO_MASK=0 and toggles GPIO_EN_0/1
       directly (A=0, EN=1 pulls open-drain line low; EN=0 releases to pull-up).
       Linux DRM sets GPIO_MASK=1 and also toggles GPIO_EN_0/1 identically. */
    if (reg & clk_en)
        scl = !!(reg & clk_a);
    if (reg & dat_en)
        sda = !!(reg & dat_a);

    i2c_gpio_set(dev->i2c, scl, sda);
}

static uint32_t
radeon_ddc_sense(radeon_t *dev, uint32_t reg, uint32_t clk_y, uint32_t dat_y)
{
    uint32_t val = reg & ~(clk_y | dat_y);

    if (i2c_gpio_get_scl(dev->i2c))
        val |= clk_y;
    if (i2c_gpio_get_sda(dev->i2c))
        val |= dat_y;
    return val;
}

/* ------------------------------------------------------------------ */
/* PCI config read forward declaration (for 0x0f00-0x0fff mirror).     */
/* ------------------------------------------------------------------ */
static uint8_t radeon_pci_read(int func, int addr, int len, void *priv);

/* ------------------------------------------------------------------ */
/* Unified 32-bit MMIO register read / write.                          */
/* ------------------------------------------------------------------ */
static uint32_t radeon_reg_readl_inner(radeon_t *dev, uint32_t addr);

uint32_t
radeon_reg_readl(radeon_t *dev, uint32_t addr)
{
    uint32_t reg = addr & 0xfffcu;
    uint32_t val = radeon_reg_readl_inner(dev, reg);

    if (radeon_do_log) {
        static uint32_t rd_cnt[16384];
        uint32_t        slot = (reg >> 2) & 16383u;
        uint32_t        c    = ++rd_cnt[slot];
        dev->r3d.perf_mmio_reads++;
        dev->r3d.perf_top_rd_reg = reg;
        if (c == 50000u || c == 500000u || c == 5000000u)
            radeon_log("RADEON POLL: RD [0x%04x] x%u -> 0x%08x\n", reg, c, val);
    }
    return val;
}

static uint32_t
radeon_reg_readl_inner(radeon_t *dev, uint32_t addr)
{
    int handled = 0;

    addr &= 0xfffcu;

    /* PCI config space read-only mirror at 0x0f00 - 0x0fff. */
    if (addr >= RADEON_PCI_CFG_MIRROR_BASE && addr <= RADEON_PCI_CFG_MIRROR_END) {
        int      off = (int) (addr - RADEON_PCI_CFG_MIRROR_BASE);
        uint32_t v   = 0;
        for (int i = 0; i < 4; i++)
            v |= (uint32_t) radeon_pci_read(0, off + i, 1, dev) << (i * 8);
        return v;
    }

    switch (addr) {
        case RADEON_MM_INDEX:
            return dev->mm_index;
        case RADEON_MM_DATA:
            if (dev->mm_index & RADEON_MM_INDEX_MM_APER) {
                uint32_t off = dev->mm_index & RADEON_MM_INDEX_MM_ADDR;
                if (off + 3 < dev->vram_size)
                    return *(uint32_t *) &dev->svga.vram[off];
                return 0xffffffffu;
            } else {
                uint32_t reg = dev->mm_index & 0xfffcu;
                if (reg == RADEON_MM_DATA)
                    return 0;
                return radeon_reg_readl(dev, reg);
            }

        case RADEON_BIOS_0_SCRATCH:
        case RADEON_BIOS_1_SCRATCH:
        case RADEON_BIOS_2_SCRATCH:
        case RADEON_BIOS_3_SCRATCH:
        case RADEON_BIOS_4_SCRATCH:
        case RADEON_BIOS_5_SCRATCH:
        case RADEON_BIOS_6_SCRATCH:
        case RADEON_BIOS_7_SCRATCH:
            return dev->bios_scratch[(addr - RADEON_BIOS_0_SCRATCH) >> 2];

        case RADEON_BUS_CNTL:
            return dev->bus_cntl;
        case RADEON_BUS_CNTL1:
            return dev->bus_cntl1;
        case RADEON_MEM_VGA_WP_SEL:
            return dev->mem_vga_wp_sel;
        case RADEON_MEM_VGA_RP_SEL:
            return dev->mem_vga_rp_sel;

        case RADEON_GEN_INT_CNTL:
            return dev->gen_int_cntl;
        case RADEON_GEN_INT_STATUS:
            return dev->gen_int_status;

        case RADEON_GPIO_VGA_DDC:
            /* On R100/R200 GPIO_VGA_DDC (0x0060): bit 1 = SCL (clock), bit 0 = SDA (data). */
            return radeon_ddc_sense(dev, dev->gpio_vga_ddc, RADEON_GPIO_Y_1, RADEON_GPIO_Y_0);
        case RADEON_GPIO_DVI_DDC:
            /* On R200 AIW 8500DV (single DVI-I connector), analog CRT DDC2 shares GPIO_DVI_DDC (0x0064):
               bit 1 = SCL, bit 0 = SDA. Only wire to EDID on R200 where VBIOS probes DVI_DDC. */
            if (dev->is_r200)
                return radeon_ddc_sense(dev, dev->gpio_dvi_ddc, RADEON_GPIO_Y_1, RADEON_GPIO_Y_0);
            return dev->gpio_dvi_ddc | RADEON_GPIO_Y_0 | RADEON_GPIO_Y_1;
        case RADEON_GPIO_MONID:
            return radeon_ddc_sense(dev, dev->gpio_monid, RADEON_GPIO_Y_2, RADEON_GPIO_Y_1);
        case RADEON_GPIO_CRT2_DDC:
            return dev->gpio_crt2_ddc | RADEON_GPIO_Y_0 | RADEON_GPIO_Y_1;

        case RADEON_I2C_CNTL_0:
            return dev->i2c_cntl_0;
        case RADEON_I2C_CNTL_1:
            return dev->i2c_cntl_1;
        case RADEON_I2C_DATA:
            return 0;

        case RADEON_CONFIG_CNTL:
            return (dev->config_cntl & ~RADEON_CFG_ATI_REV_ID_MASK) | RADEON_CFG_ATI_REV_A13;
        case RADEON_CONFIG_XSTRAP: {
            uint32_t straps = 0;
            if (dev->vga_disabled)
                straps |= RADEON_XSTRAP_VGA_DISABLE;
            if (dev->has_bios_rom)
                straps |= RADEON_XSTRAP_ADDIN_CARD;
            return straps;
        }
        case RADEON_CONFIG_BONDS:
            return dev->config_bonds;
        case RADEON_TEST_DEBUG_CNTL:
            return dev->test_debug_cntl;
        case RADEON_TEST_DEBUG_MUX:
            return dev->test_debug_mux;
        case RADEON_SE_CNTL_STATUS:
            return dev->se_cntl_status;
        case RADEON_RBBM_CNTL:
            return dev->rbbm_cntl;
        case RADEON_RBBM_SOFT_RESET:
            return dev->rbbm_soft_reset;
        case RADEON_CONFIG_MEMSIZE:
            return dev->config_memsize;
        case RADEON_CONFIG_APER_0_BASE:
            return dev->lfb_base;
        case RADEON_CONFIG_APER_1_BASE:
            return dev->lfb_base + (dev->lfb_size >> 1);
        case RADEON_CONFIG_APER_SIZE:
            return dev->lfb_size;
        case RADEON_CONFIG_REG_1_BASE:
            return dev->mmio_base;
        case RADEON_CONFIG_REG_APER_SIZE:
            return RADEON_MMIO_SIZE;
        case RADEON_HOST_PATH_CNTL:
            return dev->host_path_cntl;

        case RADEON_MEM_CNTL:
            return dev->mem_cntl;
        case RADEON_MEM_TIMING_CNTL:
            return dev->mem_timing_cntl;
        case RADEON_MC_FB_LOCATION:
            return dev->mc_fb_location;
        case RADEON_MC_AGP_LOCATION:
            return dev->mc_agp_location;
        case RADEON_MC_STATUS:
            return RADEON_MC_STATUS_IDLE;
        case RADEON_MEM_INIT_LAT_TIMER:
            return dev->mem_init_lat_timer;
        case RADEON_MEM_SDRAM_MODE_REG:
            return dev->mem_sdram_mode_reg;
        case RADEON_MEM_REFRESH_CNTL:
            return dev->mem_refresh_cntl;
        case RADEON_MC_AGP_BASE_2:
            return dev->r200.mc_agp_base_2;
        case RADEON_AGP_BASE:
            return dev->agp_base;
        case RADEON_AGP_CNTL:
            return dev->agp_cntl;

        case RADEON_AIC_CNTL:
            return dev->aic_cntl;
        case RADEON_AIC_STAT:
            return 0;
        case RADEON_AIC_PT_BASE:
            return dev->aic_pt_base;
        case RADEON_AIC_LO_ADDR:
            return dev->aic_lo_addr;
        case RADEON_AIC_HI_ADDR:
            return dev->aic_hi_addr;
        case RADEON_AIC_TLB_ADDR:
            return dev->aic_tlb_addr;
        case RADEON_AIC_TLB_DATA:
            return dev->aic_tlb_data;

        /* Surface aperture windows */
        case RADEON_SURFACE_CNTL:
            return dev->surface_cntl;

        /* RBBM status: 64 FIFO slots free, GUI idle */
        case RADEON_RBBM_STATUS:
            return RADEON_RBBM_FIFOCNT_IDLE;

        default:
            break;
    }

    if (addr >= RADEON_SURFACE0_LOWER_BOUND && addr < RADEON_SURFACE0_LOWER_BOUND + RADEON_NUM_SURFACES * 16u) {
        uint32_t idx = (addr - RADEON_SURFACE0_LOWER_BOUND) >> 4;
        uint32_t sub = (addr - RADEON_SURFACE0_LOWER_BOUND) & 0x0cu;
        if (sub == 0)
            return dev->surf_lower[idx];
        if (sub == 4)
            return dev->surf_upper[idx];
        if (sub == 8)
            return dev->surf_info[idx];
        return 0;
    }

    uint32_t val = radeon_cp_read(dev, addr, &handled);
    if (handled)
        return val;

    val = radeon_display_read(dev, addr, &handled);
    if (handled)
        return val;

    val = radeon_2d_read(dev, addr, &handled);
    if (handled)
        return val;

    val = radeon_3d_read(dev, addr, &handled);
    if (handled)
        return val;

    if (radeon_do_log) {
        static uint8_t logged_r[16384];
        uint32_t       slot = (addr >> 2) & 16383u;
        if (!logged_r[slot]) {
            logged_r[slot] = 1;
            radeon_log("RADEON %s: unhandled RD reg 0x%04x\n", dev->is_r200 ? "R200" : "R100", addr);
        }
    }
    return 0;
}

void
radeon_reg_writel(radeon_t *dev, uint32_t addr, uint32_t val)
{
    addr &= 0xfffcu;

    /* Ultra-hot path: 3D/TCL/RB3D/PP/SE/RE registers all live at >= 0x1c00. */
    if (addr >= 0x1c00u && radeon_3d_write(dev, addr, val))
        return;

    if (radeon_do_log) {
        static uint32_t trace_wr = 0;
        if (trace_wr < 120u && addr != RADEON_CP_ME_RAM_DATAH && addr != RADEON_CP_ME_RAM_DATAL
            && (addr == RADEON_MC_FB_LOCATION || addr == RADEON_MC_AGP_LOCATION
                || addr == RADEON_AGP_BASE || addr == RADEON_AGP_CNTL
                || addr == RADEON_AIC_CNTL || addr == RADEON_AIC_PT_BASE
                || addr == RADEON_AIC_LO_ADDR || addr == RADEON_AIC_HI_ADDR
                || addr == RADEON_GEN_INT_CNTL || addr == RADEON_GEN_INT_STATUS
                || addr == RADEON_DISPLAY_BASE_ADDR
                || addr == RADEON_RBBM_SOFT_RESET || addr == RADEON_BUS_CNTL
                || (addr >= 0x0700u && addr <= 0x07fcu))) {
            trace_wr++;
            radeon_log("RADEON WR: [0x%04x] = 0x%08x\n", addr, val);
        }
    }

    switch (addr) {
        case RADEON_MM_INDEX:
            dev->mm_index = val & (RADEON_MM_INDEX_MM_APER | RADEON_MM_INDEX_MM_ADDR);
            return;
        case RADEON_MM_DATA:
            if (dev->mm_index & RADEON_MM_INDEX_MM_APER) {
                uint32_t off = dev->mm_index & RADEON_MM_INDEX_MM_ADDR;
                if (off + 3 < dev->vram_size) {
                    *(uint32_t *) &dev->svga.vram[off] = val;
                    dev->svga.changedvram[off >> 12]   = dev->svga.monitor->mon_changeframecount;
                }
            } else {
                uint32_t reg = dev->mm_index & 0xfffcu;
                if (reg != RADEON_MM_DATA)
                    radeon_reg_writel(dev, reg, val);
            }
            return;

        case RADEON_BIOS_0_SCRATCH:
        case RADEON_BIOS_1_SCRATCH:
        case RADEON_BIOS_2_SCRATCH:
        case RADEON_BIOS_3_SCRATCH:
        case RADEON_BIOS_4_SCRATCH:
        case RADEON_BIOS_5_SCRATCH:
        case RADEON_BIOS_6_SCRATCH:
        case RADEON_BIOS_7_SCRATCH:
            dev->bios_scratch[(addr - RADEON_BIOS_0_SCRATCH) >> 2] = val;
            return;

        case RADEON_BUS_CNTL:
            dev->bus_cntl = val;
            return;
        case RADEON_BUS_CNTL1:
            dev->bus_cntl1 = val;
            return;
        case RADEON_MEM_VGA_WP_SEL:
            dev->mem_vga_wp_sel = val;
            radeon_update_banking(dev);
            return;
        case RADEON_MEM_VGA_RP_SEL:
            dev->mem_vga_rp_sel = val;
            radeon_update_banking(dev);
            return;

        case RADEON_GEN_INT_CNTL:
            dev->gen_int_cntl = val;
            radeon_gen_int_update(dev);
            return;
        case RADEON_GEN_INT_STATUS:
            dev->gen_int_status &= ~(val & ~RADEON_SW_INT_FIRE);
            if (val & RADEON_SW_INT_FIRE)
                dev->gen_int_status |= RADEON_SW_INT_TEST;
            radeon_gen_int_update(dev);
            return;

        case RADEON_GPIO_VGA_DDC:
            if (radeon_do_log) {
                static uint32_t ddc_logs = 0;
                if (ddc_logs < 16u) {
                    ddc_logs++;
                    radeon_log("RADEON DDC: WR GPIO_VGA_DDC=0x%08x\n", val);
                }
            }
            dev->gpio_vga_ddc = val & ~0x0000ff00u;
            /* On R100 GPIO_VGA_DDC (0x0060): bit 1 = SCL (clock), bit 0 = SDA (data). */
            radeon_ddc_drive(dev, dev->gpio_vga_ddc,
                             RADEON_GPIO_A_1, RADEON_GPIO_EN_1,
                             RADEON_GPIO_A_0, RADEON_GPIO_EN_0);
            return;
        case RADEON_GPIO_DVI_DDC:
            if (radeon_do_log) {
                static uint32_t dvi_ddc_logs = 0;
                if (dvi_ddc_logs < 16u) {
                    dvi_ddc_logs++;
                    radeon_log("RADEON DDC: WR GPIO_DVI_DDC=0x%08x\n", val);
                }
            }
            dev->gpio_dvi_ddc = val & ~0x0000ff00u;
            if (dev->is_r200) {
                radeon_ddc_drive(dev, dev->gpio_dvi_ddc,
                                 RADEON_GPIO_A_1, RADEON_GPIO_EN_1,
                                 RADEON_GPIO_A_0, RADEON_GPIO_EN_0);
            }
            return;
        case RADEON_GPIO_MONID:
            dev->gpio_monid = val & ~0x0000ff00u;
            radeon_ddc_drive(dev, dev->gpio_monid,
                             RADEON_GPIO_A_2, RADEON_GPIO_EN_2,
                             RADEON_GPIO_A_1, RADEON_GPIO_EN_1);
            return;
        case RADEON_GPIO_CRT2_DDC:
            dev->gpio_crt2_ddc = val;
            return;

        case RADEON_I2C_CNTL_0:
            dev->i2c_cntl_0 = val & ~0x00001007u;
            if (val & (1u << 12)) /* I2C_GO -> immediate NACK (I2C_DONE clear) on empty bus */
                dev->i2c_cntl_0 |= 0x02u;
            return;
        case RADEON_I2C_CNTL_1:
            dev->i2c_cntl_1 = val;
            return;
        case RADEON_I2C_DATA:
            return;

        case RADEON_CONFIG_CNTL: {
            uint32_t old = dev->config_cntl;
            dev->config_cntl = val;
            if ((old ^ val) & RADEON_CFG_VGA_IO_DIS)
                radeon_vga_decode_update(dev);
            return;
        }
        case RADEON_TEST_DEBUG_CNTL:
            dev->test_debug_cntl = val;
            return;
        case RADEON_TEST_DEBUG_MUX:
            dev->test_debug_mux = val;
            return;
        case RADEON_SE_CNTL_STATUS:
            dev->se_cntl_status = val;
            return;
        case RADEON_RBBM_CNTL:
            dev->rbbm_cntl = val;
            return;
        case RADEON_RBBM_SOFT_RESET:
            dev->rbbm_soft_reset = val;
            if (val & RADEON_SOFT_RESET_CP)
                radeon_cp_soft_reset(dev);
            if (val & RADEON_SOFT_RESET_E2)
                radeon_2d_soft_reset(dev);
            if (val & (RADEON_SOFT_RESET_SE | RADEON_SOFT_RESET_RE
                       | RADEON_SOFT_RESET_PP | RADEON_SOFT_RESET_RB))
                radeon_3d_soft_reset(dev);
            return;
        case RADEON_CONFIG_MEMSIZE:
            /* Keep configured VRAM size when a 64 MB VBIOS posts on a 128 MB board. */
            if (dev->is_r200 && (val & 0x1fffffffu) < dev->vram_size)
                dev->config_memsize = dev->vram_size & 0x1fffffffu;
            else
                dev->config_memsize = val & 0x1fffffffu;
            return;
        case RADEON_HOST_PATH_CNTL:
            dev->host_path_cntl = val & ~RADEON_HDP_SOFT_RESET;
            return;

        case RADEON_MEM_CNTL:
            dev->mem_cntl = val;
            return;
        case RADEON_MEM_TIMING_CNTL:
            dev->mem_timing_cntl = val;
            return;
        case RADEON_MC_FB_LOCATION:
            dev->mc_fb_location = val;
            radeon_3d_update_rt_bounds(dev);
            if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                svga_recalctimings(&dev->svga);
            return;
        case RADEON_MC_AGP_LOCATION:
            dev->mc_agp_location = val;
            return;
        case RADEON_MEM_INIT_LAT_TIMER:
            dev->mem_init_lat_timer = val;
            return;
        case RADEON_MEM_SDRAM_MODE_REG:
            dev->mem_sdram_mode_reg = val;
            return;
        case RADEON_MEM_REFRESH_CNTL:
            dev->mem_refresh_cntl = val;
            return;
        case RADEON_MC_AGP_BASE_2:
            dev->r200.mc_agp_base_2 = val;
            return;
        case RADEON_AGP_BASE:
            dev->agp_base = val;
            return;
        case RADEON_AGP_CNTL:
            dev->agp_cntl = val;
            return;

        case RADEON_AIC_CNTL:
            dev->aic_cntl = val;
            return;
        case RADEON_AIC_PT_BASE:
            dev->aic_pt_base = val;
            return;
        case RADEON_AIC_LO_ADDR:
            dev->aic_lo_addr = val;
            return;
        case RADEON_AIC_HI_ADDR:
            dev->aic_hi_addr = val;
            return;
        case RADEON_AIC_TLB_ADDR:
            dev->aic_tlb_addr = val;
            return;
        case RADEON_AIC_TLB_DATA:
            dev->aic_tlb_data = val;
            return;

        case RADEON_SURFACE_CNTL:
            if (radeon_do_log) {
                static uint32_t sc_logs = 0;
                if (sc_logs < 8u) {
                    sc_logs++;
                    radeon_log("RADEON SURF: SURFACE_CNTL=0x%08x\n", val);
                }
            }
            dev->surface_cntl = val;
            return;

        default:
            break;
    }

    if (addr >= RADEON_SURFACE0_LOWER_BOUND && addr < RADEON_SURFACE0_LOWER_BOUND + RADEON_NUM_SURFACES * 16u) {
        uint32_t idx = (addr - RADEON_SURFACE0_LOWER_BOUND) >> 4;
        uint32_t sub = (addr - RADEON_SURFACE0_LOWER_BOUND) & 0x0cu;
        if (radeon_do_log && val != 0) {
            static uint32_t sf_logs = 0;
            if (sf_logs < 24u) {
                sf_logs++;
                radeon_log("RADEON SURF[%u].%u = 0x%08x\n", idx, sub >> 2, val);
            }
        }
        if (sub == 0)
            dev->surf_lower[idx] = val;
        else if (sub == 4)
            dev->surf_upper[idx] = val;
        else if (sub == 8)
            dev->surf_info[idx] = val;
        return;
    }

    if (radeon_cp_write(dev, addr, val))
        return;

    if (radeon_display_write(dev, addr, val))
        return;

    if (radeon_2d_write(dev, addr, val))
        return;

    if (addr < 0x1c00u && radeon_3d_write(dev, addr, val))
        return;

    if (radeon_do_log) {
        static uint8_t logged_w[16384];
        uint32_t       slot = (addr >> 2) & 16383u;
        if (!logged_w[slot]) {
            logged_w[slot] = 1;
            radeon_log("RADEON %s: unhandled WR reg 0x%04x = 0x%08x\n", dev->is_r200 ? "R200" : "R100", addr, val);
        }
    }
}

/* ------------------------------------------------------------------ */
/* MMIO aperture (BAR2) byte/word/dword handlers.                      */
/* ------------------------------------------------------------------ */
static uint32_t
radeon_mmio_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    return radeon_reg_readl(dev, addr & (RADEON_MMIO_SIZE - 1u));
}

static uint16_t
radeon_mmio_readw(uint32_t addr, void *priv)
{
    uint32_t v     = radeon_mmio_readl(addr & ~3u, priv);
    int      shift = (int) ((addr & 2u) * 8u);
    return (uint16_t) (v >> shift);
}

static uint8_t
radeon_mmio_readb(uint32_t addr, void *priv)
{
    uint32_t v     = radeon_mmio_readl(addr & ~3u, priv);
    int      shift = (int) ((addr & 3u) * 8u);
    return (uint8_t) (v >> shift);
}

static void
radeon_mmio_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    radeon_reg_writel(dev, addr & (RADEON_MMIO_SIZE - 1u), val);
}

static void
radeon_mmio_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  reg   = addr & (RADEON_MMIO_SIZE - 1u) & ~3u;
    int       shift = (int) ((addr & 2u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_mmio_writeb(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  reg   = addr & (RADEON_MMIO_SIZE - 1u) & ~3u;
    int       shift = (int) ((addr & 3u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

/* ------------------------------------------------------------------ */
/* I/O register aperture (BAR1, 256 bytes mirroring 0x0000 - 0x00ff).  */
/* ------------------------------------------------------------------ */
static uint32_t
radeon_io_readl(uint16_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    return radeon_reg_readl(dev, (uint32_t) (addr - dev->io_mapped_base) & 0xffu);
}

static uint16_t
radeon_io_readw(uint16_t addr, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  v     = radeon_reg_readl(dev, off & ~3u);
    int       shift = (int) ((off & 2u) * 8u);
    return (uint16_t) (v >> shift);
}

static uint8_t
radeon_io_readb(uint16_t addr, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  v     = radeon_reg_readl(dev, off & ~3u);
    int       shift = (int) ((off & 3u) * 8u);
    return (uint8_t) (v >> shift);
}

static void
radeon_io_writel(uint16_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    radeon_reg_writel(dev, (uint32_t) (addr - dev->io_mapped_base) & 0xffu, val);
}

static void
radeon_io_writew(uint16_t addr, uint16_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  reg   = off & ~3u;
    int       shift = (int) ((off & 2u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_io_writeb(uint16_t addr, uint8_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  reg   = off & ~3u;
    int       shift = (int) ((off & 3u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_io_remove(radeon_t *dev)
{
    if (dev->io_mapped) {
        io_removehandler((uint16_t) dev->io_mapped_base, RADEON_IO_SIZE,
                         radeon_io_readb, radeon_io_readw, radeon_io_readl,
                         radeon_io_writeb, radeon_io_writew, radeon_io_writel, dev);
        dev->io_mapped = 0;
    }
}

static void
radeon_io_set(radeon_t *dev)
{
    radeon_io_remove(dev);
    if ((dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_IO) && dev->io_base) {
        dev->io_mapped_base = dev->io_base & 0xff00u;
        io_sethandler((uint16_t) dev->io_mapped_base, RADEON_IO_SIZE,
                      radeon_io_readb, radeon_io_readw, radeon_io_readl,
                      radeon_io_writeb, radeon_io_writew, radeon_io_writel, dev);
        dev->io_mapped = 1;
    }
    radeon_vga_decode_update(dev);
}

static void
radeon_update_mappings(radeon_t *dev)
{
    int mem_en = !!(dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_MEM);

    if (mem_en && dev->lfb_base) {
        mem_mapping_set_addr(&dev->lfb_mapping, dev->lfb_base, dev->lfb_size);
        mem_mapping_enable(&dev->lfb_mapping);
    } else {
        mem_mapping_disable(&dev->lfb_mapping);
    }

    if (mem_en && dev->mmio_base) {
        mem_mapping_set_addr(&dev->mmio_mapping, dev->mmio_base, RADEON_MMIO_SIZE);
        mem_mapping_enable(&dev->mmio_mapping);
    } else {
        mem_mapping_disable(&dev->mmio_mapping);
    }

    radeon_updatemapping(dev);
}

/* ------------------------------------------------------------------ */
/* PCI Configuration Space.                                            */
/* ------------------------------------------------------------------ */
static uint8_t
radeon_pci_read(UNUSED(int func), int addr, UNUSED(int len), void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    switch (addr) {
        case PCI_REG_VENDOR_ID_L:
            return RADEON_PCI_VENDOR & 0xff;
        case PCI_REG_VENDOR_ID_H:
            return RADEON_PCI_VENDOR >> 8;
        case PCI_REG_DEVICE_ID_L:
            return dev->pci_device_id & 0xff;
        case PCI_REG_DEVICE_ID_H:
            return dev->pci_device_id >> 8;
        case PCI_REG_COMMAND:
            return dev->pci_regs[PCI_REG_COMMAND];
        case PCI_REG_COMMAND_H:
            return dev->pci_regs[PCI_REG_COMMAND_H];
        case PCI_REG_STATUS_L:
            if (dev->is_agp)
                return PCI_STATUS_L_CAPAB | PCI_STATUS_L_66MHZ | PCI_STATUS_L_FAST_B2B;
            return PCI_STATUS_L_CAPAB | PCI_STATUS_L_FAST_B2B;
        case PCI_REG_STATUS_H:
            return PCI_DEVSEL_MEDIUM;
        case PCI_REG_REVISION:
            return 0x00;
        case PCI_REG_PROG_IF:
            return 0x00;
        case PCI_REG_SUBCLASS:
            return dev->vga_disabled ? 0x80 : 0x00;
        case PCI_REG_CLASS:
            return 0x03;
        case PCI_REG_CACHELINE_SIZE:
        case PCI_REG_LATENCY_TIMER:
            return dev->pci_regs[addr];
        case PCI_REG_HEADER_TYPE:
            return 0x00;

        /* BAR0: 64 MB prefetchable LFB */
        case PCI_REG_BAR0_BYTE0:
            return 0x08;
        case PCI_REG_BAR0_BYTE1:
        case PCI_REG_BAR0_BYTE2:
            return 0x00;
        case PCI_REG_BAR0_BYTE3:
            return (dev->lfb_base >> 24) & 0xff;

        /* BAR1: 256-byte I/O block */
        case PCI_REG_BAR1_BYTE0:
            return 0x01;
        case PCI_REG_BAR1_BYTE1:
            return (dev->io_base >> 8) & 0xff;
        case PCI_REG_BAR1_BYTE2:
            return (dev->io_base >> 16) & 0xff;
        case PCI_REG_BAR1_BYTE3:
            return (dev->io_base >> 24) & 0xff;

        /* BAR2: 64 KB MMIO register block */
        case 0x18:
        case 0x19:
            return 0x00;
        case 0x1a:
            return (dev->mmio_base >> 16) & 0xff;
        case 0x1b:
            return (dev->mmio_base >> 24) & 0xff;

        /* Subsystem Vendor / Device ID */
        case 0x2c:
            return dev->pci_subsys_vendor & 0xff;
        case 0x2d:
            return dev->pci_subsys_vendor >> 8;
        case 0x2e:
            return dev->pci_subsys_id & 0xff;
        case 0x2f:
            return dev->pci_subsys_id >> 8;

        /* Expansion ROM BAR (128 KB alignment) */
        case PCI_REG_ROM_BAR_BYTE0:
            return dev->has_bios_rom ? (dev->pci_regs[PCI_REG_ROM_BAR_BYTE0] & 0x01) : 0x00;
        case PCI_REG_ROM_BAR_BYTE1:
            return 0x00;
        case PCI_REG_ROM_BAR_BYTE2:
            return dev->has_bios_rom ? dev->pci_regs[PCI_REG_ROM_BAR_BYTE2] : 0x00;
        case PCI_REG_ROM_BAR_BYTE3:
            return dev->has_bios_rom ? dev->pci_regs[PCI_REG_ROM_BAR_BYTE3] : 0x00;

        case PCI_REG_CAPS_PTR:
            return dev->is_agp ? RADEON_PCI_CAP_PTR : RADEON_AGP_NEXT_PTR;
        case PCI_REG_INT_LINE:
            return dev->pci_regs[PCI_REG_INT_LINE];
        case PCI_REG_INT_PIN:
            return PCI_INTA;
        case PCI_REG_MIN_GRANT:
            return 0x08;
        case PCI_REG_MAX_LAT:
            return 0x00;

        /* AGP capability (AGP board only) */
        case 0x50:
            return dev->is_agp ? RADEON_AGP_CAP_ID : 0x00;
        case 0x51:
            return dev->is_agp ? RADEON_AGP_NEXT_PTR : 0x00;
        case 0x52:
            return dev->is_agp ? RADEON_AGP_REV : 0x00;
        case 0x53:
            return 0x00;
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57:
            return dev->is_agp ? (uint8_t) (RADEON_AGP_STATUS >> ((addr - 0x54) * 8)) : 0x00;
        case 0x58:
        case 0x59:
        case 0x5a:
        case 0x5b:
            if (!dev->is_agp)
                return 0x00;
            return (dev->pci_regs[addr] | (uint8_t) (RADEON_AGP_COMMAND_SBA_EN >> ((addr - 0x58) * 8))) & 0xff;

        /* Power Management capability */
        case 0x5c:
            return RADEON_PMI_CAP_ID;
        case 0x5d:
            return 0x00;
        case 0x5e:
            return RADEON_PMI_PMC & 0xff;
        case 0x5f:
            return RADEON_PMI_PMC >> 8;
        case 0x60:
            return dev->pci_regs[addr] & 0x03;

        default:
            return 0x00;
    }
}

static void
radeon_pci_write(UNUSED(int func), int addr, UNUSED(int len), uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    switch (addr) {
        case PCI_REG_COMMAND:
            dev->pci_regs[PCI_REG_COMMAND] = val & 0x27;
            radeon_update_mappings(dev);
            radeon_io_set(dev);
            break;
        case PCI_REG_COMMAND_H:
            dev->pci_regs[PCI_REG_COMMAND_H] = val & PCI_COMMAND_H_FAST_B2B;
            break;
        case PCI_REG_CACHELINE_SIZE:
        case PCI_REG_LATENCY_TIMER:
            dev->pci_regs[addr] = val;
            break;
        case PCI_REG_BAR0_BYTE3:
            dev->lfb_base = ((uint32_t) val << 24) & ~(dev->lfb_size - 1u);
            radeon_update_mappings(dev);
            break;
        case PCI_REG_BAR1_BYTE1:
            dev->io_base = ((dev->io_base & 0xffff00ffu) | ((uint32_t) val << 8)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case PCI_REG_BAR1_BYTE2:
            dev->io_base = ((dev->io_base & 0xff00ffffu) | ((uint32_t) val << 16)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case PCI_REG_BAR1_BYTE3:
            dev->io_base = ((dev->io_base & 0x00ffffffu) | ((uint32_t) val << 24)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case 0x1a:
            dev->mmio_base = ((dev->mmio_base & 0xff00ffffu) | ((uint32_t) val << 16)) & 0xffff0000u;
            radeon_update_mappings(dev);
            break;
        case 0x1b:
            dev->mmio_base = ((dev->mmio_base & 0x00ffffffu) | ((uint32_t) val << 24)) & 0xffff0000u;
            radeon_update_mappings(dev);
            break;
        case PCI_REG_ROM_BAR_BYTE0:
        case PCI_REG_ROM_BAR_BYTE2:
        case PCI_REG_ROM_BAR_BYTE3:
            if (!dev->has_bios_rom)
                return;
            dev->pci_regs[addr] = (addr == PCI_REG_ROM_BAR_BYTE2) ? (val & 0xfe) : val;
            if (dev->pci_regs[PCI_REG_ROM_BAR_BYTE0] & 0x01) {
                uint32_t romaddr = ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE3] << 24)
                    | ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE2] << 16);
                radeon_log("RADEON PCI: ROM BAR enabled at 0x%08x\n", romaddr);
                mem_mapping_set_addr(&dev->bios_rom.mapping, romaddr, RADEON_ROM_SIZE);
                mem_mapping_enable(&dev->bios_rom.mapping);
            } else {
                mem_mapping_disable(&dev->bios_rom.mapping);
            }
            break;
        case PCI_REG_INT_LINE:
            dev->pci_regs[PCI_REG_INT_LINE] = val;
            break;
        case 0x4c:
        case 0x4d:
            dev->pci_subsys_vendor = (addr == 0x4c)
                ? (uint16_t) ((dev->pci_subsys_vendor & 0xff00u) | val)
                : (uint16_t) ((dev->pci_subsys_vendor & 0x00ffu) | ((uint16_t) val << 8));
            break;
        case 0x4e:
        case 0x4f:
            dev->pci_subsys_id = (addr == 0x4e)
                ? (uint16_t) ((dev->pci_subsys_id & 0xff00u) | val)
                : (uint16_t) ((dev->pci_subsys_id & 0x00ffu) | ((uint16_t) val << 8));
            break;
        case 0x58:
        case 0x59:
        case 0x5a:
        case 0x5b:
            if (dev->is_agp)
                dev->pci_regs[addr] = val & (uint8_t) ((RADEON_AGP_COMMAND_MASK >> ((addr - 0x58) * 8)) & 0xffu);
            break;
        case 0x60:
            dev->pci_regs[addr] = val & 0x03;
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Lifecycle.                                                          */
/* ------------------------------------------------------------------ */
static void
radeon_subsys_straps(radeon_t *dev)
{
    const uint8_t *rom = dev->has_bios_rom ? dev->bios_rom.rom : NULL;

    if (rom && dev->bios_rom.sz >= RADEON_ROM_STRAP_SUBSYS + 4) {
        rom += RADEON_ROM_STRAP_SUBSYS;
        dev->pci_subsys_vendor = (uint16_t) (rom[0] | (rom[1] << 8));
        dev->pci_subsys_id     = (uint16_t) (rom[2] | (rom[3] << 8));
    } else {
        dev->pci_subsys_vendor = RADEON_PCI_VENDOR;
        dev->pci_subsys_id     = 0x0038;
    }
}

static void
radeon_reset(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    radeon_subsys_straps(dev);

    dev->mm_index = 0;
    memset(dev->bios_scratch, 0, sizeof(dev->bios_scratch));
    dev->gen_int_cntl   = 0;
    dev->gen_int_status = RADEON_GUI_IDLE_MASK;
    radeon_gen_int_update(dev);

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[PCI_REG_INT_LINE] = 0xff;
    dev->lfb_base                   = 0;
    dev->io_base                    = 0;
    dev->mmio_base                  = 0;
    radeon_update_mappings(dev);
    radeon_io_set(dev);
    if (dev->has_bios_rom)
        mem_mapping_disable(&dev->bios_rom.mapping);

    dev->bus_cntl        = RADEON_BUS_CNTL_DEFAULT;
    dev->bus_cntl1       = 0;
    dev->config_cntl     = dev->vga_disabled ? RADEON_CFG_VGA_IO_DIS : 0;
    dev->config_bonds    = 0;
    dev->config_memsize  = dev->vram_size & 0x1fffffffu;
    dev->host_path_cntl  = 0;
    dev->rbbm_soft_reset = 0;
    dev->rbbm_cntl       = 0x0000000fu;
    dev->test_debug_cntl = 0;
    dev->test_debug_mux  = 0;
    dev->se_cntl_status  = 0;

    /* R100 128-bit SDR / R200 128-bit DDR memory controller defaults (2 channels). */
    dev->mem_cntl           = 0x00000001u; /* 2 channels (128-bit) */
    dev->mem_timing_cntl    = 0x00000000u;
    dev->mc_fb_location     = ((dev->vram_size - 1u) & 0xffff0000u); /* [0 .. vram_size-1] */
    dev->mc_agp_location    = 0x00ffffffu;                           /* disabled by default */
    dev->mem_init_lat_timer = 0x34444444u;
    dev->mem_sdram_mode_reg = dev->is_r200 ? 0x60000000u : 0x20000000u; /* bit 30 = DDR */
    dev->mem_refresh_cntl   = 0x00000000u;
    dev->r200.mc_agp_base_2 = 0;
    dev->agp_base           = 0;
    dev->agp_cntl           = 0x000e0000u;
    dev->aic_cntl           = 0;
    dev->aic_pt_base        = 0;
    dev->aic_lo_addr        = 0;
    dev->aic_hi_addr        = 0;
    dev->aic_tlb_addr       = 0;
    dev->aic_tlb_data       = 0;

    dev->surface_cntl = 0;
    memset(dev->surf_lower, 0, sizeof(dev->surf_lower));
    memset(dev->surf_upper, 0, sizeof(dev->surf_upper));
    memset(dev->surf_info, 0, sizeof(dev->surf_info));

    dev->gpio_vga_ddc  = 0;
    dev->gpio_dvi_ddc  = 0;
    dev->gpio_monid    = 0;
    dev->gpio_crt2_ddc = 0;
    i2c_gpio_set(dev->i2c, 1, 1);
    dev->i2c_cntl_0 = 0;
    dev->i2c_cntl_1 = 0;

    radeon_cp_reset(dev);
    radeon_display_reset(dev);
    radeon_2d_reset(dev);
    radeon_3d_reset(dev);
    radeon_vga_decode_update(dev);
}

static int
radeon_pm4_stream_save(snapshot_stream_t *s, const radeon_pm4_stream_t *st)
{
    if (snap_write_pod(s, st->state) < 0 ||
        snap_write_pod(s, st->reg) < 0 ||
        snap_write_pod(s, st->reg1) < 0 ||
        snap_write_pod(s, st->one_reg) < 0 ||
        snap_write_pod(s, st->opcode) < 0 ||
        snap_write_pod(s, st->remain) < 0 ||
        snap_write_pod(s, st->count) < 0 ||
        snap_write_pod(s, st->idx) < 0)
        return -1;
    uint32_t save_n = (st->buf != NULL && st->idx <= RADEON_PM4_MAX_PAYLOAD) ? st->idx : 0;
    if (snap_write_u32(s, save_n) < 0)
        return -1;
    if (save_n > 0 && snap_write(s, st->buf, (size_t) save_n * sizeof(uint32_t)) < 0)
        return -1;
    return 0;
}

static int
radeon_pm4_stream_load(snapshot_stream_t *s, radeon_pm4_stream_t *st)
{
    uint32_t save_n = 0;
    if (snap_read_pod(s, st->state) < 0 ||
        snap_read_pod(s, st->reg) < 0 ||
        snap_read_pod(s, st->reg1) < 0 ||
        snap_read_pod(s, st->one_reg) < 0 ||
        snap_read_pod(s, st->opcode) < 0 ||
        snap_read_pod(s, st->remain) < 0 ||
        snap_read_pod(s, st->count) < 0 ||
        snap_read_pod(s, st->idx) < 0 ||
        snap_read_u32(s, &save_n) < 0)
        return -1;
    if (save_n > RADEON_PM4_MAX_PAYLOAD)
        return -1;
    if (save_n > 0) {
        if (st->buf == NULL)
            return -1;
        if (snap_read(s, st->buf, (size_t) save_n * sizeof(uint32_t)) < 0)
            return -1;
    }
    return 0;
}

static void
radeon_snapshot_pre_save(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    /* Drain scanout worker + Vulkan async/direct_fb/fast-clear/RT so svga.vram is 100% coherent. */
    radeon_display_scanout_wait(dev);
    radeon_3d_finish_async(dev);
    radeon_3d_materialize_direct_fb(dev);
    radeon_2d_materialize_fast_clear(dev);
    radeon_3d_flush_vram(dev);
}

static void
radeon_snapshot_post_load(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    if (dev->r3d.vk != NULL)
        radeon_vk_reset(dev->r3d.vk);
    radeon_3d_imm_reset(dev);
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    radeon_mark_vram_dirty_blocks(dev, 0, dev->vram_size);
    dev->r3d.rt_dirty_from_vram = 1;
    dev->r3d.zb_dirty_from_vram = 1;
    dev->r3d.tex_gen++;
    dev->r3d.ubo_gen++;
    dev->r3d.pvs_code_gen++;
    dev->r3d.zb_fast_clear = 0;
    dev->svga.fullchange = dev->svga.monitor->mon_changeframecount;
}

static int
radeon_snapshot_save(snapshot_stream_t *s, void *priv)
{
    const radeon_t *dev = (const radeon_t *) priv;

    if (snap_write_pod(s, dev->pci_regs) < 0 ||
        snap_write_pod(s, dev->pci_subsys_vendor) < 0 ||
        snap_write_pod(s, dev->pci_subsys_id) < 0 ||
        snap_write_pod(s, dev->vga_disabled) < 0 ||
        snap_write_pod(s, dev->lfb_base) < 0 ||
        snap_write_pod(s, dev->io_base) < 0 ||
        snap_write_pod(s, dev->mmio_base) < 0 ||
        snap_write(s, &dev->mm_index, offsetof(radeon_t, i2c) - offsetof(radeon_t, mm_index)) < 0 ||
        snap_write_pod(s, dev->i2c_cntl_0) < 0 ||
        snap_write_pod(s, dev->i2c_cntl_1) < 0 ||
        snap_write(s, &dev->clock_cntl_index, offsetof(radeon_t, vline_timer) - offsetof(radeon_t, clock_cntl_index)) < 0 ||
        snap_write(s, &dev->cp_rb_base, offsetof(radeon_t, cp_ring_stream) - offsetof(radeon_t, cp_rb_base)) < 0 ||
        radeon_pm4_stream_save(s, &dev->cp_ring_stream) < 0 ||
        radeon_pm4_stream_save(s, &dev->cp_pri_stream) < 0 ||
        radeon_pm4_stream_save(s, &dev->cp_ind_stream) < 0 ||
        radeon_pm4_stream_save(s, &dev->cp_ib_stream) < 0 ||
        snap_write(s, &dev->default_offset, offsetof(radeon_t, r3d) - offsetof(radeon_t, default_offset)) < 0 ||
        snap_write(s, &dev->r3d.pp_cntl, offsetof(radeon_t, r3d.scratch_verts) - offsetof(radeon_t, r3d.pp_cntl)) < 0 ||
        snap_write(s, &dev->r3d.rt_dirty_from_vram,
                   offsetof(radeon_t, r3d.perf_hostdata_bytes) - offsetof(radeon_t, r3d.rt_dirty_from_vram)) < 0)
        return -1;
    if (dev->is_r200 && snap_write_pod(s, dev->r200) < 0)
        return -1;
    if (snap_write_pod(s, dev->r3d.fog_table_idx) < 0 ||
        snap_write_pod(s, dev->r3d.se_fog_w_scale) < 0 ||
        snap_write_pod(s, dev->r3d.se_fog_w_offset) < 0 ||
        snap_write_pod(s, dev->r3d.fog_table) < 0)
        return -1;
    return 0;
}

static int
radeon_snapshot_load(snapshot_stream_t *s, void *priv, uint32_t version)
{
    if (version < 1 || version > 3)
        return -1;
    radeon_t *dev = (radeon_t *) priv;

    radeon_display_scanout_wait(dev);
    if (dev->r3d.vk != NULL)
        radeon_vk_reset(dev->r3d.vk);

    if (snap_read_pod(s, dev->pci_regs) < 0 ||
        snap_read_pod(s, dev->pci_subsys_vendor) < 0 ||
        snap_read_pod(s, dev->pci_subsys_id) < 0 ||
        snap_read_pod(s, dev->vga_disabled) < 0 ||
        snap_read_pod(s, dev->lfb_base) < 0 ||
        snap_read_pod(s, dev->io_base) < 0 ||
        snap_read_pod(s, dev->mmio_base) < 0 ||
        snap_read(s, &dev->mm_index, offsetof(radeon_t, i2c) - offsetof(radeon_t, mm_index)) < 0 ||
        snap_read_pod(s, dev->i2c_cntl_0) < 0 ||
        snap_read_pod(s, dev->i2c_cntl_1) < 0 ||
        snap_read(s, &dev->clock_cntl_index, offsetof(radeon_t, vline_timer) - offsetof(radeon_t, clock_cntl_index)) < 0 ||
        snap_read(s, &dev->cp_rb_base, offsetof(radeon_t, cp_ring_stream) - offsetof(radeon_t, cp_rb_base)) < 0 ||
        radeon_pm4_stream_load(s, &dev->cp_ring_stream) < 0 ||
        radeon_pm4_stream_load(s, &dev->cp_pri_stream) < 0 ||
        radeon_pm4_stream_load(s, &dev->cp_ind_stream) < 0 ||
        radeon_pm4_stream_load(s, &dev->cp_ib_stream) < 0 ||
        snap_read(s, &dev->default_offset, offsetof(radeon_t, r3d) - offsetof(radeon_t, default_offset)) < 0 ||
        snap_read(s, &dev->r3d.pp_cntl, offsetof(radeon_t, r3d.scratch_verts) - offsetof(radeon_t, r3d.pp_cntl)) < 0)
        return -1;

    if (version == 1) {
        /* v1 snapshots stored ephemeral vram_block_gen[1024] between lfb_last_dirty_block and ubo_gen. */
        uint32_t old_gen[1024];
        if (snap_read(s, &dev->r3d.rt_dirty_from_vram,
                      offsetof(radeon_t, r3d.ubo_gen) - offsetof(radeon_t, r3d.rt_dirty_from_vram)) < 0 ||
            snap_read(s, old_gen, sizeof(old_gen)) < 0 ||
            snap_read(s, &dev->r3d.ubo_gen,
                      offsetof(radeon_t, r3d.perf_hostdata_bytes) - offsetof(radeon_t, r3d.ubo_gen)) < 0)
            return -1;
    } else {
        if (snap_read(s, &dev->r3d.rt_dirty_from_vram,
                      offsetof(radeon_t, r3d.perf_hostdata_bytes) - offsetof(radeon_t, r3d.rt_dirty_from_vram)) < 0)
            return -1;
        if (dev->is_r200 && snap_read_pod(s, dev->r200) < 0)
            return -1;
    }

    if (version >= 3) {
        if (snap_read_pod(s, dev->r3d.fog_table_idx) < 0 ||
            snap_read_pod(s, dev->r3d.se_fog_w_scale) < 0 ||
            snap_read_pod(s, dev->r3d.se_fog_w_offset) < 0 ||
            snap_read_pod(s, dev->r3d.fog_table) < 0)
            return -1;
    } else {
        radeon_3d_reset_fog_table(dev);
    }

    /* Re-apply PCI BAR, ROM BAR, I/O, VGA decode, banking, DAC, and IRQ state. */
    radeon_update_mappings(dev);
    radeon_io_set(dev);
    if (dev->has_bios_rom) {
        if (dev->pci_regs[PCI_REG_ROM_BAR_BYTE0] & 0x01) {
            uint32_t romaddr = ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE3] << 24)
                | ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE2] << 16);
            mem_mapping_set_addr(&dev->bios_rom.mapping, romaddr, RADEON_ROM_SIZE);
            mem_mapping_enable(&dev->bios_rom.mapping);
        } else {
            mem_mapping_disable(&dev->bios_rom.mapping);
        }
    }
    radeon_vga_decode_update(dev);
    radeon_update_banking(dev);
    radeon_dac_mask_apply(dev);
    radeon_gen_int_update(dev);
    radeon_3d_update_rt_bounds(dev);
    dev->r3d.direct_fb[0].valid = 0;
    dev->r3d.direct_fb[1].valid = 0;
    dev->r3d.async_rb_pending   = 0;
    dev->r3d.cp_drain_gen++;
    dev->r3d.mc_pg_cache_gen = 0u;
    memset(dev->r3d.ib_minmax_cache, 0, sizeof(dev->r3d.ib_minmax_cache));
    svga_recalctimings(&dev->svga);
    return 0;
}

static void *
radeon_init(const device_t *info)
{
    radeon_t   *dev  = calloc(1, sizeof(radeon_t));
    svga_t     *svga = &dev->svga;
    const char *log  = getenv("RADEON_LOG");

    if (log && log[0])
        radeon_do_log = strcmp(log, "0") != 0;

    dev->pci_slot      = 0xff;
    dev->is_agp        = !!(info->flags & DEVICE_AGP);
    dev->is_r200       = (info->local != 0);
    dev->pci_device_id = dev->is_r200 ? RADEON_PCI_DEVICE_R200_QL : RADEON_PCI_DEVICE_R100_QD;
    dev->ref_freq_hz   = RADEON_REF_FREQ_HZ;
    dev->vga_disabled  = (device_get_instance() > 1);
    dev->has_bios_rom  = 1;

    int cfg_vram_mb = device_get_config_int("memory");
    if (dev->is_r200) {
        if (cfg_vram_mb != 64 && cfg_vram_mb != 128)
            cfg_vram_mb = 64;
    } else {
        if (cfg_vram_mb != 32 && cfg_vram_mb != 64)
            cfg_vram_mb = 64;
    }
    dev->vram_size = (uint32_t) cfg_vram_mb << 20;
    dev->vram_mask = dev->vram_size - 1u;
    dev->lfb_size  = (dev->vram_size <= RADEON_LFB_SIZE) ? RADEON_LFB_SIZE : RADEON_LFB_SIZE_128MB;

    video_inform_card(&svga->timing, dev->is_agp ? &timing_radeon_agp : &timing_radeon_pci, VIDEO_FLAG_TYPE_SPECIAL, video_monitor_pending);

    svga_init(info, svga, dev, dev->vram_size,
              radeon_recalctimings,
              radeon_vga_in, radeon_vga_out,
              radeon_hwcursor_draw, NULL);
    svga->vsync_callback     = radeon_vsync_callback;
    svga->vblank_start       = radeon_vblank_start;
    svga->conv_16to32        = radeon_conv_16to32;
    svga->hwcursor.cur_xsize = 64;
    svga->hwcursor.cur_ysize = 64;
    svga->adv_flags |= FLAG_PANNING_ATI;
    timer_add(&dev->vline_timer, radeon_vline_timer, dev, 0);

    dev->i2c = i2c_gpio_init("ddc_ati_radeon");
    dev->ddc = ddc_init_ex(i2c_gpio_get_bus(dev->i2c),
                           ddc_edid_hires_crt, sizeof(ddc_edid_hires_crt));

    mem_mapping_add(&dev->lfb_mapping, 0, 0,
                    radeon_lfb_readb, radeon_lfb_readw, radeon_lfb_readl,
                    radeon_lfb_writeb, radeon_lfb_writew, radeon_lfb_writel,
                    NULL, MEM_MAPPING_EXTERNAL, dev);
    mem_mapping_set_write_l_run(&dev->lfb_mapping, radeon_lfb_write_l_run);
    mem_mapping_set_read_l_run(&dev->lfb_mapping, radeon_lfb_read_l_run);
    mem_mapping_set_copy_l_run(&dev->lfb_mapping, radeon_lfb_copy_l_run);
    mem_mapping_add(&dev->mmio_mapping, 0, 0,
                    radeon_mmio_readb, radeon_mmio_readw, radeon_mmio_readl,
                    radeon_mmio_writeb, radeon_mmio_writew, radeon_mmio_writel,
                    NULL, MEM_MAPPING_EXTERNAL, dev);
    mem_mapping_disable(&dev->lfb_mapping);
    mem_mapping_disable(&dev->mmio_mapping);

    const char *rom_path = RADEON_ROM_PATH_7200;
    if (dev->is_r200) {
        rom_path = rom_present(RADEON_ROM_PATH_8500_AIW) ? RADEON_ROM_PATH_8500_AIW : RADEON_ROM_PATH_8500;
    }
    rom_init(&dev->bios_rom, rom_path,
             0xc0000, RADEON_ROM_SIZE, RADEON_ROM_SIZE - 1u, 0, MEM_MAPPING_EXTERNAL);
    if (dev->bios_rom.rom && dev->bios_rom.sz >= 0x180) {
        uint8_t *rom    = dev->bios_rom.rom;
        uint32_t rom_sz = (uint32_t) rom[2] * 512u;
        if (rom_sz >= 0x180u && rom_sz <= (uint32_t) dev->bios_rom.sz
            && rom[0] == 0x55 && rom[1] == 0xaa) {
            int rom_patched = 0;
            /* Auto-detect PCI device ID from PCIR header on R200 (supports 0x4242 AIW, 0x514C, 0x514D). */
            if (dev->is_r200) {
                uint32_t pcir_off = (uint32_t) (rom[0x18] | (rom[0x19] << 8));
                if (pcir_off + 8u <= rom_sz && memcmp(&rom[pcir_off], "PCIR", 4) == 0) {
                    uint16_t vid = (uint16_t) (rom[pcir_off + 4] | (rom[pcir_off + 5] << 8));
                    uint16_t did = (uint16_t) (rom[pcir_off + 6] | (rom[pcir_off + 7] << 8));
                    if (vid == RADEON_PCI_VENDOR && did != 0)
                        dev->pci_device_id = did;
                }
            }
            /* Some Radeon .VBI dumps were captured from post-POST shadow RAM with
             * non-zero cached BDF/CS/BAR1 (at 0x130..0x135 on R100, or ati_hdr+0x16
             * on R200). When non-zero, the VBIOS skips querying BAR1 via INT 1Ah and
             * writes BIOS_1_SCRATCH to the stale I/O port (e.g. 0xD000), hanging any
             * board that assigns BAR1 elsewhere (such as 0xD800 on ASUS P3B-F). */
            uint32_t cache_off = 0x130u;
            if (dev->is_r200) {
                uint32_t ati_hdr = (uint32_t) (rom[0x48] | (rom[0x49] << 8));
                cache_off        = ati_hdr + 0x16u;
            }
            if (cache_off + 6u <= rom_sz
                && (rom[cache_off] != 0 || rom[cache_off + 1] != 0)
                && rom[cache_off + 2] == 0x00 && rom[cache_off + 3] == 0xc0) {
                memset(&rom[cache_off], 0, 6);
                rom_patched = 1;
            }
            /* The AIW Radeon 8500DV post-POST VBI dump also contains a 6-byte unreal-mode
             * companion-chip init call (0x632: call 0x777e; call 0x77ce) targeting a stale
             * BAR2 (0xed120000) that leaves FS in 4 GB unreal mode without restoring it,
             * breaking Win98SE EMM386/VMM32 real-mode MCB walking. Skip it cleanly. */
            if (dev->is_r200 && rom_sz > 0x7800u
                && rom[0x632] == 0xe8 && rom[0x633] == 0x49 && rom[0x634] == 0x71
                && rom[0x635] == 0xe8 && rom[0x636] == 0x96 && rom[0x637] == 0x71
                && rom[0x77ca] == 0x12 && rom[0x77cb] == 0xed) {
                memset(&rom[0x632], 0x90, 6);
                rom_patched = 1;
            }
            if (rom_patched) {
                uint8_t sum = 0;
                for (uint32_t i = 0; i < rom_sz - 1u; i++)
                    sum = (uint8_t) (sum + rom[i]);
                rom[rom_sz - 1u] = (uint8_t) (0u - sum);
            }
        }
    }
    mem_mapping_set_handler(&dev->bios_rom.mapping,
                            radeon_rom_readb, radeon_rom_readw, radeon_rom_readl,
                            NULL, NULL, NULL);
    mem_mapping_set_p(&dev->bios_rom.mapping, dev);
    mem_mapping_disable(&dev->bios_rom.mapping);

    radeon_cp_init(dev);
    radeon_3d_init(dev);
    radeon_reset(dev);

    pci_add_card(dev->is_agp ? PCI_ADD_AGP : PCI_ADD_NORMAL,
                 radeon_pci_read, radeon_pci_write, dev, &dev->pci_slot);

    snapshot_register("RADEON", 3, radeon_snapshot_save, radeon_snapshot_load, dev);
    snapshot_register_quiesce(radeon_snapshot_pre_save, radeon_snapshot_post_load, dev);

    radeon_log("RADEON %s: initialized (%s, %d MB VRAM, LFB %u MB, PCI %04x:%04x subsys %04x:%04x, ROM %s)\n",
               dev->is_r200 ? "R200" : "R100",
               dev->is_agp ? "AGP" : "PCI", cfg_vram_mb, dev->lfb_size >> 20,
               RADEON_PCI_VENDOR, dev->pci_device_id,
               dev->pci_subsys_vendor, dev->pci_subsys_id, rom_path);

    return dev;
}

static void
radeon_close(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    radeon_display_close(dev);
    radeon_3d_close(dev);
    radeon_cp_close(dev);
    radeon_io_remove(dev);
    io_removehandler(0x03a0, 0x0040,
                     radeon_vga_in, NULL, NULL,
                     radeon_vga_out, NULL, NULL, dev);
    ddc_close(dev->ddc);
    i2c_gpio_close(dev->i2c);
    svga_close(&dev->svga);
    free(dev);
}

static int
radeon_available(void)
{
    return rom_present(RADEON_ROM_PATH_7200);
}

static int
radeon_8500_available(void)
{
    return rom_present(RADEON_ROM_PATH_8500_AIW) || rom_present(RADEON_ROM_PATH_8500);
}

static void
radeon_speed_changed(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    svga_recalctimings(&dev->svga);
}

static void
radeon_force_redraw(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    dev->svga.fullchange = dev->svga.monitor->mon_changeframecount;
}

/* clang-format off */
static const device_config_t radeon_7200_config[] = {
    {
        .name           = "memory",
        .description    = "Memory size",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 64,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "32 MB", .value = 32 },
            { .description = "64 MB", .value = 64 },
            { .description = ""                   }
        },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};

const device_t ati_radeon_7200_pci_device = {
    .name          = "ATI Radeon 7200 PCI (R100)",
    .internal_name = "ati_radeon_7200_pci",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = radeon_init,
    .close         = radeon_close,
    .reset         = radeon_reset,
    .available     = radeon_available,
    .speed_changed = radeon_speed_changed,
    .force_redraw  = radeon_force_redraw,
    .config        = radeon_7200_config
};

const device_t ati_radeon_7200_agp_device = {
    .name          = "ATI Radeon 7200 AGP (R100)",
    .internal_name = "ati_radeon_7200_agp",
    .flags         = DEVICE_AGP,
    .local         = 0,
    .init          = radeon_init,
    .close         = radeon_close,
    .reset         = radeon_reset,
    .available     = radeon_available,
    .speed_changed = radeon_speed_changed,
    .force_redraw  = radeon_force_redraw,
    .config        = radeon_7200_config
};

static const device_config_t radeon_8500_config[] = {
    {
        .name           = "memory",
        .description    = "Memory size",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 64,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "64 MB",  .value = 64  },
            { .description = "128 MB", .value = 128 },
            { .description = ""                     }
        },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};

const device_t ati_radeon_8500_agp_device = {
    .name          = "ATI Radeon 8500 AGP (R200)",
    .internal_name = "ati_radeon_8500_agp",
    .flags         = DEVICE_AGP,
    .local         = 1,
    .init          = radeon_init,
    .close         = radeon_close,
    .reset         = radeon_reset,
    .available     = radeon_8500_available,
    .speed_changed = radeon_speed_changed,
    .force_redraw  = radeon_force_redraw,
    .config        = radeon_8500_config
};
/* clang-format on */
