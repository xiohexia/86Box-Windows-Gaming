/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- Command Processor (CP), PM4
 *          packet parser (Type-0/1/2/3), Ring Buffer, CSQ PIO apertures,
 *          Indirect Buffers, SCRATCH writeback, and PCI GART (AIC).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/mem.h>
#include <86box/agpgart.h>
#include <86box/pci.h>
#include <86box/plat.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_ati_radeon.h>

/* ------------------------------------------------------------------ */
/* Memory Controller + PCI GART (AIC) host/VRAM access.                */
/* ------------------------------------------------------------------ */
static int
radeon_mc_resolve_host_phys(const radeon_t *dev, uint32_t mc_addr, uint32_t *out_phys)
{
    /* PCI GART (AIC): 4 KB pages indexed from AIC_LO_ADDR..AIC_HI_ADDR. */
    if ((dev->aic_cntl & RADEON_PCIGART_TRANSLATE_EN) && dev->aic_pt_base
        && mc_addr >= dev->aic_lo_addr && mc_addr <= dev->aic_hi_addr) {
        uint32_t page_idx = (mc_addr - dev->aic_lo_addr) >> 12;
        uint32_t pte_addr = (dev->aic_pt_base & 0xfffff000u) + (page_idx << 2);
        uint32_t pte      = 0;

        dma_bm_read(pte_addr, (uint8_t *) &pte, 4, 4);
        *out_phys = (pte & 0xfffff000u) | (mc_addr & 0x0fffu);
        if (radeon_do_log) {
            static uint32_t gart_logs = 0;
            if (gart_logs < 8u) {
                gart_logs++;
                radeon_log("RADEON GART: mc=0x%08x pte_addr=0x%08x pte=0x%08x -> phys=0x%08x\n",
                           mc_addr, pte_addr, pte, *out_phys);
            }
        }
        return 1;
    }

    /* AGP aperture (MC_AGP_LOCATION -> host AGP_BASE, translated by chipset AGP GART). */
    if (dev->is_agp && dev->agp_base) {
        uint32_t agp_lo = dev->mc_agp_location & 0xffffu;
        uint32_t agp_hi = (dev->mc_agp_location >> 16) & 0xffffu;
        if (agp_hi >= agp_lo) {
            uint32_t agp_start = agp_lo << 16;
            uint32_t agp_end   = (agp_hi << 16) | 0xffffu;
            if (mc_addr >= agp_start && mc_addr <= agp_end) {
                *out_phys = (dev->agp_base & 0xffff0000u) + (mc_addr - agp_start);
                if (radeon_do_log) {
                    static uint32_t agp_logs = 0;
                    if (agp_logs < 8u) {
                        agp_logs++;
                        radeon_log("RADEON AGP: mc=0x%08x [0x%08x..0x%08x] base=0x%08x -> phys=0x%08x\n",
                                   mc_addr, agp_start, agp_end, dev->agp_base, *out_phys);
                    }
                }
                return 1;
            }
        }
    }

    /* Direct host physical address (bus-master ring / writeback / PCI DMA). */
    *out_phys = mc_addr;
    return 1;
}

uint32_t
radeon_mc_readl(radeon_t *dev, uint32_t mc_addr)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    if (mc_addr >= fb_start && mc_addr <= fb_end) {
        uint32_t off = (mc_addr - fb_start) & dev->vram_mask;
        if (off + 3u < dev->vram_size)
            return *(const uint32_t *) &dev->svga.vram[off];
        return 0;
    }

    uint32_t phys = 0;
    uint32_t val  = 0;
    if (radeon_mc_resolve_host_phys(dev, mc_addr, &phys))
        dma_bm_read(phys, (uint8_t *) &val, 4, 4);
    return val;
}

void
radeon_mc_writel(radeon_t *dev, uint32_t mc_addr, uint32_t val)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    if (mc_addr >= fb_start && mc_addr <= fb_end) {
        uint32_t off = (mc_addr - fb_start) & dev->vram_mask;
        if (off + 3u < dev->vram_size) {
            if (dev->r3d.vk && (radeon_vk_live_rt_2mb_mask & (1ull << ((off >> 21) & 63u))) != 0u)
                radeon_vk_sync_and_invalidate_vram_range(dev, mc_addr, mc_addr + 4u);
            *(uint32_t *) &dev->svga.vram[off] = val;
            dev->svga.changedvram[off >> 12]   = dev->svga.monitor->mon_changeframecount;
            dev->r3d.vram_block_gen[(off >> 16) & RADEON_VRAM_BLOCK_MASK]++;
        }
        return;
    }

    uint32_t phys = 0;
    if (radeon_mc_resolve_host_phys(dev, mc_addr, &phys))
        dma_bm_write(phys, (uint8_t *) &val, 4, 4);
}

const uint8_t *
radeon_mc_page_ptr(radeon_t *dev, uint32_t mc_addr)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);
    uint32_t page     = mc_addr & ~0x0fffu;

    if (page >= fb_start && page <= fb_end) {
        uint32_t off = (page - fb_start) & dev->vram_mask;
        if (off + 0x1000u <= dev->vram_size)
            return &dev->svga.vram[off];
        return NULL;
    }

    uint32_t cur_gen = dev->r3d.cp_drain_gen;
    if (cur_gen != 0u) {
        if (dev->r3d.mc_pg_cache_gen != cur_gen) {
            memset(dev->r3d.mc_pg_cache_tag, 0xff, sizeof(dev->r3d.mc_pg_cache_tag));
            dev->r3d.mc_pg_cache_gen = cur_gen;
        }
        uint32_t slot = (page >> 12) & 63u;
        if (dev->r3d.mc_pg_cache_tag[slot] == page)
            return dev->r3d.mc_pg_cache_ptr[slot];
        uint32_t       phys = 0;
        const uint8_t *ptr  = radeon_mc_resolve_host_phys(dev, page, &phys)
            ? agpgart_bus_ptr(phys, 0x1000u)
            : NULL;
        dev->r3d.mc_pg_cache_tag[slot] = page;
        dev->r3d.mc_pg_cache_ptr[slot] = ptr;
        return ptr;
    }

    uint32_t phys = 0;
    if (radeon_mc_resolve_host_phys(dev, page, &phys))
        return agpgart_bus_ptr(phys, 0x1000u);
    return NULL;
}

void
radeon_mc_read_bytes(radeon_t *dev, uint32_t mc_addr, uint8_t *dst, uint32_t len)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    while (len > 0) {
        if (mc_addr >= fb_start && mc_addr <= fb_end) {
            uint32_t off   = (mc_addr - fb_start) & dev->vram_mask;
            uint32_t avail = dev->vram_size - off;
            uint32_t chunk = (len < avail) ? len : avail;
            memcpy(dst, &dev->svga.vram[off], chunk);
            dst += chunk;
            mc_addr += chunk;
            len -= chunk;
        } else {
            /* Respect 4 KB page boundaries for PCI/AGP GART translation. */
            uint32_t page_rem = 0x1000u - (mc_addr & 0x0fffu);
            uint32_t chunk    = (len < page_rem) ? len : page_rem;
            uint32_t phys     = 0;
            if (radeon_mc_resolve_host_phys(dev, mc_addr, &phys)) {
                const uint8_t *host_ptr = agpgart_bus_ptr(phys, chunk);
                if (host_ptr)
                    memcpy(dst, host_ptr, chunk);
                else
                    dma_bm_read(phys, dst, (int) chunk, 4);
            } else {
                memset(dst, 0, chunk);
            }
            dst += chunk;
            mc_addr += chunk;
            len -= chunk;
        }
    }
}

void
radeon_mc_write_bytes(radeon_t *dev, uint32_t mc_addr, const uint8_t *src, uint32_t len)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    while (len > 0) {
        if (mc_addr >= fb_start && mc_addr <= fb_end) {
            uint32_t off   = (mc_addr - fb_start) & dev->vram_mask;
            uint32_t avail = dev->vram_size - off;
            uint32_t chunk = (len < avail) ? len : avail;
            if (dev->r3d.vk && (radeon_vk_live_rt_2mb_mask & radeon_vram_2mb_range_mask(off, off + chunk)) != 0u)
                radeon_vk_sync_and_invalidate_vram_range(dev, mc_addr, mc_addr + chunk);
            memcpy(&dev->svga.vram[off], src, chunk);
            uint32_t end_pg = (off + chunk - 1u) >> 12;
            for (uint32_t pg = off >> 12; pg <= end_pg; pg++)
                dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
            radeon_mark_vram_dirty_blocks(dev, off, chunk);
            dev->r3d.tex_gen++;
            src += chunk;
            mc_addr += chunk;
            len -= chunk;
        } else {
            uint32_t page_rem = 0x1000u - (mc_addr & 0x0fffu);
            uint32_t chunk    = (len < page_rem) ? len : page_rem;
            uint32_t phys     = 0;
            if (radeon_mc_resolve_host_phys(dev, mc_addr, &phys))
                dma_bm_write(phys, (uint8_t *) (uintptr_t) src, (int) chunk, 4);
            dev->r3d.cp_drain_gen++;
            src += chunk;
            mc_addr += chunk;
            len -= chunk;
        }
    }
}

/* ------------------------------------------------------------------ */
/* SCRATCH register writeback.                                         */
/* ------------------------------------------------------------------ */
void
radeon_scratch_write(radeon_t *dev, int idx, uint32_t val)
{
    if (idx < 0 || idx >= 8)
        return;
    /* Ensure any 3D render targeting host AGP/GART memory completes and writes back
       before publishing a CP fence in SCRATCH writeback RAM. */
    radeon_3d_flush_host_rt(dev);
    dev->scratch_reg[idx] = val;
    if ((dev->scratch_umsk & (1u << idx)) && dev->scratch_addr)
        radeon_mc_writel(dev, (dev->scratch_addr & ~3u) + ((uint32_t) idx << 2), val);
}

/* ------------------------------------------------------------------ */
/* PM4 Packet Stream Parser.                                           */
/* ------------------------------------------------------------------ */
static void radeon_pm4_stream_reset(radeon_pm4_stream_t *st);
static void radeon_pm4_push(radeon_t *dev, radeon_pm4_stream_t *st, uint32_t dw);

static uint32_t radeon_pm4_push_slice(radeon_t *dev, radeon_pm4_stream_t *st,
                                      const uint32_t *dws, uint32_t n, int stop_on_pflip);

static void
radeon_cp_ib_exec(radeon_t *dev, uint32_t ib_base, uint32_t count_dw)
{
    if (count_dw == 0 || count_dw > (1u << 20))
        return;
    if (dev->cp_ib_depth >= 4) {
        radeon_log("RADEON CP: IB nesting limit reached (base=0x%08x cnt=%u)\n", ib_base, count_dw);
        return;
    }

    radeon_pm4_stream_t  local_st;
    radeon_pm4_stream_t *st;
    if (dev->cp_ib_depth == 0) {
        st = &dev->cp_ib_stream;
        radeon_pm4_stream_reset(st);
    } else {
        memset(&local_st, 0, sizeof(local_st));
        local_st.buf = malloc(RADEON_PM4_MAX_PAYLOAD * sizeof(uint32_t));
        if (!local_st.buf)
            return;
        st = &local_st;
    }

    dev->cp_ib_depth++;
    uint32_t addr     = ib_base & ~3u;
    uint32_t rem      = count_dw;
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);
    uint32_t chunk_buf[1024];
    while (rem > 0u) {
        const uint32_t *slice;
        uint32_t        n;
        if (addr >= fb_start && addr <= fb_end) {
            uint32_t off   = (addr - fb_start) & dev->vram_mask;
            uint32_t avail = (dev->vram_size - off) >> 2;
            n              = (rem < avail) ? rem : avail;
            if (n > 0u) {
                slice = (const uint32_t *) &dev->svga.vram[off];
            } else {
                n = 1u;
                radeon_mc_read_bytes(dev, addr, (uint8_t *) chunk_buf, 4u);
                slice = chunk_buf;
            }
        } else {
            /* Zero-copy direct page pointer for AGP/RAM IBs (avoids 4 KB memcpy per page). */
            uint32_t page_dw = (0x1000u - (addr & 0x0fffu)) >> 2;
            if (page_dw == 0u)
                page_dw = 1024u;
            n = (rem < page_dw) ? rem : page_dw;
            if (n > 1024u)
                n = 1024u;
            const uint8_t *pg = radeon_mc_page_ptr(dev, addr);
            if (pg) {
                slice = (const uint32_t *) (pg + (addr & 0x0fffu));
            } else {
                radeon_mc_read_bytes(dev, addr, (uint8_t *) chunk_buf, n * 4u);
                slice = chunk_buf;
            }
        }
        uint32_t consumed = radeon_pm4_push_slice(dev, st, slice, n, dev->cp_ib_depth == 1);
        addr += consumed * 4u;
        rem  -= consumed;
        if (dev->cp_ib_depth == 1 && dev->cp_wait_pflip && dev->crtc_pflip_pending) {
            dev->cp_paused_ib_addr = addr;
            dev->cp_paused_ib_rem  = rem;
            dev->cp_ib_depth--;
            radeon_3d_flush(dev);
            return;
        }
    }
    dev->cp_ib_depth--;
    if (st == &local_st)
        free(local_st.buf);
}

static void
radeon_cp_ib_resume(radeon_t *dev)
{
    if (dev->cp_paused_ib_rem == 0u)
        return;

    uint32_t addr = dev->cp_paused_ib_addr;
    uint32_t rem  = dev->cp_paused_ib_rem;
    dev->cp_paused_ib_addr = 0;
    dev->cp_paused_ib_rem  = 0;

    dev->cp_ib_depth++;
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);
    uint32_t chunk_buf[1024];
    while (rem > 0u) {
        const uint32_t *slice;
        uint32_t        n;
        if (addr >= fb_start && addr <= fb_end) {
            uint32_t off   = (addr - fb_start) & dev->vram_mask;
            uint32_t avail = (dev->vram_size - off) >> 2;
            n              = (rem < avail) ? rem : avail;
            if (n > 0u) {
                slice = (const uint32_t *) &dev->svga.vram[off];
            } else {
                n = 1u;
                radeon_mc_read_bytes(dev, addr, (uint8_t *) chunk_buf, 4u);
                slice = chunk_buf;
            }
        } else {
            uint32_t page_dw = (0x1000u - (addr & 0x0fffu)) >> 2;
            if (page_dw == 0u)
                page_dw = 1024u;
            n = (rem < page_dw) ? rem : page_dw;
            if (n > 1024u)
                n = 1024u;
            const uint8_t *pg = radeon_mc_page_ptr(dev, addr);
            if (pg) {
                slice = (const uint32_t *) (pg + (addr & 0x0fffu));
            } else {
                radeon_mc_read_bytes(dev, addr, (uint8_t *) chunk_buf, n * 4u);
                slice = chunk_buf;
            }
        }
        uint32_t consumed = radeon_pm4_push_slice(dev, &dev->cp_ib_stream, slice, n, dev->cp_ib_depth == 1);
        addr += consumed * 4u;
        rem  -= consumed;
        if (dev->cp_ib_depth == 1 && dev->cp_wait_pflip && dev->crtc_pflip_pending) {
            dev->cp_paused_ib_addr = addr;
            dev->cp_paused_ib_rem  = rem;
            dev->cp_ib_depth--;
            radeon_3d_flush(dev);
            return;
        }
    }
    dev->cp_ib_depth--;
}

static void
radeon_pm4_dispatch_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count)
{
    switch (op) {
        case RADEON_PKT3_NOP:
        case RADEON_PKT3_LOAD_MICROCODE:
            return;

        case RADEON_PKT3_WAIT_FOR_IDLE:
            radeon_3d_flush_host_rt(dev);
            return;

        case 0x2d: /* PURGE pixel cache (no-op on coherent Vulkan RT) */
            return;

        case RADEON_PKT3_SET_SCISSORS:
            if (count >= 2) {
                if (radeon_do_log) {
                    static uint32_t ss_logs = 0;
                    if (ss_logs < 8u) {
                        ss_logs++;
                        radeon_log("RADEON CP PKT3: SET_SCISSORS tl=0x%08x br=0x%08x\n", pl[0], pl[1]);
                    }
                }
                radeon_reg_writel(dev, RADEON_SC_TOP_LEFT, pl[0]);
                radeon_reg_writel(dev, RADEON_SC_BOTTOM_RIGHT, pl[1]);
            }
            return;

        case RADEON_PKT3_LOAD_PALETTE:
            /* Loads the 2D scaler/CLUT palette (pl[0] = 1 for 16 entries, 2 for 256),
               NOT the CRTC display DAC LUT (which is programmed via MMIO PALETTE_DATA). */
            if (count >= 2) {
                uint32_t max = (pl[0] == 1u) ? 16u : 256u;
                uint32_t n   = count - 1u;
                if (n > max)
                    n = max;
                uint32_t hi  = 0u;
                uint32_t any = 0u;
                for (uint32_t i = 0; i < n; i++) {
                    hi  |= pl[i + 1u] >> 16;
                    any |= pl[i + 1u];
                }
                /* Win9x ATI2DRAG.DRV pre-packs LOAD_PALETTE entries directly into
                   15/16-bit destination pixel format (high 16 bits all zero) when
                   running at 15/16 bpp, whereas 24/32 bpp paths send 0x00RRGGBB.
                   Tag pre-packed 16-bit entries in bit 31 so r100_2d_clut_rect()
                   uses them verbatim without re-packing. */
                uint32_t crtc_dt  = (dev->crtc_gen_cntl >> 8) & 0x0fu;
                uint32_t dst_dt   = dev->dp_datatype & 0x0fu;
                int      is_16bpp = (crtc_dt == RADEON_DST_15BPP || crtc_dt == RADEON_DST_16BPP
                                     || dst_dt == RADEON_DST_15BPP || dst_dt == RADEON_DST_16BPP);
                uint32_t tag      = (hi == 0u && any != 0u && is_16bpp) ? 0x80000000u : 0u;
                for (uint32_t i = 0; i < n; i++)
                    dev->scl_palette[i] = (pl[i + 1u] & 0x00ffffffu) | tag;
                if (radeon_do_log) {
                    static uint32_t lp_logs = 0;
                    if (lp_logs < 8u) {
                        lp_logs++;
                        radeon_log("RADEON CP PKT3: LOAD_PALETTE(2D CLUT) cnt=%u fmt=0x%08x n=%u packed16=%d p0=0x%08x p1=0x%08x\n",
                                   count, pl[0], n, tag != 0u, pl[1], count > 2 ? pl[2] : 0u);
                    }
                }
            }
            return;

        default: {
            int ok = radeon_3d_pkt3(dev, op, pl, count);
            if (!ok)
                ok = radeon_2d_pkt3(dev, op, pl, count);
            static uint32_t seen_cnt = 0;
            if (radeon_do_log && seen_cnt < 64u) {
                static uint64_t seen_sig[64];
                uint32_t        gmc      = count > 0 ? pl[0] : 0u;
                uint32_t        dst_tag  = (dev->dst_offset == dev->default_offset) ? 1u : (dev->dst_offset >> 12);
                uint64_t        sig      = ((uint64_t) (op & 0xffu) << 56)
                    | ((uint64_t) (dst_tag & 0xffffu) << 40)
                    | ((uint64_t) (gmc & 0xffffffffu));
                int found = 0;
                for (uint32_t i = 0; i < seen_cnt; i++) {
                    if (seen_sig[i] == sig) {
                        found = 1;
                        break;
                    }
                }
                if (!found && seen_cnt < 64u) {
                    seen_sig[seen_cnt++] = sig;
                    radeon_log("RADEON CP PKT3[%u]: op=0x%02x ok=%d cnt=%u dst=0x%08x(p=%u) src=0x%08x(p=%u) sc=[%d,%d..%d,%d] wm=0x%08x pl=[%08x %08x %08x %08x %08x %08x %08x %08x]\n",
                               seen_cnt, op, ok, count, dev->dst_offset, dev->dst_pitch,
                               dev->src_offset, dev->src_pitch,
                               dev->sc_left, dev->sc_top, dev->sc_right, dev->sc_bottom,
                               dev->dp_write_mask,
                               count > 0 ? pl[0] : 0u, count > 1 ? pl[1] : 0u,
                               count > 2 ? pl[2] : 0u, count > 3 ? pl[3] : 0u,
                               count > 4 ? pl[4] : 0u, count > 5 ? pl[5] : 0u,
                               count > 6 ? pl[6] : 0u, count > 7 ? pl[7] : 0u);
                }
            }
            if (ok)
                return;
            if (radeon_do_log) {
                static uint8_t logged_op[256];
                if (!logged_op[op & 0xffu]) {
                    logged_op[op & 0xffu] = 1;
                    radeon_log("RADEON CP: unhandled PKT3 op=0x%02x count=%u pl0=0x%08x\n",
                               op, count, count ? pl[0] : 0u);
                }
            }
            return;
        }
    }
}

static void
radeon_pm4_stream_reset(radeon_pm4_stream_t *st)
{
    st->state   = 0;
    st->reg     = 0;
    st->reg1    = 0;
    st->one_reg = 0;
    st->opcode  = 0;
    st->remain  = 0;
    st->count   = 0;
    st->idx     = 0;
}

static void
radeon_pm4_push(radeon_t *dev, radeon_pm4_stream_t *st, uint32_t dw)
{
    if (st->state == 0) {
        uint32_t type = (dw >> 30) & 3u;
        if (type == 2u) {
            /* Type-2: 1-dword filler NOP. */
            return;
        }
        if (type == 0u) {
            /* Type-0: N consecutive (or single) register writes. */
            st->state   = 1;
            st->reg     = (dw & 0x1fffu) << 2;
            st->one_reg = (int) ((dw >> 15) & 1u);
            st->remain  = ((dw >> 16) & 0x3fffu) + 1u;
            return;
        }
        if (type == 1u) {
            /* Type-1: 2 independent register writes. */
            st->state  = 2;
            st->reg    = (dw & 0x7ffu) << 2;
            st->reg1   = ((dw >> 11) & 0x7ffu) << 2;
            st->remain = 2u;
            return;
        }
        /* Type-3: opcode + (count + 1) payload dwords. */
        st->state  = 3;
        st->opcode = (dw >> 8) & 0xffu;
        st->count  = ((dw >> 16) & 0x3fffu) + 1u;
        st->remain = st->count;
        st->idx    = 0;
        return;
    }

    if (st->state == 1) {
        uint32_t reg = st->reg;
        if (!st->one_reg)
            st->reg = (st->reg + 4u) & 0xfffcu;
        st->remain--;
        if (st->remain == 0)
            st->state = 0;
        if (radeon_do_log && (reg < RADEON_SCRATCH_REG0 || reg > RADEON_SCRATCH_REG7)) {
            static uint32_t pkt0_logs = 0;
            if (pkt0_logs < 16u) {
                pkt0_logs++;
                radeon_log("RADEON CP PKT0: [0x%04x] = 0x%08x\n", reg, dw);
            }
        }
        radeon_reg_writel(dev, reg, dw);
        return;
    }

    if (st->state == 2) {
        uint32_t reg = (st->remain == 2u) ? st->reg : st->reg1;
        st->remain--;
        if (st->remain == 0)
            st->state = 0;
        if (radeon_do_log && (reg < RADEON_SCRATCH_REG0 || reg > RADEON_SCRATCH_REG7)) {
            static uint32_t pkt0_logs = 0;
            if (pkt0_logs < 16u) {
                pkt0_logs++;
                radeon_log("RADEON CP PKT0: [0x%04x] = 0x%08x\n", reg, dw);
            }
        }
        radeon_reg_writel(dev, reg, dw);
        return;
    }

    /* Type-3 payload collection */
    if (st->buf && st->idx < RADEON_PM4_MAX_PAYLOAD)
        st->buf[st->idx] = dw;
    st->idx++;
    st->remain--;
    if (st->remain == 0) {
        uint32_t op  = st->opcode;
        uint32_t cnt = (st->count <= RADEON_PM4_MAX_PAYLOAD) ? st->count : RADEON_PM4_MAX_PAYLOAD;
        st->state    = 0;
        if (st->buf)
            radeon_pm4_dispatch_pkt3(dev, op, st->buf, cnt);
    }
}

static uint32_t
radeon_pm4_push_slice(radeon_t *dev, radeon_pm4_stream_t *st,
                      const uint32_t *dws, uint32_t n, int stop_on_pflip)
{
    uint32_t  i       = 0;
    const int is_r200 = dev->is_r200;
    while (i < n) {
        if (st->state == 0) {
            uint32_t ubo_dirty = 0u;
            while (i < n) {
                uint32_t dw   = dws[i++];
                uint32_t type = (dw >> 30) & 3u;
                if (type == 0u) {
                    uint32_t reg = (dw & 0x1fffu) << 2;
                    int      one = (int) ((dw >> 15) & 1u);
                    uint32_t cnt = ((dw >> 16) & 0x3fffu) + 1u;
                    /* Zero-roundtrip fast paths for contiguous 3D Type-0 register packets. */
                    if (cnt <= n - i) {
                        if (!one && reg >= RADEON_R200_LUT_BASE && (reg + cnt * 4u) <= RADEON_R200_LUT_END) {
                            if (is_r200) {
                                if (cnt == 1u) {
                                    uint32_t v    = dws[i++];
                                    uint32_t desc = radeon_r200_reg_lut[(reg - RADEON_R200_LUT_BASE) >> 2];
                                    if (desc > RADEON_R200_LUT_NOOP) {
                                        uint32_t *p   = (uint32_t *) ((uint8_t *) dev + (desc & RADEON_R200_LUT_OFF_MASK));
                                        uint32_t  old = *p;
                                        *p            = v;
                                        ubo_dirty    |= (desc >> 31) & (uint32_t) (old != v);
                                    } else if (desc == 0u) {
                                        if (reg == RADEON_SE_TCL_VECTOR_INDX_REG) {
                                            dev->r200.tcl_vec_indx = v;
                                            dev->r200.tcl_vec_comp = 0;
                                        } else {
                                            if (ubo_dirty) {
                                                dev->r3d.ubo_gen += ubo_dirty;
                                                ubo_dirty         = 0u;
                                            }
                                            if (!radeon_3d_write(dev, reg, v))
                                                radeon_reg_writel(dev, reg, v);
                                        }
                                    }
                                    continue;
                                }
                                if (cnt <= 16u) {
                                    uint32_t        lidx = (reg - RADEON_R200_LUT_BASE) >> 2;
                                    const uint32_t *src  = &dws[i];
                                    for (uint32_t k = 0u; k < cnt; k++) {
                                        uint32_t desc = radeon_r200_reg_lut[lidx + k];
                                        if (desc > RADEON_R200_LUT_NOOP) {
                                            uint32_t *p   = (uint32_t *) ((uint8_t *) dev + (desc & RADEON_R200_LUT_OFF_MASK));
                                            uint32_t  old = *p;
                                            uint32_t  v   = src[k];
                                            *p            = v;
                                            ubo_dirty    |= (desc >> 31) & (uint32_t) (old != v);
                                        } else if (desc == 0u) {
                                            uint32_t r = reg + k * 4u;
                                            uint32_t v = src[k];
                                            if (r == RADEON_SE_TCL_VECTOR_INDX_REG) {
                                                dev->r200.tcl_vec_indx = v;
                                                dev->r200.tcl_vec_comp = 0;
                                            } else {
                                                if (ubo_dirty) {
                                                    dev->r3d.ubo_gen += ubo_dirty;
                                                    ubo_dirty         = 0u;
                                                }
                                                if (!radeon_3d_write(dev, r, v))
                                                    radeon_reg_writel(dev, r, v);
                                            }
                                        }
                                    }
                                    i += cnt;
                                    continue;
                                }
                                if (ubo_dirty) {
                                    dev->r3d.ubo_gen += ubo_dirty;
                                    ubo_dirty         = 0u;
                                }
                                radeon_3d_write_burst(dev, reg, &dws[i], cnt);
                                i += cnt;
                                continue;
                            }
                            if (cnt == 1u) {
                                uint32_t v = dws[i++];
                                if (!radeon_3d_write(dev, reg, v))
                                    radeon_reg_writel(dev, reg, v);
                            } else {
                                radeon_3d_write_burst(dev, reg, &dws[i], cnt);
                                i += cnt;
                            }
                            continue;
                        }
                        if (one && is_r200 && reg == RADEON_SE_TCL_VECTOR_DATA_REG) {
                            uint32_t idx    = dev->r200.tcl_vec_indx & 0x1ffu;
                            uint32_t stride = (dev->r200.tcl_vec_indx >> 16) & 0xffu;
                            uint32_t comp   = dev->r200.tcl_vec_comp & 3u;
                            if (stride == 1u && comp == 0u && (cnt & 3u) == 0u && (idx + (cnt >> 2)) <= R200_VS_VEC_COUNT) {
                                size_t   bytes = (size_t) cnt * sizeof(uint32_t);
                                uint32_t end_i = idx + (cnt >> 2);
                                if (memcmp(&dev->r200.tcl_vec[idx][0], &dws[i], bytes) != 0) {
                                    memcpy(&dev->r200.tcl_vec[idx][0], &dws[i], bytes);
                                    ubo_dirty = 1u;
                                    if ((idx < 0xc0u && end_i > 0x80u) || (idx < 0x1c0u && end_i > 0x180u))
                                        dev->r3d.pvs_code_gen++;
                                }
                                dev->r200.tcl_vec_indx = (dev->r200.tcl_vec_indx & ~0x1ffu) | (end_i & 0x1ffu);
                                i += cnt;
                                continue;
                            }
                        }
                    }
                    if (ubo_dirty) {
                        dev->r3d.ubo_gen += ubo_dirty;
                        ubo_dirty         = 0u;
                    }
                    st->state   = 1;
                    st->reg     = reg;
                    st->one_reg = one;
                    st->remain  = cnt;
                    break;
                }
                if (type == 3u) {
                    /* Type-3: opcode + (count + 1) payload dwords. */
                    uint32_t op  = (dw >> 8) & 0xffu;
                    uint32_t cnt = ((dw >> 16) & 0x3fffu) + 1u;
                    if (ubo_dirty) {
                        dev->r3d.ubo_gen += ubo_dirty;
                        ubo_dirty         = 0u;
                    }
                    if (cnt <= n - i) {
                        /* Fast zero-copy path: full packet sits contiguously in dws[]. */
                        uint32_t dcnt = (cnt <= RADEON_PM4_MAX_PAYLOAD) ? cnt : RADEON_PM4_MAX_PAYLOAD;
                        radeon_pm4_dispatch_pkt3(dev, op, &dws[i], dcnt);
                        i += cnt;
                        if (stop_on_pflip && dev->cp_wait_pflip && dev->crtc_pflip_pending)
                            return i;
                        continue;
                    }
                    st->state  = 3;
                    st->opcode = op;
                    st->count  = cnt;
                    st->remain = cnt;
                    st->idx    = 0;
                    break;
                }
                if (type == 2u) {
                    /* Type-2: 1-dword filler NOP. */
                    continue;
                }
                if (ubo_dirty) {
                    dev->r3d.ubo_gen += ubo_dirty;
                    ubo_dirty         = 0u;
                }
                st->state  = 2;
                st->reg    = (dw & 0x7ffu) << 2;
                st->reg1   = ((dw >> 11) & 0x7ffu) << 2;
                st->remain = 2u;
                break;
            }
            if (ubo_dirty)
                dev->r3d.ubo_gen += ubo_dirty;
            if (i >= n)
                break;
        }

        if (st->state == 3) {
            uint32_t avail = n - i;
            if (st->idx == 0u && st->remain <= avail) {
                /* Zero-copy fast path: entire Type-3 payload is contiguous in dws[]. */
                uint32_t        op  = st->opcode;
                uint32_t        cnt = st->remain;
                const uint32_t *pl  = &dws[i];
                i += cnt;
                st->remain = 0u;
                st->state  = 0;
                radeon_pm4_dispatch_pkt3(dev, op, pl, cnt);
                if (stop_on_pflip && dev->cp_wait_pflip && dev->crtc_pflip_pending)
                    return i;
                continue;
            }
            uint32_t take  = (st->remain < avail) ? st->remain : avail;
            if (st->buf && st->idx < RADEON_PM4_MAX_PAYLOAD) {
                uint32_t room = RADEON_PM4_MAX_PAYLOAD - st->idx;
                uint32_t copy = (take < room) ? take : room;
                memcpy(&st->buf[st->idx], &dws[i], copy * sizeof(uint32_t));
            }
            st->idx    += take;
            st->remain -= take;
            i          += take;
            if (st->remain == 0) {
                uint32_t op  = st->opcode;
                uint32_t cnt = (st->count <= RADEON_PM4_MAX_PAYLOAD) ? st->count : RADEON_PM4_MAX_PAYLOAD;
                st->state    = 0;
                if (st->buf)
                    radeon_pm4_dispatch_pkt3(dev, op, st->buf, cnt);
                if (stop_on_pflip && dev->cp_wait_pflip && dev->crtc_pflip_pending)
                    return i;
            }
            continue;
        }

        if (st->state == 1) {
            uint32_t avail = n - i;
            uint32_t take  = (st->remain < avail) ? st->remain : avail;
            int      one   = st->one_reg;
            if (one && st->reg == RADEON_SE_TCL_VECTOR_DATA_REG) {
                /* Bulk TCL Vector RAM upload (4x4 matrices / lights / PVS): skip per-float register dispatch */
                if (dev->is_r200) {
                    uint32_t idx    = dev->r200.tcl_vec_indx & 0x1ffu;
                    uint32_t stride = (dev->r200.tcl_vec_indx >> 16) & 0xffu;
                    uint32_t comp   = dev->r200.tcl_vec_comp & 3u;
                    if (stride == 1u && comp == 0u && (take & 3u) == 0u && (idx + (take >> 2)) <= R200_VS_VEC_COUNT) {
                        size_t   bytes = (size_t) take * sizeof(uint32_t);
                        uint32_t end_i = idx + (take >> 2);
                        if (memcmp(&dev->r200.tcl_vec[idx][0], &dws[i], bytes) != 0) {
                            memcpy(&dev->r200.tcl_vec[idx][0], &dws[i], bytes);
                            dev->r3d.ubo_gen++;
                            if ((idx < 0xc0u && end_i > 0x80u) || (idx < 0x1c0u && end_i > 0x180u))
                                dev->r3d.pvs_code_gen++;
                        }
                        idx = end_i & 0x1ffu;
                        i  += take;
                    } else {
                        int changed  = 0;
                        int code_chg = 0;
                        for (uint32_t k = 0; k < take; k++) {
                            uint32_t u = dws[i++];
                            if (idx < R200_VS_VEC_COUNT && dev->r200.tcl_vec[idx][comp] != u) {
                                dev->r200.tcl_vec[idx][comp] = u;
                                changed                      = 1;
                                if ((idx >= 0x80u && idx < 0xc0u) || (idx >= 0x180u && idx < 0x1c0u))
                                    code_chg = 1;
                            }
                            comp++;
                            if (comp >= 4u) {
                                comp = 0u;
                                idx  = (idx + stride) & 0x1ffu;
                            }
                        }
                        if (changed)
                            dev->r3d.ubo_gen++;
                        if (code_chg)
                            dev->r3d.pvs_code_gen++;
                    }
                    dev->r200.tcl_vec_comp = comp;
                    dev->r200.tcl_vec_indx = (dev->r200.tcl_vec_indx & ~0x1ffu) | idx;
                } else {
                    uint32_t idx    = dev->r3d.tcl_vec_indx & 0x7fu;
                    uint32_t stride = (dev->r3d.tcl_vec_indx >> 16) & 0xffu;
                    uint32_t comp   = dev->r3d.tcl_vec_comp & 3u;
                    if (stride == 1u && comp == 0u && (take & 3u) == 0u && (idx + (take >> 2)) <= 128u) {
                        size_t bytes = (size_t) take * sizeof(uint32_t);
                        if (memcmp(&dev->r3d.tcl_vec[idx][0], &dws[i], bytes) != 0) {
                            memcpy(&dev->r3d.tcl_vec[idx][0], &dws[i], bytes);
                            dev->r3d.ubo_gen++;
                        }
                        idx = (idx + (take >> 2)) & 0x7fu;
                        i  += take;
                    } else {
                        int changed = 0;
                        for (uint32_t k = 0; k < take; k++) {
                            float    f;
                            uint32_t u = dws[i++];
                            memcpy(&f, &u, sizeof(f));
                            if (dev->r3d.tcl_vec[idx][comp] != f) {
                                dev->r3d.tcl_vec[idx][comp] = f;
                                changed                     = 1;
                            }
                            comp++;
                            if (comp >= 4u) {
                                comp = 0u;
                                idx  = (idx + stride) & 0x7fu;
                            }
                        }
                        if (changed)
                            dev->r3d.ubo_gen++;
                    }
                    dev->r3d.tcl_vec_comp = comp;
                    dev->r3d.tcl_vec_indx = (dev->r3d.tcl_vec_indx & ~0x7fu) | idx;
                }
                st->remain -= take;
                if (st->remain == 0u)
                    st->state = 0;
                continue;
            }
            if (one && st->reg == RADEON_SE_TCL_SCALAR_DATA_REG) {
                /* Bulk TCL Scalar RAM upload */
                if (dev->is_r200) {
                    uint32_t idx    = dev->r200.tcl_scl_indx & 0x1ffu;
                    uint32_t stride = (dev->r200.tcl_scl_indx >> 16) & 0xffu;
                    if (stride == 1u && (idx + take) <= R200_SS_SCL_COUNT) {
                        size_t bytes = (size_t) take * sizeof(uint32_t);
                        if (memcmp(&dev->r200.tcl_scl[idx], &dws[i], bytes) != 0) {
                            memcpy(&dev->r200.tcl_scl[idx], &dws[i], bytes);
                            dev->r3d.ubo_gen++;
                        }
                        idx = (idx + take) & 0x1ffu;
                        i  += take;
                    } else {
                        int changed = 0;
                        for (uint32_t k = 0; k < take; k++) {
                            float    f;
                            uint32_t u = dws[i++];
                            memcpy(&f, &u, sizeof(f));
                            if (idx < R200_SS_SCL_COUNT && dev->r200.tcl_scl[idx] != f) {
                                dev->r200.tcl_scl[idx] = f;
                                changed                = 1;
                            }
                            idx = (idx + stride) & 0x1ffu;
                        }
                        if (changed)
                            dev->r3d.ubo_gen++;
                    }
                    dev->r200.tcl_scl_indx = (dev->r200.tcl_scl_indx & ~0x1ffu) | idx;
                } else {
                    uint32_t idx    = dev->r3d.tcl_scl_indx & 0x3fu;
                    uint32_t stride = (dev->r3d.tcl_scl_indx >> 16) & 0xffu;
                    if (stride == 1u && (idx + take) <= 64u) {
                        size_t bytes = (size_t) take * sizeof(uint32_t);
                        if (memcmp(&dev->r3d.tcl_scl[idx], &dws[i], bytes) != 0) {
                            memcpy(&dev->r3d.tcl_scl[idx], &dws[i], bytes);
                            dev->r3d.ubo_gen++;
                        }
                        idx = (idx + take) & 0x3fu;
                        i  += take;
                    } else {
                        int changed = 0;
                        for (uint32_t k = 0; k < take; k++) {
                            float    f;
                            uint32_t u = dws[i++];
                            memcpy(&f, &u, sizeof(f));
                            if (dev->r3d.tcl_scl[idx] != f) {
                                dev->r3d.tcl_scl[idx] = f;
                                changed               = 1;
                            }
                            idx = (idx + stride) & 0x3fu;
                        }
                        if (changed)
                            dev->r3d.ubo_gen++;
                    }
                    dev->r3d.tcl_scl_indx = (dev->r3d.tcl_scl_indx & ~0x3fu) | idx;
                }
                st->remain -= take;
                if (st->remain == 0u)
                    st->state = 0;
                continue;
            }
            if ((one && st->reg >= RADEON_HOST_DATA0 && st->reg <= RADEON_HOST_DATA7)
                || (!one && st->reg >= RADEON_HOST_DATA0 && (st->reg + (take - 1u) * 4u) <= RADEON_HOST_DATA_LAST)) {
                int ends_last = (!one && (st->reg + (take - 1u) * 4u) == RADEON_HOST_DATA_LAST);
                if (!one)
                    st->reg = (st->reg + take * 4u) & 0xfffcu;
                st->remain -= take;
                if (st->remain == 0u)
                    st->state = 0;
                radeon_2d_hostdata_bulk(dev, &dws[i], take, ends_last);
                i += take;
                continue;
            }
            if (!one && st->reg >= 0x1c00u && (st->reg + take * 4u) <= 0x3300u) {
                /* Direct 3D register write/burst: bypass burst wrapper on single-dword packets. */
                uint32_t reg = st->reg;
                st->reg      = (reg + take * 4u) & 0xfffcu;
                st->remain  -= take;
                if (st->remain == 0u)
                    st->state = 0;
                if (take == 1u) {
                    uint32_t v = dws[i++];
                    if (dev->is_r200 && reg == RADEON_SE_TCL_VECTOR_INDX_REG) {
                        dev->r200.tcl_vec_indx = v;
                        dev->r200.tcl_vec_comp = 0;
                    } else if (!radeon_3d_write(dev, reg, v)) {
                        radeon_reg_writel(dev, reg, v);
                    }
                } else {
                    radeon_3d_write_burst(dev, reg, &dws[i], take);
                    i += take;
                }
                continue;
            }
            for (uint32_t k = 0; k < take; k++) {
                uint32_t reg = st->reg;
                if (!one)
                    st->reg = (st->reg + 4u) & 0xfffcu;
                st->remain--;
                if (st->remain == 0)
                    st->state = 0;
                radeon_reg_writel(dev, reg, dws[i++]);
                if (stop_on_pflip && dev->cp_wait_pflip && dev->crtc_pflip_pending)
                    return i;
            }
            continue;
        }

        /* state == 2: Type-1 two independent register writes */
        while (st->state == 2 && i < n) {
            uint32_t reg = (st->remain == 2u) ? st->reg : st->reg1;
            st->remain--;
            if (st->remain == 0)
                st->state = 0;
            radeon_reg_writel(dev, reg, dws[i++]);
            if (stop_on_pflip && dev->cp_wait_pflip && dev->crtc_pflip_pending)
                return i;
        }
    }
    return i;
}

/* ------------------------------------------------------------------ */
/* Ring Buffer Drain.                                                  */
/* ------------------------------------------------------------------ */
static void
radeon_cp_rptr_writeback(radeon_t *dev)
{
    if (!(dev->cp_rb_cntl & RADEON_RB_NO_UPDATE) && dev->cp_rb_rptr_addr)
        radeon_mc_writel(dev, dev->cp_rb_rptr_addr & ~3u, dev->cp_rb_rptr);
}

static void
radeon_cp_ring_drain(radeon_t *dev)
{
    uint32_t csq_mode = (dev->cp_csq_cntl >> RADEON_CSQ_MODE_SHIFT) & 0x0fu;
    if (csq_mode == RADEON_CSQ_PRIDIS_INDDIS || csq_mode == RADEON_CSQ_PRIPIO_INDDIS
        || csq_mode == RADEON_CSQ_PRIPIO_INDBM || csq_mode == RADEON_CSQ_PRIPIO_INDPIO)
        return;
    if (!dev->cp_rb_base)
        return;

    uint32_t bufsz_log = dev->cp_rb_cntl & RADEON_RB_BUFSZ_MASK;
    if (bufsz_log > 20u)
        bufsz_log = 20u;
    uint32_t ring_dwords = 1u << (bufsz_log + 1u);
    uint32_t ring_mask   = ring_dwords - 1u;

    uint32_t rptr = dev->cp_rb_rptr & ring_mask;
    uint32_t wptr = dev->cp_rb_wptr & ring_mask;
    uint32_t guard = 0;

    if (dev->cp_wait_pflip && dev->crtc_pflip_pending)
        return;
    dev->cp_wait_pflip = 0;

    dev->cp_in_ring = 1;
    dev->r3d.cp_drain_gen++;
    if (dev->r3d.cp_drain_gen == 0u)
        dev->r3d.cp_drain_gen = 1u;
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    uint64_t t_cp0   = radeon_do_log ? plat_get_ns() : 0u;
    uint32_t rb_base = dev->cp_rb_base & ~3u;
    uint32_t rb_chunk[256];
    while (rptr != wptr && guard < ring_dwords) {
        uint32_t avail = (wptr >= rptr) ? (wptr - rptr) : (ring_dwords - rptr);
        uint32_t addr  = rb_base + (rptr << 2);
        uint32_t pg_dw = (0x1000u - (addr & 0x0fffu)) >> 2;
        uint32_t n     = avail;
        if (pg_dw > 0u && n > pg_dw)
            n = pg_dw;
        if (n > 256u)
            n = 256u;
        if (guard + n > ring_dwords)
            n = ring_dwords - guard;
        const uint32_t *rb_slice;
        const uint8_t  *rb_pg = radeon_mc_page_ptr(dev, addr);
        if (rb_pg) {
            rb_slice = (const uint32_t *) (rb_pg + (addr & 0x0fffu));
        } else {
            radeon_mc_read_bytes(dev, addr, (uint8_t *) rb_chunk, n * 4u);
            rb_slice = rb_chunk;
        }
        uint32_t consumed = radeon_pm4_push_slice(dev, &dev->cp_ring_stream, rb_slice, n, 1);
        rptr              = (rptr + consumed) & ring_mask;
        dev->cp_rb_rptr   = rptr;
        guard            += consumed;
        if (dev->cp_wait_pflip && dev->crtc_pflip_pending)
            break;
    }
    dev->cp_in_ring = 0;
    if (radeon_do_log)
        dev->r3d.perf_cp_us += (plat_get_ns() - t_cp0) / 1000u;

    if (radeon_do_log && guard > 0) {
        static uint32_t drain_logs = 0;
        if (drain_logs < 25u) {
            drain_logs++;
            radeon_log("RADEON CP: drained %u dw (base=0x%08x rptr=%u rptr_addr=0x%08x scr_addr=0x%08x)\n",
                       guard, dev->cp_rb_base, dev->cp_rb_rptr, dev->cp_rb_rptr_addr, dev->scratch_addr);
        }
    }

    radeon_3d_flush_host_rt(dev);
    radeon_cp_rptr_writeback(dev);
}

/* ------------------------------------------------------------------ */
/* CP Lifecycle & MMIO Register Handlers.                              */
/* ------------------------------------------------------------------ */
void
radeon_cp_init(radeon_t *dev)
{
    dev->cp_ring_stream.buf = calloc(RADEON_PM4_MAX_PAYLOAD, sizeof(uint32_t));
    dev->cp_pri_stream.buf  = calloc(RADEON_PM4_MAX_PAYLOAD, sizeof(uint32_t));
    dev->cp_ind_stream.buf  = calloc(RADEON_PM4_MAX_PAYLOAD, sizeof(uint32_t));
    dev->cp_ib_stream.buf   = calloc(RADEON_PM4_MAX_PAYLOAD, sizeof(uint32_t));
}

void
radeon_cp_close(radeon_t *dev)
{
    free(dev->cp_ring_stream.buf);
    free(dev->cp_pri_stream.buf);
    free(dev->cp_ind_stream.buf);
    free(dev->cp_ib_stream.buf);
    dev->cp_ring_stream.buf = NULL;
    dev->cp_pri_stream.buf  = NULL;
    dev->cp_ind_stream.buf  = NULL;
    dev->cp_ib_stream.buf   = NULL;
}

void
radeon_cp_vsync_resume(radeon_t *dev)
{
    if (dev->cp_wait_pflip) {
        dev->cp_wait_pflip = 0;
        dev->cp_in_ring    = 1;
        dev->r3d.cp_drain_gen++;
        if (dev->r3d.cp_drain_gen == 0u)
            dev->r3d.cp_drain_gen = 1u;
        radeon_cp_ib_resume(dev);
        dev->cp_in_ring = 0;
        if (!dev->cp_wait_pflip)
            radeon_cp_ring_drain(dev);
    }
}

void
radeon_cp_soft_reset(radeon_t *dev)
{
    /* RBBM_SOFT_RESET.SOFT_RESET_CP resets the CP execution engine and FIFO
       pointers without wiping RB_BASE, RB_CNTL, RPTR_ADDR, or SCRATCH_ADDR. */
    dev->cp_rb_rptr        = 0;
    dev->cp_rb_wptr        = 0;
    dev->cp_ib_depth       = 0;
    dev->cp_wait_pflip     = 0;
    dev->cp_paused_ib_addr = 0;
    dev->cp_paused_ib_rem  = 0;
    radeon_pm4_stream_reset(&dev->cp_ring_stream);
    radeon_pm4_stream_reset(&dev->cp_pri_stream);
    radeon_pm4_stream_reset(&dev->cp_ind_stream);
    radeon_pm4_stream_reset(&dev->cp_ib_stream);
}

void
radeon_cp_reset(radeon_t *dev)
{
    dev->cp_rb_base       = 0;
    dev->cp_rb_cntl       = 0;
    dev->cp_rb_rptr_addr  = 0;
    dev->cp_rb_rptr       = 0;
    dev->cp_rb_wptr       = 0;
    dev->cp_rb_wptr_delay = 0;
    dev->cp_ib_base       = 0;
    dev->cp_ib_bufsz      = 0;
    dev->cp_ib2_base      = 0;
    dev->cp_ib2_bufsz     = 0;
    dev->cp_csq_cntl      = 0;
    dev->cp_csq_mode      = 0;
    dev->cp_csq_addr      = 0;
    dev->cp_me_cntl       = 0;
    dev->cp_me_ram_addr   = 0;
    dev->cp_me_ram_raddr  = 0;
    dev->scratch_umsk     = 0;
    dev->scratch_addr     = 0;
    dev->cp_ib_depth       = 0;
    dev->cp_wait_pflip     = 0;
    dev->cp_paused_ib_addr = 0;
    dev->cp_paused_ib_rem  = 0;
    memset(dev->scratch_reg, 0, sizeof(dev->scratch_reg));
    radeon_pm4_stream_reset(&dev->cp_ring_stream);
    radeon_pm4_stream_reset(&dev->cp_pri_stream);
    radeon_pm4_stream_reset(&dev->cp_ind_stream);
    radeon_pm4_stream_reset(&dev->cp_ib_stream);
}

uint32_t
radeon_cp_read(radeon_t *dev, uint32_t addr, int *handled)
{
    *handled = 1;
    switch (addr) {
        case RADEON_CP_RB_BASE:
            return dev->cp_rb_base;
        case RADEON_CP_RB_CNTL:
            return dev->cp_rb_cntl;
        case RADEON_CP_RB_RPTR_ADDR:
            return dev->cp_rb_rptr_addr;
        case RADEON_CP_RB_RPTR:
            return dev->cp_rb_rptr;
        case RADEON_CP_RB_WPTR:
            return dev->cp_rb_wptr;
        case RADEON_CP_RB_WPTR_DELAY:
            return dev->cp_rb_wptr_delay;
        case RADEON_CP_IB2_BASE:
            return dev->cp_ib2_base;
        case RADEON_CP_IB2_BUFSZ:
            return dev->cp_ib2_bufsz;
        case RADEON_CP_IB_BASE:
            return dev->cp_ib_base;
        case RADEON_CP_DMA_SRC:
            return dev->cp_dma_src;
        case RADEON_CP_DMA_DST:
            return dev->cp_dma_dst;
        case RADEON_CP_DMA_CMD:
            return 0;
        case RADEON_CP_IB_BUFSZ:
            return dev->cp_ib_bufsz;
        case RADEON_CP_CSQ_CNTL:
            return dev->cp_csq_cntl;
        case RADEON_CP_CSQ_MODE:
            return dev->cp_csq_mode;
        case RADEON_SCRATCH_UMSK:
            return dev->scratch_umsk;
        case RADEON_SCRATCH_ADDR:
            return dev->scratch_addr;
        case RADEON_DMA_GUI_STAT:
            return 0x00000002u; /* 2 GUI DMA slots free (idle) */
        case RADEON_DMA_VID_STAT:
            return 0x00000008u; /* 8 VID/CP DMA slots free (idle) */
        case RADEON_CP_STAT:
            return 0; /* idle */
        case RADEON_CP_ME_CNTL:
            return dev->cp_me_cntl;
        case RADEON_CP_ME_RAM_ADDR:
            return dev->cp_me_ram_addr;
        case RADEON_CP_ME_RAM_RADDR:
            return dev->cp_me_ram_raddr;
        case RADEON_CP_CSQ_ADDR:
            return dev->cp_csq_addr;
        case RADEON_CP_CSQ_DATA:
            return 0;
        case RADEON_CP_CSQ_STAT:
        case RADEON_CP_CSQ2_STAT:
            /* RPTR == WPTR == 0: CSQ FIFO completely empty (maximum free slots). */
            return 0;
        default:
            if (addr >= RADEON_SCRATCH_REG0 && addr <= RADEON_SCRATCH_REG7)
                return dev->scratch_reg[(addr - RADEON_SCRATCH_REG0) >> 2];
            *handled = 0;
            return 0;
    }
}

int
radeon_cp_write(radeon_t *dev, uint32_t addr, uint32_t val)
{
    /* CSQ Primary PIO aperture (0x1000 - 0x12fc) */
    if (addr >= RADEON_CP_CSQ_APER_PRIMARY && addr <= RADEON_CP_CSQ_APER_PRI_END) {
        if (radeon_do_log) {
            static uint32_t pri_logs = 0;
            if (pri_logs < 15u) {
                pri_logs++;
                radeon_log("RADEON CP: CSQ_PRI [0x%04x] = 0x%08x\n", addr, val);
            }
        }
        radeon_pm4_push(dev, &dev->cp_pri_stream, val);
        return 1;
    }
    /* CSQ Indirect PIO aperture (0x1300 - 0x13fc) */
    if (addr >= RADEON_CP_CSQ_APER_INDIRECT && addr <= RADEON_CP_CSQ_APER_IND_END) {
        if (radeon_do_log) {
            static uint32_t ind_logs = 0;
            if (ind_logs < 15u) {
                ind_logs++;
                radeon_log("RADEON CP: CSQ_IND [0x%04x] = 0x%08x\n", addr, val);
            }
        }
        radeon_pm4_push(dev, &dev->cp_ind_stream, val);
        return 1;
    }

    if (addr >= RADEON_SCRATCH_REG0 && addr <= RADEON_SCRATCH_REG7) {
        if (radeon_do_log) {
            static uint32_t scr_logs = 0;
            if (scr_logs < 15u) {
                scr_logs++;
                radeon_log("RADEON CP: SCRATCH[%u] = 0x%08x (umsk=0x%02x addr=0x%08x)\n",
                           (addr - RADEON_SCRATCH_REG0) >> 2, val, dev->scratch_umsk, dev->scratch_addr);
            }
        }
        radeon_scratch_write(dev, (int) ((addr - RADEON_SCRATCH_REG0) >> 2), val);
        return 1;
    }

    switch (addr) {
        case RADEON_CP_RB_BASE:
            dev->cp_rb_base = val;
            radeon_log("RADEON CP: RB_BASE=0x%08x\n", val);
            return 1;
        case RADEON_CP_RB_CNTL:
            dev->cp_rb_cntl = val;
            return 1;
        case RADEON_CP_RB_RPTR_ADDR:
            dev->cp_rb_rptr_addr = val;
            return 1;
        case RADEON_CP_RB_RPTR_WR:
            if (dev->cp_rb_cntl & RADEON_RB_RPTR_WR_ENA) {
                dev->cp_rb_rptr    = val;
                dev->cp_wait_pflip = 0;
                radeon_pm4_stream_reset(&dev->cp_ring_stream);
            }
            return 1;
        case RADEON_CP_RB_WPTR:
            dev->cp_rb_wptr = val;
            radeon_cp_ring_drain(dev);
            return 1;
        case RADEON_CP_RB_WPTR_DELAY:
            dev->cp_rb_wptr_delay = val;
            return 1;
        case RADEON_CP_DMA_SRC:
            dev->cp_dma_src = val;
            return 1;
        case RADEON_CP_DMA_DST:
            dev->cp_dma_dst = val;
            return 1;
        case RADEON_CP_DMA_CMD:
            radeon_3d_cp_dma_exec(dev, dev->cp_dma_src, dev->cp_dma_dst, val);
            return 1;
        case RADEON_CP_IB2_BASE:
            dev->cp_ib2_base = val;
            return 1;
        case RADEON_CP_IB2_BUFSZ:
            dev->cp_ib2_bufsz = val;
            if (radeon_do_log) {
                static uint32_t ib2_logs = 0;
                if (ib2_logs < 8u) {
                    ib2_logs++;
                    radeon_log("RADEON CP: IB2_EXEC base=0x%08x bufsz=0x%08x\n", dev->cp_ib2_base, val);
                }
            }
            if (val & 0x000fffffu)
                radeon_cp_ib_exec(dev, dev->cp_ib2_base, val & 0x000fffffu);
            return 1;
        case RADEON_CP_IB_BASE:
            dev->cp_ib_base = val;
            return 1;
        case RADEON_CP_IB_BUFSZ:
            dev->cp_ib_bufsz = val;
            if (radeon_do_log) {
                static uint32_t ib_logs = 0;
                if (ib_logs < 8u) {
                    ib_logs++;
                    radeon_log("RADEON CP: IB_EXEC base=0x%08x bufsz=0x%08x\n", dev->cp_ib_base, val);
                }
            }
            if (val & 0x000fffffu)
                radeon_cp_ib_exec(dev, dev->cp_ib_base, val & 0x000fffffu);
            return 1;
        case RADEON_CP_CSQ_CNTL: {
            uint32_t old_mode = (dev->cp_csq_cntl >> RADEON_CSQ_MODE_SHIFT) & 0x0fu;
            uint32_t new_mode = (val >> RADEON_CSQ_MODE_SHIFT) & 0x0fu;
            dev->cp_csq_cntl  = val;
            if (old_mode != new_mode) {
                radeon_log("RADEON CP: CSQ_CNTL=0x%08x (mode %u -> %u)\n", val, old_mode, new_mode);
                if (new_mode == RADEON_CSQ_PRIDIS_INDDIS) {
                    dev->cp_wait_pflip      = 0;
                    dev->crtc_pflip_pending = 0;
                    dev->cp_paused_ib_addr  = 0;
                    dev->cp_paused_ib_rem   = 0;
                } else if (new_mode != RADEON_CSQ_PRIPIO_INDDIS
                           && new_mode != RADEON_CSQ_PRIPIO_INDBM
                           && new_mode != RADEON_CSQ_PRIPIO_INDPIO) {
                    radeon_cp_ring_drain(dev);
                }
            }
            return 1;
        }
        case RADEON_CP_CSQ_MODE:
            dev->cp_csq_mode = val;
            return 1;
        case RADEON_SCRATCH_UMSK:
            dev->scratch_umsk = val;
            return 1;
        case RADEON_SCRATCH_ADDR:
            dev->scratch_addr = val;
            return 1;
        case RADEON_CP_ME_CNTL:
            dev->cp_me_cntl = val;
            return 1;
        case RADEON_CP_ME_RAM_ADDR:
            dev->cp_me_ram_addr = val & 0xffu;
            return 1;
        case RADEON_CP_ME_RAM_RADDR:
            dev->cp_me_ram_raddr = val & 0xffu;
            return 1;
        case RADEON_CP_ME_RAM_DATAH:
            return 1;
        case RADEON_CP_ME_RAM_DATAL:
            dev->cp_me_ram_addr = (dev->cp_me_ram_addr + 1u) & 0xffu;
            return 1;
        case RADEON_CP_CSQ_ADDR:
            dev->cp_csq_addr = val;
            return 1;
        case RADEON_CP_CSQ_DATA:
            return 1;
        default:
            return 0;
    }
}
