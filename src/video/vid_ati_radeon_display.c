/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- display block: PLLs, extended
 *          CRTC, DAC/palette, 64x64 hardware cursor (mono & ARGB32), VSYNC /
 *          VBLANK / VLINE interrupts, and svga_t scanout.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#    include <emmintrin.h>
#    define RADEON_DISP_SSE2 1
#endif
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_svga_render.h>
#include "cpu.h"
#include <86box/vid_ati_radeon.h>
#include <86box/cpu_profile.h>

static const int radeon_ppll_post_div[8] = { 1, 2, 4, 8, 3, 1, 6, 12 };

void
radeon_note_3d_present(const radeon_t *dev)
{
    static uint64_t last_draws = 0;

    if (!dev || dev->r3d.draw_count == 0u || dev->r3d.draw_count == last_draws)
        return;
    last_draws = dev->r3d.draw_count;
    video_3d_present();
}

#define RADEON_PLL_TEST_ACCESS_S (16.0 / 27000000.0)

static uint8_t
radeon_pll_test_count(const radeon_t *dev)
{
    double   hz;
    double   elapsed_us;
    uint64_t ticks;

    if (dev->pll_regs[RADEON_PLL_TEST_CNTL] & (1u << 9))
        return dev->pll_test_count_base;

    hz         = dev->ref_freq_hz;
    elapsed_us = (double) ((unsigned __int128) (tsc - dev->pll_test_zero_tsc) << 32) / (double) TIMER_USEC;
    ticks      = (uint64_t) (elapsed_us * hz / 1000000.0 + dev->pll_test_acc);
    return (uint8_t) (dev->pll_test_count_base + ticks);
}

static void
radeon_ppll_commit(radeon_t *dev)
{
    for (int i = 0; i < 5; i++)
        dev->ppll_work[i] = dev->pll_regs[RADEON_PLL_PPLL_REF_DIV + i];
}

static double
radeon_dot_clock_hz(const radeon_t *dev)
{
    int      sel;
    uint32_t div, m, n, post;

    if ((dev->pll_regs[RADEON_PLL_VCLK_ECP_CNTL] & RADEON_VCLK_SRC_SEL_MASK) != RADEON_VCLK_SRC_PPLL)
        return dev->ref_freq_hz;

    if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        sel = (dev->clock_cntl_index >> RADEON_PPLL_DIV_SEL_SHIFT) & 3;
    else
        sel = (dev->svga.miscout >> 2) & 3;

    m    = dev->ppll_work[0] & RADEON_PPLL_REF_DIV_MASK;
    div  = dev->ppll_work[1 + sel];
    n    = div & RADEON_PPLL_FB_DIV_MASK;
    post = radeon_ppll_post_div[(div >> RADEON_PPLL_POST_DIV_SHIFT) & RADEON_PPLL_POST_DIV_MASK];

    if (m < 2)
        m = 2;
    if (n < 4)
        n = 4;

    return (dev->ref_freq_hz * (double) n) / ((double) m * (double) post);
}

static void
radeon_update_fast_write(svga_t *svga)
{
    svga->fast = (svga->gdcreg[8] == 0xff && !(svga->gdcreg[3] & 0x18) && !svga->gdcreg[1])
        && ((svga->chain4 && (svga->packed_chain4 || svga->force_old_addr)) || svga->fb_only)
        && !(svga->adv_flags & FLAG_ADDR_BY8);
}

void
radeon_dac_mask_apply(radeon_t *dev)
{
    if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        dev->svga.dac_mask = 0xff;
    else
        dev->svga.dac_mask = dev->dac_mask_prog;
}

void
radeon_update_banking(radeon_t *dev)
{
    svga_t  *svga  = &dev->svga;
    int      paged = (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        || (dev->crtc_ext_cntl & RADEON_VGA_MEM_PS_EN);
    uint32_t unit  = (dev->crtc_ext_cntl & RADEON_CRTC_VGA_ATI_LINEAR)
        ? (RADEON_VGA_PAGE_SIZE * 4u)
        : RADEON_VGA_PAGE_SIZE;

    svga->fb_only = !!(dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN);
    radeon_update_fast_write(svga);

    if (paged) {
        dev->bank_w[0] = (dev->mem_vga_wp_sel & 0x3ffu) * unit;
        dev->bank_w[1] = ((dev->mem_vga_wp_sel >> 16) & 0x3ffu) * unit;
        dev->bank_r[0] = (dev->mem_vga_rp_sel & 0x3ffu) * unit;
        dev->bank_r[1] = ((dev->mem_vga_rp_sel >> 16) & 0x3ffu) * unit;
    } else {
        dev->bank_w[0] = dev->bank_r[0] = 0x0000;
        dev->bank_w[1] = dev->bank_r[1] = 0x8000;
    }
    svga->write_bank = svga->read_bank = 0;
}

static uint32_t
radeon_scanout_vram_off(const radeon_t *dev)
{
    uint32_t mc_addr = dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u);
    return radeon_mc_to_vram(dev, mc_addr);
}

static void
radeon_update_hwcursor(radeon_t *dev)
{
    svga_t *svga = &dev->svga;

    svga->hwcursor.ena = !!(dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        && !!(dev->crtc_gen_cntl & RADEON_CRTC_CUR_EN);

    /* RADEON_CUR_LOCK (bit 31) holds the previously committed cursor
       position/offset while the driver atomically writes the trio of
       CUR_OFFSET / CUR_HORZ_VERT_OFF / CUR_HORZ_VERT_POSN; it does NOT
       hide the cursor. */
    if ((dev->cur_offset | dev->cur_horz_vert_posn | dev->cur_horz_vert_off) & RADEON_CUR_LOCK)
        return;

    int x    = (int) ((dev->cur_horz_vert_posn >> 16) & 0x7ffu);
    int y    = (int) (dev->cur_horz_vert_posn & 0x7ffu);
    int xoff = (int) ((dev->cur_horz_vert_off >> 16) & 0x3fu);
    int yoff = (int) (dev->cur_horz_vert_off & 0x3fu);

    svga->hwcursor.x         = x;
    svga->hwcursor.y         = y;
    svga->hwcursor.xoff      = xoff;
    svga->hwcursor.yoff      = yoff;
    svga->hwcursor.cur_xsize = 64;
    svga->hwcursor.cur_ysize = 64;
    svga->hwcursor.addr      = radeon_mc_to_vram(dev, dev->display_base_addr + (dev->cur_offset & 0x07ffffffu));
}

void
radeon_hwcursor_draw(svga_t *svga, int displine)
{
    radeon_t *dev    = (radeon_t *) svga->priv;
    int       mode   = (int) ((dev->crtc_gen_cntl & RADEON_CRTC_CUR_MODE_MASK) >> RADEON_CRTC_CUR_MODE_SHIFT);
    bitmap_t *target = (svga->monitor != NULL) ? svga->monitor->target_buffer : NULL;
    if (target == NULL || displine < 0 || displine >= target->h || target->line[displine] == NULL)
        return;
    uint32_t *line   = target->line[displine] + svga->x_add;
    int       offset = svga->hwcursor_latch.x - svga->hwcursor_latch.xoff;
    uint32_t  base   = svga->hwcursor_latch.addr;

    if (mode == 1) {
        /* Mode 1: 64x64 24-bit RGB + AND/XOR mask (4 bytes/pixel, 256 bytes/row).
           Top byte non-zero = AND=1 (transparent if RGB==0, XOR invert if RGB!=0);
           top byte 0 = AND=0 (opaque 24-bit RGB). */
        for (int xx = 0; xx < 64; xx++) {
            if (offset >= svga->hwcursor_latch.x && offset < svga->hdisp) {
                uint32_t off = (base + (uint32_t) xx * 4u) & dev->vram_mask;
                uint32_t px  = *(const uint32_t *) &svga->vram[off];
                uint32_t msk = (px >> 24) & 0xffu;
                uint32_t rgb = px & 0x00ffffffu;
                if (msk == 0) {
                    line[offset] = makecol32((rgb >> 16) & 0xffu, (rgb >> 8) & 0xffu, rgb & 0xffu);
                } else if (rgb != 0) {
                    line[offset] ^= makecol32((rgb >> 16) & 0xffu, (rgb >> 8) & 0xffu, rgb & 0xffu) & 0x00ffffffu;
                }
            }
            offset++;
        }
        svga->hwcursor_latch.addr += 256u;
        return;
    }

    if (mode == 2 || mode == 3) {
        /* Mode 2 (premultiplied) / Mode 3 (unpremultiplied) 64x64 ARGB32 cursor. */
        for (int xx = 0; xx < 64; xx++) {
            if (offset >= svga->hwcursor_latch.x && offset < svga->hdisp) {
                uint32_t off = (base + (uint32_t) xx * 4u) & dev->vram_mask;
                uint32_t px  = *(const uint32_t *) &svga->vram[off];
                uint32_t a   = (px >> 24) & 0xffu;
                if (a == 255u) {
                    line[offset] = makecol32((px >> 16) & 0xffu, (px >> 8) & 0xffu, px & 0xffu);
                } else if (a > 0) {
                    uint32_t dst = line[offset];
                    uint32_t sr  = (px >> 16) & 0xffu;
                    uint32_t sg  = (px >> 8) & 0xffu;
                    uint32_t sb  = px & 0xffu;
                    uint32_t dr  = getcolr(dst);
                    uint32_t dg  = getcolg(dst);
                    uint32_t db  = getcolb(dst);
                    uint32_t ia  = 255u - a;
                    if (mode == 2) {
                        uint32_t or_ = sr + ((dr * ia) >> 8);
                        uint32_t og_ = sg + ((dg * ia) >> 8);
                        uint32_t ob_ = sb + ((db * ia) >> 8);
                        line[offset] = makecol32(or_ > 255u ? 255u : or_,
                                                 og_ > 255u ? 255u : og_,
                                                 ob_ > 255u ? 255u : ob_);
                    } else {
                        line[offset] = makecol32((sr * a + dr * ia) >> 8,
                                                 (sg * a + dg * ia) >> 8,
                                                 (sb * a + db * ia) >> 8);
                    }
                }
            }
            offset++;
        }
        svga->hwcursor_latch.addr += 256u;
        return;
    }

    /* Mode 0: 64x64 2-color monochrome cursor (8 bytes AND mask + 8 bytes XOR mask per row). */
    uint32_t clr0 = makecol32((dev->cur_clr0 >> 16) & 0xffu, (dev->cur_clr0 >> 8) & 0xffu, dev->cur_clr0 & 0xffu);
    uint32_t clr1 = makecol32((dev->cur_clr1 >> 16) & 0xffu, (dev->cur_clr1 >> 8) & 0xffu, dev->cur_clr1 & 0xffu);

    for (int xx = 0; xx < 64; xx++) {
        if (offset >= svga->hwcursor_latch.x && offset < svga->hdisp) {
            int     byte_idx = xx >> 3;
            int     bit      = 7 - (xx & 7);
            uint8_t and_b    = svga->vram[(base + (uint32_t) byte_idx) & dev->vram_mask];
            uint8_t xor_b    = svga->vram[(base + 8u + (uint32_t) byte_idx) & dev->vram_mask];
            int     a_bit    = (and_b >> bit) & 1;
            int     x_bit    = (xor_b >> bit) & 1;
            if (!a_bit)
                line[offset] = x_bit ? clr1 : clr0;
            else if (x_bit)
                line[offset] ^= 0x00ffffffu;
        }
        offset++;
    }
    svga->hwcursor_latch.addr += 16u;
}

uint32_t
radeon_conv_16to32(svga_t *svga, uint16_t color, uint8_t bpp)
{
    uint8_t r, g, b;

    if (!svga->lut_map)
        return (bpp == 15) ? video_15to32[color] : video_16to32[color];

    if (bpp == 15) {
        r = getcolr(svga->pallook[((color >> 10) & 0x1f) << 3]);
        g = getcolg(svga->pallook[((color >> 5) & 0x1f) << 3]);
        b = getcolb(svga->pallook[(color & 0x1f) << 3]);
        return (video_15to32[color] & 0xff000000u) | makecol(r, g, b);
    }
    r = getcolr(svga->pallook[((color >> 11) & 0x1f) << 3]);
    g = getcolg(svga->pallook[((color >> 5) & 0x3f) << 2]);
    b = getcolb(svga->pallook[(color & 0x1f) << 3]);
    return (video_16to32[color] & 0xff000000u) | makecol(r, g, b);
}

static void
radeon_render_4bpp_ext(svga_t *svga)
{
    uint32_t *p = &svga->monitor->target_buffer->line[svga->displine][svga->x_add];

    for (int x = 0; x < svga->hdisp; x += 2) {
        uint8_t dat = svga->vram[svga->memaddr & svga->vram_display_mask];
        p[x]        = svga->pallook[dat >> 4];
        p[x + 1]    = svga->pallook[dat & 0x0f];
        svga->memaddr++;
    }
}

static int
radeon_lut_is_identity(const svga_t *svga)
{
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t expected = i | (i << 8) | (i << 16);
        if ((svga->pallook[i] & 0x00ffffffu) != expected)
            return 0;
    }
    return 1;
}

static void
radeon_palette_data_write(radeon_t *dev, uint32_t val, int is_30bit)
{
    if (dev->is_r200 && (dev->dac_cntl2 & RADEON_DAC2_PALETTE_ACC_CTL)) {
        uint32_t idx2 = dev->r200.pal2_index & 0xffu;
        dev->r200.pal2[idx2] = val;
        dev->r200.pal2_index = (dev->r200.pal2_index & ~0xffu) | ((idx2 + 1u) & 0xffu);
        return;
    }

    svga_t *svga = &dev->svga;
    int     idx  = dev->palette_index & 0xff;
    uint8_t r, g, b;

    if (is_30bit) {
        b = (uint8_t) ((val >> 2) & 0xffu);
        g = (uint8_t) ((val >> 12) & 0xffu);
        r = (uint8_t) ((val >> 22) & 0xffu);
    } else if (dev->dac_cntl & RADEON_DAC_8BIT_EN) {
        b = (uint8_t) (val & 0xffu);
        g = (uint8_t) ((val >> 8) & 0xffu);
        r = (uint8_t) ((val >> 16) & 0xffu);
    } else {
        b = (uint8_t) ((val & 0x3fu) << 2);
        g = (uint8_t) (((val >> 8) & 0x3fu) << 2);
        r = (uint8_t) (((val >> 16) & 0x3fu) << 2);
    }

    svga->vgapal[idx].r = r;
    svga->vgapal[idx].g = g;
    svga->vgapal[idx].b = b;
    svga->pallook[idx]  = makecol32(r, g, b);
    dev->palette_index  = (dev->palette_index & ~0xffu) | ((uint32_t) (idx + 1) & 0xffu);
    if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        svga->lut_map = !radeon_lut_is_identity(svga);
    svga->fullchange    = svga->monitor->mon_changeframecount;
}

static uint32_t
radeon_palette_data_read(radeon_t *dev)
{
    if (dev->is_r200 && (dev->dac_cntl2 & RADEON_DAC2_PALETTE_ACC_CTL)) {
        uint32_t idx2 = (dev->r200.pal2_index >> 16) & 0xffu;
        uint32_t v2   = dev->r200.pal2[idx2];
        dev->r200.pal2_index = (dev->r200.pal2_index & ~0xff0000u) | (((idx2 + 1u) & 0xffu) << 16);
        return v2;
    }

    svga_t  *svga = &dev->svga;
    int      idx  = (dev->palette_index >> 16) & 0xff;
    uint32_t v;

    if (dev->dac_cntl & RADEON_DAC_8BIT_EN)
        v = svga->vgapal[idx].b | ((uint32_t) svga->vgapal[idx].g << 8) | ((uint32_t) svga->vgapal[idx].r << 16);
    else
        v = (svga->vgapal[idx].b >> 2) | ((uint32_t) (svga->vgapal[idx].g >> 2) << 8)
            | ((uint32_t) (svga->vgapal[idx].r >> 2) << 16);

    dev->palette_index = (dev->palette_index & ~0xff0000u) | (((uint32_t) (idx + 1) & 0xffu) << 16);
    return v;
}

void
radeon_vsync_callback(svga_t *svga)
{
    radeon_t *dev = (radeon_t *) svga->priv;

    radeon_display_scanout_wait(dev);
    dev->scan_frame_active      = 0;
    dev->scan_hwcursor_deferred = 0;

    dev->crtc_crnt_frame       = (dev->crtc_crnt_frame + 1) & 0x000fffffu;
    dev->crtc_pflip_pending    = 0;
    dev->crtc_flips_this_vsync = 0;
    if (!(dev->crtc_offset & RADEON_CRTC_OFFSET_LOCK)) {
        dev->crtc_offset_latched = dev->crtc_offset;
        if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
            svga->memaddr_latch = radeon_scanout_vram_off(dev) >> 2;
    }
    /* Complete any async GPU frame submission & readback right before SVGA scans out the flipped frame. */
    radeon_3d_finish_async(dev);
    if (dev->crtc_flip_fullchange) {
        dev->crtc_flip_fullchange = 0;
        if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) {
            uint32_t off = radeon_scanout_vram_off(dev);
            svga->memaddr = svga->memaddr_backup = off;
        }
        if (svga->fullchange < 1)
            svga->fullchange = 1;
    }
    if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        svga->lut_map = !radeon_lut_is_identity(svga);
    /* Only flush 3D / materialize fast-clear on VSync if 3D is targeting the
       currently displayed scanout buffer (single-buffered / windowed apps).
       Double-buffered fullscreen 3D flushes cleanly on CRTC_OFFSET page-flip.
       Run BEFORE radeon_cp_vsync_resume so a 60 FPS next-frame flip submitted
       inside resume does not falsely stall and readback the in-flight frame. */
    uint32_t scanout_mc = radeon_mc_fb_start(dev) + radeon_scanout_vram_off(dev);
    int      dfb_ready  = (dev->r3d.direct_fb[0].valid && dev->r3d.direct_fb[0].mc == scanout_mc)
        || (dev->r3d.direct_fb[1].valid && dev->r3d.direct_fb[1].mc == scanout_mc);
    if ((dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK) == scanout_mc && !dfb_ready)
        radeon_3d_flush_target_vram(dev, scanout_mc);
    if (dev->r3d.rt_fast_clear && dev->r3d.rt_fast_clear_off == scanout_mc)
        radeon_2d_materialize_fast_clear(dev);
    radeon_cp_vsync_resume(dev);
    radeon_vk_perf_vsync(dev);
    radeon_gen_int_raise(dev, RADEON_CRTC_VSYNC_MASK);
}

static void
radeon_scan_update_lut(radeon_t *dev, const uint32_t *pallook)
{
    if (dev->scan_cached_pal_ptr != pallook
        || memcmp(dev->scan_cached_pal, pallook, sizeof(dev->scan_cached_pal)) != 0) {
        memcpy(dev->scan_cached_pal, pallook, sizeof(dev->scan_cached_pal));
        for (int i = 0; i < 256; i++) {
            uint32_t v        = pallook[i];
            dev->scan_lut_r[i] = (v & 0x00ff0000u) | 0xff000000u;
            dev->scan_lut_g[i] = v & 0x0000ff00u;
            dev->scan_lut_b[i] = v & 0x000000ffu;
        }
        dev->scan_cached_pal_ptr = pallook;
    }
}

static void
radeon_scanout_convert_line(uint32_t *p, const uint32_t *src, int n, int count,
                            int lut_map, const uint32_t *lut_r,
                            const uint32_t *lut_g, const uint32_t *lut_b)
{
    int x = 0;

    if (!lut_map) {
#ifdef RADEON_DISP_SSE2
        __m128i mask = _mm_set1_epi32(0x00ffffff);
        int     n4   = n & ~3;
        for (; x < n4; x += 4)
            _mm_storeu_si128((__m128i *) (p + x),
                             _mm_and_si128(_mm_loadu_si128((const __m128i *) (src + x)), mask));
#endif
        for (; x < n; x++)
            p[x] = src[x] & 0xffffffu;
    } else {
        int n4 = n & ~3;
        for (; x < n4; x += 4) {
#ifdef RADEON_DISP_SSE2
            if ((x & 15) == 0 && x + 16 < n)
                _mm_prefetch((const char *) (src + x + 16), _MM_HINT_T0);
#endif
            uint32_t c0 = src[x];
            uint32_t c1 = src[x + 1];
            uint32_t c2 = src[x + 2];
            uint32_t c3 = src[x + 3];
            p[x]        = lut_r[(c0 >> 16) & 0xffu] | lut_g[(c0 >> 8) & 0xffu] | lut_b[c0 & 0xffu];
            p[x + 1]    = lut_r[(c1 >> 16) & 0xffu] | lut_g[(c1 >> 8) & 0xffu] | lut_b[c1 & 0xffu];
            p[x + 2]    = lut_r[(c2 >> 16) & 0xffu] | lut_g[(c2 >> 8) & 0xffu] | lut_b[c2 & 0xffu];
            p[x + 3]    = lut_r[(c3 >> 16) & 0xffu] | lut_g[(c3 >> 8) & 0xffu] | lut_b[c3 & 0xffu];
        }
        for (; x < n; x++) {
            uint32_t c = src[x];
            p[x]       = lut_r[(c >> 16) & 0xffu] | lut_g[(c >> 8) & 0xffu] | lut_b[c & 0xffu];
        }
    }
    for (; x < count; x++)
        p[x] = p[n > 0 ? n - 1 : 0];
}

static void
radeon_scanout_worker(void *param)
{
    radeon_t *dev       = (radeon_t *) param;
    int       samp_slot = cpusamp_register_thread("radeon_scan");

    for (;;) {
        thread_wait_event(dev->scan_wake, -1);
        thread_reset_event(dev->scan_wake);
        if (dev->scan_stop)
            break;

        const uint32_t *src_base = dev->scan_src;
        uint32_t        src_w    = dev->scan_src_w;
        bitmap_t       *target   = dev->scan_target;
        int             x_add    = dev->scan_x_add;
        int             y_add    = dev->scan_y_add;
        int             lines    = dev->scan_lines;
        int             n        = dev->scan_n;
        int             count    = dev->scan_count;
        int             lut_map  = dev->scan_lut_map;

        for (int y = 0; y < lines; y++) {
            uint32_t *line = target->line[y + y_add];
            if (line == NULL)
                continue;
            radeon_scanout_convert_line(&line[x_add], src_base + (uint32_t) y * src_w,
                                        n, count, lut_map,
                                        dev->scan_lut_r, dev->scan_lut_g, dev->scan_lut_b);
        }

        thread_set_event(dev->scan_done);
    }

    cpusamp_unregister_thread(samp_slot);
}

void
radeon_display_scanout_wait(radeon_t *dev)
{
    if (!dev->scan_busy)
        return;
    thread_wait_event(dev->scan_done, -1);
    thread_reset_event(dev->scan_done);
    dev->scan_busy     = 0;
    dev->scan_dfb_slot = -1;
}

void
radeon_display_close(radeon_t *dev)
{
    radeon_display_scanout_wait(dev);
    dev->scan_frame_active      = 0;
    dev->scan_hwcursor_deferred = 0;
    if (dev->scan_thread != NULL) {
        dev->scan_stop = 1;
        thread_set_event(dev->scan_wake);
        thread_wait(dev->scan_thread);
        dev->scan_thread = NULL;
    }
    if (dev->scan_wake != NULL) {
        thread_destroy_event(dev->scan_wake);
        dev->scan_wake = NULL;
    }
    if (dev->scan_done != NULL) {
        thread_destroy_event(dev->scan_done);
        dev->scan_done = NULL;
    }
    dev->scan_stop = 0;
}

static int
radeon_scanout_kick(radeon_t *dev, int dfb_slot, const uint32_t *src, uint32_t src_w,
                    bitmap_t *target, int x_add, int y_add, int lines,
                    int n, int count, int lut_map)
{
    if (dev->scan_thread == NULL) {
        dev->scan_wake   = thread_create_event();
        dev->scan_done   = thread_create_event();
        dev->scan_stop   = 0;
        dev->scan_thread = (dev->scan_wake && dev->scan_done)
            ? thread_create_named(radeon_scanout_worker, dev, "radeon_scan")
            : NULL;
        if (dev->scan_thread == NULL) {
            if (dev->scan_wake) {
                thread_destroy_event(dev->scan_wake);
                dev->scan_wake = NULL;
            }
            if (dev->scan_done) {
                thread_destroy_event(dev->scan_done);
                dev->scan_done = NULL;
            }
            return 0;
        }
    }

    dev->scan_src          = src;
    dev->scan_src_w        = src_w;
    dev->scan_target       = target;
    dev->scan_x_add        = x_add;
    dev->scan_y_add        = y_add;
    dev->scan_lines        = lines;
    dev->scan_n            = n;
    dev->scan_count        = count;
    dev->scan_lut_map      = lut_map;
    dev->scan_dfb_slot     = dfb_slot;
    dev->scan_busy         = 1;
    dev->scan_frame_active = 1;
    thread_reset_event(dev->scan_done);
    thread_set_event(dev->scan_wake);
    return 1;
}

static void
radeon_draw_deferred_hwcursor(radeon_t *dev)
{
    svga_t *svga = &dev->svga;

    if (!dev->scan_hwcursor_deferred)
        return;
    dev->scan_hwcursor_deferred = 0;
    if (svga->hwcursor_latch.ena && !svga->override && svga->hwcursor_draw) {
        int start_y = (svga->hwcursor_latch.y < 0) ? 0 : svga->hwcursor_latch.y;
        int rows    = svga->hwcursor_latch.cur_ysize - svga->hwcursor_latch.yoff;
        int y_bias  = (svga->hwcursor_latch.y >= 0) ? 0 : svga->hwcursor_latch.y;
        for (int r = 0; r < rows; r++) {
            int dl = start_y + r;
            if (dl >= svga->dispend)
                break;
            svga->hwcursor_draw(svga, (dl + svga->y_add + y_bias) & 2047);
        }
    }
}

void
radeon_vblank_start(svga_t *svga)
{
    radeon_t *dev = (radeon_t *) svga->priv;

    radeon_display_scanout_wait(dev);
    radeon_draw_deferred_hwcursor(dev);
    dev->scan_frame_active = 0;
    svga->fast_scan_skip   = 0;
    dev->crtc_status |= RADEON_CRTC_VBLANK_SAVE;
    radeon_gen_int_raise(dev, RADEON_CRTC_VBLANK_MASK);
}

void
radeon_vline_timer(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    radeon_gen_int_raise(dev, RADEON_CRTC_VLINE_MASK);
}

static void
radeon_render_32bpp_ext(svga_t *svga)
{
    radeon_t *dev = (radeon_t *) svga->priv;
    int       y   = svga->displine;

    if (dev->scan_frame_active) {
        if (y > 0 && y < dev->scan_lines) {
            int count = svga->hdisp + svga->scrollcache + 1;
            if (dev->scan_hwcursor_deferred)
                svga->hwcursor_on = 0;
            if (svga->hwcursor_on || svga->dac_hwcursor_on || svga->overlay_on)
                radeon_display_scanout_wait(dev);
            if (svga->firstline_draw == 2000)
                svga->firstline_draw = y;
            svga->lastline_draw = y;
            svga->memaddr       = (svga->memaddr + (uint32_t) count * 4u) & svga->vram_display_mask;
            return;
        }
        radeon_display_scanout_wait(dev);
        dev->scan_frame_active = 0;
    }

    if ((dev->r3d.direct_fb[0].valid || dev->r3d.direct_fb[1].valid)
        && !svga->force_old_addr && !svga->remap_required) {
        int                       raw_count = svga->hdisp + svga->scrollcache + 1;
        int                       count     = raw_count;
        if (svga->monitor != NULL && svga->monitor->target_buffer != NULL && svga->x_add >= 0) {
            int max_w = svga->monitor->target_buffer->w - svga->x_add;
            if (count > max_w)
                count = max_w;
        }
        uint32_t                  mem_off  = svga->memaddr & svga->vram_display_mask;
        const radeon_direct_fb_t *dfb      = NULL;
        int                       dfb_slot = -1;
        for (int s = 0; s < 2; s++) {
            const radeon_direct_fb_t *cand = &dev->r3d.direct_fb[s];
            if (cand->valid && y >= 0 && (uint32_t) y < cand->h
                && mem_off == cand->vram + (uint32_t) y * cand->stride) {
                dfb      = cand;
                dfb_slot = s;
                break;
            }
        }
        if (dfb != NULL) {
            /* On row 0 (right after vid_svga.c has waited for video_blit to release target_buffer),
               offload the entire frame's direct_fb -> target_buffer conversion to the background
               scanout worker thread so the emulation thread skips all 768 scanlines!
               Even when hwcursor_latch.ena is set (cursor on rows 1..767 or offscreen), we still
               offload conversion to the worker thread and simply keep fast_scan_skip=0 so svga.c
               draws the cursor after line 581 waits for scan_done. */
            if (y == 0
                && (svga->fullchange || svga->changedvram[mem_off >> 12] || svga->changedvram[(mem_off >> 12) + 1])
                && !dev->scan_busy
                && !svga->interlace && !svga->vertical_linedbl && !svga->linedbl
                && svga->rowcount == 0 && svga->split >= svga->dispend
                && !svga->dac_hwcursor_on && !svga->overlay_on
                && svga->dispend > 0 && (uint32_t) svga->dispend <= dfb->h
                && svga->monitor != NULL && svga->monitor->target_buffer != NULL
                && svga->y_add >= 0 && svga->y_add + svga->dispend <= svga->monitor->target_buffer->h
                && svga->x_add >= 0 && count > 0
                && svga->x_add + count <= svga->monitor->target_buffer->w) {
                uint32_t row_bytes = (svga->adv_flags & FLAG_NO_SHIFT3)
                    ? (uint32_t) svga->rowoffset
                    : ((uint32_t) svga->rowoffset << 3);
                if (row_bytes == dfb->stride) {
                    int n = (count <= (int) dfb->w) ? count : (int) dfb->w;
                    if (svga->lut_map)
                        radeon_scan_update_lut(dev, svga->pallook);
                    if (radeon_scanout_kick(dev, dfb_slot, dfb->ptr, dfb->w,
                                            svga->monitor->target_buffer,
                                            svga->x_add, svga->y_add, svga->dispend,
                                            n, count, svga->lut_map)) {
                        dev->scan_hwcursor_deferred = 0;
                        if (svga->vc == 0 && svga->dispon && !svga->line_callback
                            && !svga->dac_hwcursor_latch.ena && !svga->overlay_latch.ena
                            && !(svga->crtc[0x17] & 4) && !(svga->cgastat & 8)
                            && svga->dispend > 2) {
                            if (svga->hwcursor_latch.ena) {
                                dev->scan_hwcursor_deferred = 1;
                                svga->hwcursor_on           = 0;
                                svga->fast_scan_skip        = 2;
                            } else {
                                svga->fast_scan_skip = 1;
                            }
                        } else if (svga->hwcursor_on) {
                            radeon_display_scanout_wait(dev);
                        }
                        if (svga->firstline_draw == 2000)
                            svga->firstline_draw = 0;
                        svga->lastline_draw = 0;
                        svga->memaddr       = (svga->memaddr + (uint32_t) raw_count * 4u) & svga->vram_display_mask;
                        return;
                    }
                }
            }

            if (count > 0 && (svga->fullchange || svga->changedvram[mem_off >> 12] || svga->changedvram[(mem_off >> 12) + 1])) {
                if (((y + svga->y_add) >= 0)
                    && (svga->monitor->target_buffer != NULL)
                    && (svga->monitor->target_buffer->line[y + svga->y_add] != NULL)) {
                    uint32_t       *p   = &svga->monitor->target_buffer->line[y + svga->y_add][svga->x_add];
                    const uint32_t *src = dfb->ptr + (uint32_t) y * dfb->w;
                    int             n   = (count <= (int) dfb->w) ? count : (int) dfb->w;

                    if (svga->firstline_draw == 2000)
                        svga->firstline_draw = y;
                    svga->lastline_draw = y;

                    if (svga->lut_map && (dev->scan_cached_pal_ptr != svga->pallook || y == 0))
                        radeon_scan_update_lut(dev, svga->pallook);

                    radeon_scanout_convert_line(p, src, n, count, svga->lut_map,
                                                dev->scan_lut_r, dev->scan_lut_g, dev->scan_lut_b);
                }
            }
            svga->memaddr = (svga->memaddr + (uint32_t) raw_count * 4u) & svga->vram_display_mask;
            return;
        }
    }

    /* Plain VRAM 32bpp scanout (e.g. 2x Smoothvision FSAA resolved front buffer
       or desktop 2D when direct_fb is inactive): offload full-frame conversion
       to the background scanout worker thread + fast_scan_skip so the emulation
       thread avoids both scalar svga_render_32bit_span/LUT loops and ~60k/s
       per-scanline timer exits. */
    if (y == 0
        && !svga->force_old_addr && !svga->remap_required
        && !dev->scan_busy
        && !svga->interlace && !svga->vertical_linedbl && !svga->linedbl
        && svga->rowcount == 0 && svga->split >= svga->dispend
        && !svga->dac_hwcursor_on && !svga->overlay_on
        && svga->dispend > 0
        && svga->monitor != NULL && svga->monitor->target_buffer != NULL
        && svga->y_add >= 0 && svga->y_add + svga->dispend <= svga->monitor->target_buffer->h
        && svga->x_add >= 0) {
        int      raw_count   = svga->hdisp + svga->scrollcache + 1;
        int      count       = raw_count;
        int      max_w       = svga->monitor->target_buffer->w - svga->x_add;
        if (count > max_w)
            count = max_w;
        uint32_t mem_off     = svga->memaddr & svga->vram_display_mask;
        uint32_t row_bytes   = (svga->adv_flags & FLAG_NO_SHIFT3)
            ? (uint32_t) svga->rowoffset
            : ((uint32_t) svga->rowoffset << 3);
        uint32_t row_pixels  = row_bytes >> 2;
        uint32_t frame_bytes = (uint32_t) svga->dispend * row_bytes;

        if (count > 0
            && row_pixels > 0
            && svga->x_add + count <= svga->monitor->target_buffer->w
            && (row_bytes & 3u) == 0u
            && (mem_off & 3u) == 0u
            && frame_bytes <= svga->vram_display_mask + 1u
            && mem_off <= (svga->vram_display_mask + 1u) - frame_bytes) {
            int n     = (count <= (int) row_pixels) ? count : (int) row_pixels;
            int dirty = svga->fullchange;
            if (!dirty) {
                uint32_t p0 = mem_off >> 12;
                uint32_t p1 = (mem_off + frame_bytes - 1u) >> 12;
                for (uint32_t p = p0; p <= p1; p++) {
                    if (svga->changedvram[p]) {
                        dirty = 1;
                        break;
                    }
                }
            }
            if (dirty) {
                if (svga->lut_map)
                    radeon_scan_update_lut(dev, svga->pallook);
                if (radeon_scanout_kick(dev, -1, (const uint32_t *) &svga->vram[mem_off], row_pixels,
                                        svga->monitor->target_buffer,
                                        svga->x_add, svga->y_add, svga->dispend,
                                        n, count, svga->lut_map)) {
                    dev->scan_hwcursor_deferred = 0;
                    if (svga->vc == 0 && svga->dispon && !svga->line_callback
                        && !svga->dac_hwcursor_latch.ena && !svga->overlay_latch.ena
                        && !(svga->crtc[0x17] & 4) && !(svga->cgastat & 8)
                        && svga->dispend > 2) {
                        if (svga->hwcursor_latch.ena) {
                            dev->scan_hwcursor_deferred = 1;
                            svga->hwcursor_on           = 0;
                            svga->fast_scan_skip        = 2;
                        } else {
                            svga->fast_scan_skip = 1;
                        }
                    } else if (svga->hwcursor_on) {
                        radeon_display_scanout_wait(dev);
                    }
                    if (svga->firstline_draw == 2000)
                        svga->firstline_draw = 0;
                    svga->lastline_draw = 0;
                    svga->memaddr       = (svga->memaddr + (uint32_t) raw_count * 4u) & svga->vram_display_mask;
                    return;
                }
            } else if (svga->vc == 0 && svga->dispon && !svga->line_callback
                       && !svga->hwcursor_latch.ena && !svga->dac_hwcursor_latch.ena
                       && !svga->overlay_latch.ena && !(svga->crtc[0x17] & 4)
                       && !(svga->cgastat & 8) && svga->dispend > 2) {
                /* Unchanged VRAM frame with no cursor/overlay: skip remaining scanlines
                   without kicking the scanout worker or marking target_buffer dirty. */
                svga->fast_scan_skip = 1;
                svga->memaddr        = (svga->memaddr + (uint32_t) raw_count * 4u) & svga->vram_display_mask;
                return;
            }
        }
    }

    svga_render_32bpp_highres(svga);
}

void
radeon_recalctimings(svga_t *svga)
{
    radeon_t *dev = (radeon_t *) svga->priv;
    double    dot_hz;
    uint32_t  hblank_strt;

    radeon_display_scanout_wait(dev);
    radeon_draw_deferred_hwcursor(dev);
    dev->scan_frame_active = 0;

    radeon_update_hwcursor(dev);
    radeon_dac_mask_apply(dev);

    svga->dpms = !!(dev->crtc_ext_cntl & (RADEON_CRTC_HSYNC_DIS | RADEON_CRTC_VSYNC_DIS));

    if (!(dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)) {
        svga->bpp           = 8;
        svga->packed_chain4 = 0;
        radeon_update_fast_write(svga);
        svga->hoverride = 0;
        svga->lut_map   = 0;
        svga->adv_flags |= FLAG_PANNING_ATI;
        if ((dev->pll_regs[RADEON_PLL_VCLK_ECP_CNTL] & RADEON_VCLK_SRC_SEL_MASK) == RADEON_VCLK_SRC_PPLL) {
            dot_hz = radeon_dot_clock_hz(dev);
            if (dot_hz >= 1000000.0)
                svga->clock = (cpuclock * (double) (1ULL << 32)) / dot_hz;
        }
        return;
    }

    svga->hoverride               = 1;
    svga->hblank_sub              = 0;
    svga->monitor->mon_overscan_x = 0;
    svga->monitor->mon_overscan_y = 0;
    svga->adv_flags &= ~FLAG_PANNING_ATI;

    svga->packed_chain4 = 1;
    radeon_update_fast_write(svga);

    svga->char_width = 8;
    svga->htotal     = (int) (dev->crtc_h_total_disp & 0x1ffu) + 1;
    svga->hdisp_time = svga->hdisp = (int) ((dev->crtc_h_total_disp >> 16) & 0x1ffu) + 1;
    svga->vtotal     = (int) (dev->crtc_v_total_disp & 0x7ffu) + 1;
    svga->dispend    = (int) (dev->crtc_v_disp_active & 0x7ffu) + 1;
    svga->vsyncstart = (int) (dev->crtc_v_sync_strt_wid & 0x7ffu) + 1;

    hblank_strt          = (dev->crtc_h_sync_strt_wid >> 3) & 0x1ffu;
    svga->hblankstart    = (int) hblank_strt;
    svga->hblank_end_val = (int) ((hblank_strt + ((dev->crtc_h_sync_strt_wid >> 16) & 0x3fu) - 1) & 0x3fu);

    svga->rowcount  = (dev->crtc_gen_cntl & RADEON_CRTC_DBL_SCAN_EN) ? 1 : 0;
    svga->interlace = !!(dev->crtc_gen_cntl & RADEON_CRTC_INTERLACE_EN);
    svga->linedbl   = 0;
    svga->split     = 0xffffff;

    if (svga->interlace) {
        svga->vtotal     = (svga->vtotal + 1) >> 1;
        svga->dispend    = (svga->dispend + 1) >> 1;
        svga->vsyncstart = (svga->vsyncstart + 1) >> 1;
    }
    svga->vblankstart = svga->dispend;

    svga->lut_map       = !radeon_lut_is_identity(svga);
    svga->memaddr_latch = radeon_scanout_vram_off(dev) >> 2;

    dot_hz = radeon_dot_clock_hz(dev);
    if (dot_hz < 10000000.0) {
        double htot = (double) ((svga->htotal > 0 ? svga->htotal : 100) * 8);
        double vtot = (double) (svga->vtotal > 0 ? svga->vtotal : 525);
        dot_hz      = htot * vtot * 60.0;
    }
    svga->clock = (cpuclock * (double) (1ULL << 32)) / dot_hz;

    uint32_t pitch8 = dev->crtc_pitch & 0x7ffu;
    if (pitch8 == 0)
        pitch8 = (uint32_t) (svga->hdisp >> 3);

    switch ((dev->crtc_gen_cntl >> RADEON_CRTC_PIX_WIDTH_SHIFT) & 7u) {
        case 1: /* 4 bpp */
            svga->render    = radeon_render_4bpp_ext;
            svga->bpp       = 8;
            svga->rowoffset = (int) (pitch8 >> 1);
            svga->map8      = svga->pallook;
            break;
        case 2: /* 8 bpp */
            svga->render    = svga_render_8bpp_clone_highres;
            svga->bpp       = 8;
            svga->rowoffset = (int) pitch8;
            svga->map8      = svga->pallook;
            break;
        case 3: /* 15 bpp */
            svga->render    = svga_render_15bpp_highres;
            svga->bpp       = 15;
            svga->rowoffset = (int) (pitch8 * 2u);
            break;
        case 4: /* 16 bpp */
            svga->render    = svga_render_16bpp_highres;
            svga->bpp       = 16;
            svga->rowoffset = (int) (pitch8 * 2u);
            break;
        case 5: /* 24 bpp */
            svga->render    = svga_render_24bpp_highres;
            svga->bpp       = 24;
            svga->rowoffset = (int) (pitch8 * 3u);
            break;
        case 6: /* 32 bpp */
        default:
            svga->render    = radeon_render_32bpp_ext;
            svga->bpp       = 32;
            svga->rowoffset = (int) (pitch8 * 4u);
            break;
    }
    svga->hdisp *= 8;
    svga->vram_display_mask = dev->vram_mask;

    if ((dev->crtc_ext_cntl & RADEON_CRTC_DISPLAY_DIS) || (dev->dac_cntl & RADEON_DAC_PDWN)
        || !(dev->crtc_gen_cntl & RADEON_CRTC_EN) || (dev->crtc_gen_cntl & RADEON_CRTC_DISP_REQ_EN_B)) {
        svga->render = svga_render_blank;
    }
}

void
radeon_display_reset(radeon_t *dev)
{
    radeon_display_scanout_wait(dev);
    radeon_draw_deferred_hwcursor(dev);
    dev->scan_frame_active = 0;
    dev->scan_dfb_slot          = -1;

    dev->clock_cntl_index = 0;
    memset(dev->pll_regs, 0, sizeof(dev->pll_regs));
    /* Sensible power-on PLL defaults (27 MHz XTAL, ref_div 60, 157 MHz SCLK/MCLK). */
    dev->pll_regs[RADEON_PLL_CLK_PIN_CNTL]    = 0x0000003fu;
    dev->pll_regs[RADEON_PLL_PPLL_CNTL]       = 0x0000a003u;
    dev->pll_regs[RADEON_PLL_PPLL_REF_DIV]    = 60u;
    dev->pll_regs[RADEON_PLL_PPLL_DIV_0]      = 0x00030180u;
    dev->pll_regs[RADEON_PLL_PPLL_DIV_1]      = 0x00030180u;
    dev->pll_regs[RADEON_PLL_PPLL_DIV_2]      = 0x00030180u;
    dev->pll_regs[RADEON_PLL_PPLL_DIV_3]      = 0x00030180u;
    dev->pll_regs[RADEON_PLL_VCLK_ECP_CNTL]     = RADEON_VCLK_SRC_PPLL;
    dev->pll_regs[RADEON_PLL_M_SPLL_REF_FB_DIV] = 0x0046460cu; /* 157.5 MHz SCLK/MCLK */
    dev->pll_regs[RADEON_PLL_SPLL_CNTL]         = 0x0000cc00u;
    dev->pll_regs[RADEON_PLL_SCLK_CNTL]         = 0xffff8001u;
    dev->pll_regs[RADEON_PLL_MPLL_CNTL]         = 0x0000cc00u;
    dev->pll_regs[RADEON_PLL_MCLK_CNTL]         = 0x000f0001u;
    dev->pll_regs[RADEON_PLL_TEST_CNTL]         = 0x00000200u;
    dev->pll_regs[RADEON_PLL_CLK_PWRMGT_CNTL]   = RADEON_PLL_DLL_READY;
    dev->pll_test_count_base                    = 0;
    dev->pll_test_zero_tsc                      = tsc;
    dev->pll_test_acc                           = 0.0;
    radeon_ppll_commit(dev);

    dev->crtc_gen_cntl         = RADEON_CRTC_GEN_CNTL_DEFAULT;
    dev->crtc_ext_cntl         = RADEON_CRTC_EXT_CNTL_DEFAULT;
    dev->dac_cntl              = RADEON_DAC_CNTL_DEFAULT;
    dev->dac_cntl2             = 0;
    dev->dac_ext_cntl          = 0;
    dev->dac_mask_prog         = 0xff;
    dev->crtc_status           = 0;
    dev->crtc_h_total_disp     = 0;
    dev->crtc_h_sync_strt_wid  = 0;
    dev->crtc_v_total_disp     = 0;
    dev->crtc_v_disp_active    = 0;
    dev->crtc_v_sync_strt_wid  = 0;
    dev->crtc_vline_crnt_vline = 0;
    dev->crtc_crnt_frame       = 0;
    dev->crtc_gui_trig_vline   = 0;
    dev->crtc_offset           = 0;
    dev->crtc_offset_latched   = 0;
    dev->crtc_offset_cntl      = 0;
    dev->crtc_pflip_pending      = 0;
    dev->crtc_flip_fullchange    = 0;
    dev->r3d.direct_fb[0].valid  = 0;
    dev->r3d.direct_fb[1].valid  = 0;
    dev->cp_wait_pflip           = 0;
    dev->crtc_pitch            = 0;
    dev->display_base_addr     = 0;
    dev->ovr_clr               = 0;
    dev->ovr_wid_left_right    = 0;
    dev->ovr_wid_top_bottom    = 0;
    dev->fp_gen_cntl           = 0;
    dev->fp_horz_stretch       = 0;
    dev->fp_vert_stretch       = 0;
    dev->lvds_gen_cntl         = 0;
    dev->grph_buffer_cntl      = 0;
    dev->tmds_transmitter_cntl = 0;
    dev->disp_misc_cntl        = 0;
    dev->disp_pwr_man          = 0;
    dev->disp_output_cntl      = 0;

    dev->r200.fp2_gen_cntl            = 0;
    dev->r200.crtc2_h_total_disp      = 0;
    dev->r200.crtc2_h_sync_strt_wid   = 0;
    dev->r200.crtc2_v_total_disp      = 0;
    dev->r200.crtc2_v_sync_strt_wid   = 0;
    dev->r200.crtc2_vline_crnt_vline  = 0;
    dev->r200.crtc2_crnt_frame        = 0;
    dev->r200.crtc2_gui_trig_vline    = 0;
    dev->r200.crtc2_offset            = 0;
    dev->r200.crtc2_offset_cntl       = 0;
    dev->r200.crtc2_pitch             = 0;
    dev->r200.crtc2_display_base_addr = 0;
    dev->r200.cur2_offset             = 0;
    dev->r200.cur2_horz_vert_posn     = 0;
    dev->r200.cur2_horz_vert_off      = 0;
    dev->r200.cur2_clr0               = 0;
    dev->r200.cur2_clr1               = 0;
    dev->r200.grph2_buffer_cntl       = 0;
    dev->r200.crtc2_gen_cntl          = 0x04000000u; /* CRTC2_DISP_REQ_EN_B = 1 */
    dev->r200.crtc2_status            = 0;
    dev->r200.tv_master_cntl          = 0;
    dev->r200.tv_dac_cntl             = 0;
    dev->r200.disp_hw_debug           = 0;
    dev->r200.disp_merge_cntl         = 0xffff0000u;
    dev->r200.disp2_merge_cntl        = 0xffff0000u;
    dev->r200.pal2_index              = 0;
    memset(dev->r200.pal2, 0, sizeof(dev->r200.pal2));

    dev->palette_index      = 0;
    dev->cur_offset         = 0;
    dev->cur_horz_vert_posn = 0;
    dev->cur_horz_vert_off  = 0;
    dev->cur_clr0           = 0;
    dev->cur_clr1           = 0;

    dev->mem_vga_wp_sel = 0;
    dev->mem_vga_rp_sel = 0;
    radeon_update_banking(dev);
    radeon_dac_mask_apply(dev);
    svga_set_ramdac_type(&dev->svga, (dev->dac_cntl & RADEON_DAC_8BIT_EN) ? RAMDAC_8BIT : RAMDAC_6BIT);
}

uint32_t
radeon_display_read(radeon_t *dev, uint32_t addr, int *handled)
{
    *handled = 1;
    switch (addr) {
        case RADEON_CLOCK_CNTL_INDEX:
            return dev->clock_cntl_index;
        case RADEON_CLOCK_CNTL_DATA: {
            uint32_t idx = dev->clock_cntl_index & RADEON_PLL_ADDR_MASK;
            uint32_t val = dev->pll_regs[idx];
            if ((idx >= RADEON_PLL_PPLL_REF_DIV && idx <= RADEON_PLL_PPLL_DIV_3)
                || idx == RADEON_PLL_P2PLL_REF_DIV || idx == RADEON_PLL_P2PLL_DIV_0)
                val &= ~RADEON_PPLL_ATOMIC_UPDATE_R; /* atomic update done immediately */
            else if (idx == RADEON_PLL_TEST_CNTL) {
                if (!(dev->pll_regs[RADEON_PLL_TEST_CNTL] & (1u << 9)))
                    dev->pll_test_acc += RADEON_PLL_TEST_ACCESS_S * dev->ref_freq_hz;
                val = (val & 0x00ffffffu) | ((uint32_t) radeon_pll_test_count(dev) << 24);
            } else if (idx == RADEON_PLL_CLK_PWRMGT_CNTL)
                val |= RADEON_PLL_DLL_READY;
            if (radeon_do_log) {
                static uint32_t pll_rd_logs = 0;
                if (pll_rd_logs < 60u) {
                    pll_rd_logs++;
                    radeon_log("RADEON PLL RD: idx=0x%02x (cci=0x%03x) -> 0x%08x\n",
                               idx, dev->clock_cntl_index, val);
                }
            }
            return val;
        }
        case RADEON_CRTC_GEN_CNTL:
            return dev->crtc_gen_cntl;
        case RADEON_CRTC_EXT_CNTL:
            return dev->crtc_ext_cntl;
        case RADEON_DAC_CNTL:
            /* DAC_CMP_OUTPUT [7] is the read-only monitor-sense comparator;
               report a terminated CRT load attached whenever DAC is powered. */
            return (dev->dac_cntl & 0x00ffff7fu)
                | RADEON_DAC_CMP_OUTPUT
                | ((uint32_t) dev->dac_mask_prog << RADEON_DAC_MASK_SHIFT);
        case RADEON_DAC_CNTL2:
            return dev->dac_cntl2;
        case RADEON_DAC_EXT_CNTL:
            return dev->dac_ext_cntl;
        case RADEON_CRTC_STATUS: {
            uint32_t st = dev->crtc_status & RADEON_CRTC_VBLANK_SAVE;
            if (dev->svga.cgastat & 0x08)
                st |= RADEON_CRTC_VBLANK_CUR;
            return st;
        }
        case RADEON_PALETTE_INDEX:
            if (dev->is_r200 && (dev->dac_cntl2 & RADEON_DAC2_PALETTE_ACC_CTL))
                return dev->r200.pal2_index;
            return dev->palette_index;
        case RADEON_PALETTE_DATA:
        case RADEON_PALETTE_30_DATA:
            return radeon_palette_data_read(dev);
        case RADEON_CRTC_H_TOTAL_DISP:
            return dev->crtc_h_total_disp;
        case RADEON_CRTC_H_SYNC_STRT_WID:
            return dev->crtc_h_sync_strt_wid;
        case RADEON_CRTC_V_TOTAL_DISP:
            return dev->crtc_v_total_disp;
        case RADEON_CRTC_V_SYNC_STRT_WID:
            return dev->crtc_v_sync_strt_wid;
        case RADEON_CRTC_VLINE_CRNT_VLINE: {
            uint32_t vc = (uint32_t) dev->svga.vc;
            if ((dev->svga.fast_scan_skip < 0) ||
                (dev->scan_frame_active && dev->svga.dispend > 2
                 && vc == (uint32_t) (dev->svga.dispend - 1))) {
                uint64_t line_time = dev->svga.dispontime + dev->svga.dispofftime;
                if (line_time > 0u) {
                    uint64_t rem  = timer_get_remaining_u64(&dev->svga.timer);
                    uint64_t back = rem / line_time;
                    vc            = (back < vc) ? (uint32_t) (vc - back) : 0u;
                }
            }
            return (dev->crtc_vline_crnt_vline & 0x0000ffffu)
                | ((vc & 0x07ffu) << 16);
        }
        case RADEON_CRTC_CRNT_FRAME:
            return dev->crtc_crnt_frame;
        case RADEON_CRTC_GUI_TRIG_VLINE:
            return dev->crtc_gui_trig_vline;
        case RADEON_CRTC_OFFSET:
            return dev->crtc_offset;
        case RADEON_CRTC_OFFSET_CNTL:
            return dev->crtc_offset_cntl;
        case RADEON_CRTC_PITCH:
            return dev->crtc_pitch;
        case RADEON_DISPLAY_BASE_ADDR:
            return dev->display_base_addr;
        case RADEON_OVR_CLR:
            return dev->ovr_clr;
        case RADEON_OVR_WID_LEFT_RIGHT:
            return dev->ovr_wid_left_right;
        case RADEON_OVR_WID_TOP_BOTTOM:
            return dev->ovr_wid_top_bottom;
        case RADEON_CUR_OFFSET:
            return dev->cur_offset;
        case RADEON_CUR_HORZ_VERT_POSN:
            return dev->cur_horz_vert_posn;
        case RADEON_CUR_HORZ_VERT_OFF:
            return dev->cur_horz_vert_off;
        case RADEON_CUR_CLR0:
            return dev->cur_clr0;
        case RADEON_CUR_CLR1:
            return dev->cur_clr1;
        case RADEON_FP_GEN_CNTL:
            return dev->fp_gen_cntl;
        case RADEON_FP2_GEN_CNTL:
            return dev->r200.fp2_gen_cntl;
        case RADEON_FP_HORZ_STRETCH:
            return dev->fp_horz_stretch;
        case RADEON_FP_VERT_STRETCH:
            return dev->fp_vert_stretch;
        case RADEON_LVDS_GEN_CNTL:
            return dev->lvds_gen_cntl;
        case RADEON_GRPH_BUFFER_CNTL:
            return dev->grph_buffer_cntl;
        case RADEON_TMDS_TRANSMITTER_CNTL:
            return dev->tmds_transmitter_cntl;
        case RADEON_CRTC2_H_TOTAL_DISP:
            return dev->r200.crtc2_h_total_disp;
        case RADEON_CRTC2_H_SYNC_STRT_WID:
            return dev->r200.crtc2_h_sync_strt_wid;
        case RADEON_CRTC2_V_TOTAL_DISP:
            return dev->r200.crtc2_v_total_disp;
        case RADEON_CRTC2_V_SYNC_STRT_WID:
            return dev->r200.crtc2_v_sync_strt_wid;
        case RADEON_CRTC2_VLINE_CRNT_VLINE:
            return dev->r200.crtc2_vline_crnt_vline;
        case RADEON_CRTC2_CRNT_FRAME:
            return dev->r200.crtc2_crnt_frame;
        case RADEON_CRTC2_GUI_TRIG_VLINE:
            return dev->r200.crtc2_gui_trig_vline;
        case RADEON_CRTC2_OFFSET:
            return dev->r200.crtc2_offset;
        case RADEON_CRTC2_OFFSET_CNTL:
            return dev->r200.crtc2_offset_cntl;
        case RADEON_CRTC2_PITCH:
            return dev->r200.crtc2_pitch;
        case RADEON_CRTC2_DISPLAY_BASE_ADDR:
            return dev->r200.crtc2_display_base_addr;
        case RADEON_CUR2_OFFSET:
            return dev->r200.cur2_offset;
        case RADEON_CUR2_HORZ_VERT_POSN:
            return dev->r200.cur2_horz_vert_posn;
        case RADEON_CUR2_HORZ_VERT_OFF:
            return dev->r200.cur2_horz_vert_off;
        case RADEON_CUR2_CLR0:
            return dev->r200.cur2_clr0;
        case RADEON_CUR2_CLR1:
            return dev->r200.cur2_clr1;
        case RADEON_GRPH2_BUFFER_CNTL:
            return dev->r200.grph2_buffer_cntl;
        case RADEON_CRTC2_GEN_CNTL:
            return dev->r200.crtc2_gen_cntl;
        case RADEON_CRTC2_STATUS:
            return dev->r200.crtc2_status;
        case RADEON_TV_MASTER_CNTL:
            return dev->r200.tv_master_cntl;
        case RADEON_TV_DAC_CNTL:
            /* Report no CRT2/TV monitor attached on DAC2 comparator bits [30:28]. */
            return dev->r200.tv_dac_cntl & ~(7u << 28);
        case RADEON_DISP_MISC_CNTL:
            return dev->disp_misc_cntl;
        case RADEON_DISP_PWR_MAN:
            return dev->disp_pwr_man;
        case RADEON_DISP_HW_DEBUG:
            return dev->r200.disp_hw_debug;
        case RADEON_DISP_MERGE_CNTL:
            return dev->r200.disp_merge_cntl;
        case RADEON_DISP_OUTPUT_CNTL:
            return dev->disp_output_cntl;
        case RADEON_DISP2_MERGE_CNTL:
            return dev->r200.disp2_merge_cntl;
        default:
            *handled = 0;
            return 0;
    }
}

int
radeon_display_write(radeon_t *dev, uint32_t addr, uint32_t val)
{
    svga_t *svga = &dev->svga;

    switch (addr) {
        case RADEON_CLOCK_CNTL_INDEX:
            dev->clock_cntl_index = val & 0x000003ffu;
            svga_recalctimings(svga);
            return 1;
        case RADEON_CLOCK_CNTL_DATA: {
            if (!(dev->clock_cntl_index & RADEON_PLL_WR_EN))
                return 1;
            uint32_t idx = dev->clock_cntl_index & RADEON_PLL_ADDR_MASK;
            if (idx == RADEON_PLL_TEST_CNTL) {
                dev->pll_test_count_base = (uint8_t) (val >> 24);
                dev->pll_test_zero_tsc   = tsc;
                dev->pll_test_acc        = 0.0;
                dev->pll_regs[idx]       = val & 0x00ffffffu;
            } else {
                dev->pll_regs[idx] = val;
            }
            if ((idx >= RADEON_PLL_PPLL_REF_DIV && idx <= RADEON_PLL_PPLL_DIV_3)
                || idx == RADEON_PLL_PPLL_CNTL || idx == RADEON_PLL_VCLK_ECP_CNTL) {
                radeon_ppll_commit(dev);
                svga_recalctimings(svga);
            }
            if (radeon_do_log) {
                static uint32_t pll_logs = 0;
                if (pll_logs < 80u) {
                    pll_logs++;
                    radeon_log("RADEON PLL WR: idx=0x%02x (cci=0x%03x) val=0x%08x ref=0x%08x div3=0x%08x vclk=0x%08x dot=%.2fMHz\n",
                               idx, dev->clock_cntl_index, val, dev->ppll_work[0], dev->ppll_work[4],
                               dev->pll_regs[RADEON_PLL_VCLK_ECP_CNTL], radeon_dot_clock_hz(dev) / 1e6);
                }
            }
            return 1;
        }
        case RADEON_CRTC_GEN_CNTL: {
            uint32_t old = dev->crtc_gen_cntl;
            dev->crtc_gen_cntl = val;
            if ((old ^ val) & (RADEON_CRTC_EXT_DISP_EN | (7u << RADEON_CRTC_PIX_WIDTH_SHIFT))) {
                radeon_log("RADEON R100: mode CRTC_GEN_CNTL=0x%08x ext=%d pixw=%u hdisp=%u vdisp=%u pitch8=%u dot=%.2fMHz sel=%u vclk=0x%x fb=0x%08x dispbase=0x%08x\n",
                           val, !!(val & RADEON_CRTC_EXT_DISP_EN),
                           (val >> RADEON_CRTC_PIX_WIDTH_SHIFT) & 7u,
                           (((dev->crtc_h_total_disp >> 16) & 0x1ffu) + 1u) * 8u,
                           (dev->crtc_v_disp_active & 0x7ffu) + 1u,
                           dev->crtc_pitch & 0x7ffu,
                           radeon_dot_clock_hz(dev) / 1e6,
                           (dev->clock_cntl_index >> RADEON_PPLL_DIV_SEL_SHIFT) & 3u,
                           dev->pll_regs[RADEON_PLL_VCLK_ECP_CNTL] & 3u,
                           dev->mc_fb_location, dev->display_base_addr);
            }
            if ((old ^ val) & RADEON_CRTC_EXT_DISP_EN)
                radeon_update_banking(dev);
            svga->fullchange = svga->monitor->mon_changeframecount;
            if (((old ^ val) & ~(RADEON_CRTC_CUR_EN | RADEON_CRTC_CUR_MODE_MASK)) == 0u) {
                /* Cursor-only toggle/mode update: avoid resetting CRTC timings
                   or cancelling an in-flight fast_scan_skip frame mid-scanout. */
                radeon_update_hwcursor(dev);
                return 1;
            }
            svga_recalctimings(svga);
            return 1;
        }
        case RADEON_CRTC_EXT_CNTL: {
            uint32_t old = dev->crtc_ext_cntl;
            dev->crtc_ext_cntl = val;
            if ((old ^ val) & (RADEON_VGA_MEM_PS_EN | RADEON_CRTC_VGA_ATI_LINEAR))
                radeon_update_banking(dev);
            svga->fullchange = svga->monitor->mon_changeframecount;
            svga_recalctimings(svga);
            return 1;
        }
        case RADEON_DAC_CNTL:
            if (radeon_do_log) {
                static uint32_t dac_logs = 0;
                if (dac_logs < 12u) {
                    dac_logs++;
                    radeon_log("RADEON DAC: WR DAC_CNTL=0x%08x (8bit=%d pdwn=%d)\n",
                               val, !!(val & RADEON_DAC_8BIT_EN), !!(val & RADEON_DAC_PDWN));
                }
            }
            if (radeon_do_log && (val & RADEON_DAC_CMP_EN)) {
                static uint32_t cmp_logs = 0;
                if (cmp_logs < 16u) {
                    cmp_logs++;
                    radeon_log("RADEON DAC: load-detect probe DAC_CNTL=0x%08x DAC_EXT_CNTL=0x%08x\n",
                               val, dev->dac_ext_cntl);
                }
            }
            dev->dac_cntl      = val & ~RADEON_DAC_CMP_OUTPUT;
            dev->dac_mask_prog = (uint8_t) (val >> RADEON_DAC_MASK_SHIFT);
            svga_set_ramdac_type(svga, (val & RADEON_DAC_8BIT_EN) ? RAMDAC_8BIT : RAMDAC_6BIT);
            radeon_dac_mask_apply(dev);
            svga->fullchange = svga->monitor->mon_changeframecount;
            svga_recalctimings(svga);
            return 1;
        case RADEON_DAC_CNTL2:
            dev->dac_cntl2 = val;
            return 1;
        case RADEON_DAC_EXT_CNTL:
            dev->dac_ext_cntl = val;
            return 1;
        case RADEON_CRTC_STATUS:
            if (val & RADEON_CRTC_VBLANK_SAVE_CLR)
                dev->crtc_status &= ~RADEON_CRTC_VBLANK_SAVE;
            return 1;
        case RADEON_PALETTE_INDEX:
            if (dev->is_r200 && (dev->dac_cntl2 & RADEON_DAC2_PALETTE_ACC_CTL))
                dev->r200.pal2_index = val & 0x00ff00ffu;
            else
                dev->palette_index = val & 0x00ff00ffu;
            return 1;
        case RADEON_PALETTE_DATA:
            if (radeon_do_log) {
                uint32_t pidx = dev->palette_index & 0xffu;
                static uint32_t pal_logs = 0;
                if ((pidx == 0 || pidx == 128 || pidx == 255) && pal_logs < 18u) {
                    pal_logs++;
                    radeon_log("RADEON PAL: idx=%u data=0x%08x dac8=%d\n",
                               pidx, val, !!(dev->dac_cntl & RADEON_DAC_8BIT_EN));
                }
            }
            radeon_palette_data_write(dev, val, 0);
            return 1;
        case RADEON_PALETTE_30_DATA:
            if (radeon_do_log) {
                uint32_t pidx = dev->palette_index & 0xffu;
                static uint32_t pal30_logs = 0;
                if ((pidx == 0 || pidx == 128 || pidx == 255) && pal30_logs < 18u) {
                    pal30_logs++;
                    radeon_log("RADEON PAL30: idx=%u data=0x%08x\n", pidx, val);
                }
            }
            radeon_palette_data_write(dev, val, 1);
            return 1;
        case RADEON_CRTC_H_TOTAL_DISP:
            dev->crtc_h_total_disp = val;
            svga->fullchange       = svga->monitor->mon_changeframecount;
            svga_recalctimings(svga);
            return 1;
        case RADEON_CRTC_H_SYNC_STRT_WID:
            dev->crtc_h_sync_strt_wid = val;
            svga_recalctimings(svga);
            return 1;
        case RADEON_CRTC_V_TOTAL_DISP:
            dev->crtc_v_total_disp  = val;
            dev->crtc_v_disp_active = (val >> 16) & 0x7ffu;
            svga->fullchange        = svga->monitor->mon_changeframecount;
            svga_recalctimings(svga);
            return 1;
        case RADEON_CRTC_V_SYNC_STRT_WID:
            dev->crtc_v_sync_strt_wid = val;
            svga_recalctimings(svga);
            return 1;
        case RADEON_CRTC_VLINE_CRNT_VLINE:
            dev->crtc_vline_crnt_vline = (dev->crtc_vline_crnt_vline & 0xffff0000u) | (val & 0x0000ffffu);
            return 1;
        case RADEON_CRTC_GUI_TRIG_VLINE:
            dev->crtc_gui_trig_vline = val;
            return 1;
        case RADEON_CRTC_OFFSET: {
            uint32_t flip_mc = dev->display_base_addr + (val & 0x07fffff8u);
            radeon_3d_flush_target_vram_async(dev, flip_mc);
            if (dev->r3d.rt_fast_clear && flip_mc == dev->r3d.rt_fast_clear_off)
                radeon_2d_materialize_fast_clear(dev);
            if (radeon_do_log) {
                static uint32_t co_logs = 0;
                if (co_logs < 16u) {
                    co_logs++;
                    radeon_log("RADEON CRTC: OFFSET=0x%08x (prev=0x%08x) dispbase=0x%08x\n",
                               val, dev->crtc_offset, dev->display_base_addr);
                }
            }
            if ((val & 0x07fffff8u) != (dev->crtc_offset_latched & 0x07fffff8u)
                && (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                && (dev->crtc_gen_cntl & RADEON_CRTC_EN)
                && !svga->dpms) {
                dev->crtc_pflip_pending = 1;
                dev->crtc_flips_this_vsync++;
                dev->perf_pflips++;
                radeon_note_3d_present(dev);
                if (radeon_do_log)
                    radeon_vk_perf_pflip(dev);
                /* Pace fullscreen 3D page-flips submitted via CP to VSync so Frame N+1
                   cannot clear the active frontbuffer before CRTC scanout flips away. */
                if ((dev->cp_in_ring || dev->cp_ib_depth == 1) && dev->cp_ib_depth <= 1
                    && dev->r3d.draw_count > 0u) {
                    dev->cp_wait_pflip = 1;
                }
            }
            dev->crtc_offset = val;
            if (!(val & RADEON_CRTC_OFFSET_LOCK)) {
                dev->crtc_offset_latched = val;
                if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                    svga->memaddr_latch = radeon_scanout_vram_off(dev) >> 2;
            }
            if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                dev->crtc_flip_fullchange = 1;
            else
                svga->fullchange = 2;
            return 1;
        }
        case RADEON_CRTC_OFFSET_CNTL:
            if (radeon_do_log) {
                static uint32_t coc_logs = 0;
                if (coc_logs < 12u) {
                    coc_logs++;
                    radeon_log("RADEON CRTC: OFFSET_CNTL=0x%08x\n", val);
                }
            }
            dev->crtc_offset_cntl = val;
            return 1;
        case RADEON_CRTC_PITCH:
            dev->crtc_pitch  = val;
            svga->fullchange = svga->monitor->mon_changeframecount;
            svga_recalctimings(svga);
            return 1;
        case RADEON_DISPLAY_BASE_ADDR:
            dev->display_base_addr = val;
            if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                svga->memaddr_latch = radeon_scanout_vram_off(dev) >> 2;
            svga->fullchange = svga->monitor->mon_changeframecount;
            return 1;
        case RADEON_OVR_CLR:
            dev->ovr_clr = val;
            return 1;
        case RADEON_OVR_WID_LEFT_RIGHT:
            dev->ovr_wid_left_right = val;
            return 1;
        case RADEON_OVR_WID_TOP_BOTTOM:
            dev->ovr_wid_top_bottom = val;
            return 1;
        case RADEON_CUR_OFFSET:
            if (dev->cur_offset != val) {
                dev->cur_offset = val;
                radeon_update_hwcursor(dev);
                if ((dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) && svga->fullchange < 2)
                    svga->fullchange = 2;
            }
            return 1;
        case RADEON_CUR_HORZ_VERT_POSN:
            if (dev->cur_horz_vert_posn != val) {
                dev->cur_horz_vert_posn = val;
                radeon_update_hwcursor(dev);
                if ((dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) && svga->fullchange < 2)
                    svga->fullchange = 2;
            }
            return 1;
        case RADEON_CUR_HORZ_VERT_OFF:
            if (dev->cur_horz_vert_off != val) {
                dev->cur_horz_vert_off = val;
                radeon_update_hwcursor(dev);
                if ((dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) && svga->fullchange < 2)
                    svga->fullchange = 2;
            }
            return 1;
        case RADEON_CUR_CLR0:
            if (dev->cur_clr0 != (val & 0x00ffffffu)) {
                dev->cur_clr0 = val & 0x00ffffffu;
                if ((dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) && svga->fullchange < 2)
                    svga->fullchange = 2;
            }
            return 1;
        case RADEON_CUR_CLR1:
            if (dev->cur_clr1 != (val & 0x00ffffffu)) {
                dev->cur_clr1 = val & 0x00ffffffu;
                if ((dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN) && svga->fullchange < 2)
                    svga->fullchange = 2;
            }
            return 1;
        case RADEON_FP_GEN_CNTL:
            dev->fp_gen_cntl = val;
            return 1;
        case RADEON_FP2_GEN_CNTL:
            dev->r200.fp2_gen_cntl = val;
            return 1;
        case RADEON_FP_HORZ_STRETCH:
            dev->fp_horz_stretch = val;
            return 1;
        case RADEON_FP_VERT_STRETCH:
            dev->fp_vert_stretch = val;
            return 1;
        case RADEON_LVDS_GEN_CNTL:
            dev->lvds_gen_cntl = val;
            return 1;
        case RADEON_GRPH_BUFFER_CNTL:
            dev->grph_buffer_cntl = val;
            return 1;
        case RADEON_TMDS_TRANSMITTER_CNTL:
            dev->tmds_transmitter_cntl = val;
            return 1;
        case RADEON_CRTC2_H_TOTAL_DISP:
            dev->r200.crtc2_h_total_disp = val;
            return 1;
        case RADEON_CRTC2_H_SYNC_STRT_WID:
            dev->r200.crtc2_h_sync_strt_wid = val;
            return 1;
        case RADEON_CRTC2_V_TOTAL_DISP:
            dev->r200.crtc2_v_total_disp = val;
            return 1;
        case RADEON_CRTC2_V_SYNC_STRT_WID:
            dev->r200.crtc2_v_sync_strt_wid = val;
            return 1;
        case RADEON_CRTC2_VLINE_CRNT_VLINE:
            dev->r200.crtc2_vline_crnt_vline = val;
            return 1;
        case RADEON_CRTC2_CRNT_FRAME:
            dev->r200.crtc2_crnt_frame = val;
            return 1;
        case RADEON_CRTC2_GUI_TRIG_VLINE:
            dev->r200.crtc2_gui_trig_vline = val;
            return 1;
        case RADEON_CRTC2_OFFSET:
            dev->r200.crtc2_offset = val;
            return 1;
        case RADEON_CRTC2_OFFSET_CNTL:
            dev->r200.crtc2_offset_cntl = val;
            return 1;
        case RADEON_CRTC2_PITCH:
            dev->r200.crtc2_pitch = val;
            return 1;
        case RADEON_CRTC2_DISPLAY_BASE_ADDR:
            dev->r200.crtc2_display_base_addr = val;
            return 1;
        case RADEON_CUR2_OFFSET:
            dev->r200.cur2_offset = val;
            return 1;
        case RADEON_CUR2_HORZ_VERT_POSN:
            dev->r200.cur2_horz_vert_posn = val;
            return 1;
        case RADEON_CUR2_HORZ_VERT_OFF:
            dev->r200.cur2_horz_vert_off = val;
            return 1;
        case RADEON_CUR2_CLR0:
            dev->r200.cur2_clr0 = val;
            return 1;
        case RADEON_CUR2_CLR1:
            dev->r200.cur2_clr1 = val;
            return 1;
        case RADEON_GRPH2_BUFFER_CNTL:
            dev->r200.grph2_buffer_cntl = val;
            return 1;
        case RADEON_CRTC2_GEN_CNTL:
            dev->r200.crtc2_gen_cntl = val;
            return 1;
        case RADEON_CRTC2_STATUS:
            if (val & RADEON_CRTC_VBLANK_SAVE_CLR)
                dev->r200.crtc2_status &= ~RADEON_CRTC_VBLANK_SAVE;
            return 1;
        case RADEON_TV_MASTER_CNTL:
            dev->r200.tv_master_cntl = val;
            return 1;
        case RADEON_TV_DAC_CNTL:
            dev->r200.tv_dac_cntl = val & ~(7u << 28);
            return 1;
        case RADEON_DISP_MISC_CNTL:
            dev->disp_misc_cntl = val;
            return 1;
        case RADEON_DISP_PWR_MAN:
            dev->disp_pwr_man = val;
            return 1;
        case RADEON_DISP_HW_DEBUG:
            dev->r200.disp_hw_debug = val;
            return 1;
        case RADEON_DISP_MERGE_CNTL:
            dev->r200.disp_merge_cntl = val;
            return 1;
        case RADEON_DISP_OUTPUT_CNTL:
            dev->disp_output_cntl = val;
            return 1;
        case RADEON_DISP2_MERGE_CNTL:
            dev->r200.disp2_merge_cntl = val;
            return 1;
        default:
            return 0;
    }
}
