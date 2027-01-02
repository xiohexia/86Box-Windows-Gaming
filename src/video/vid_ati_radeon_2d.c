/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- 2D GUI acceleration engine.
 *
 *          Supports solid fills, mono/color 8x8 and 32x32 pattern fills,
 *          screen-to-screen blits (with X/Y direction and overlap safety),
 *          host-data blits (color & mono 1bpp expansion), Bresenham/two-point
 *          lines, scissoring, color compare, write masks, and full ROP3.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_ati_radeon.h>

static inline int
r100_sx14(uint32_t v)
{
    int32_t s = (int32_t) ((v & 0x3fffu) << 18) >> 18;
    return (int) s;
}

static inline int
r100_rop3_uses_src(uint8_t rop)
{
    return (rop & 0x33u) != ((rop >> 2) & 0x33u);
}

static inline int
r100_dst_bpp(const radeon_t *dev)
{
    switch (dev->dp_datatype & 0x0fu) {
        case RADEON_DST_8BPP_CI:
            return 1;
        case RADEON_DST_15BPP:
        case RADEON_DST_16BPP:
            return 2;
        case RADEON_DST_24BPP:
            return 3;
        case RADEON_DST_32BPP:
            return 4;
        default:
            return 0;
    }
}

static inline int
r100_brush_dt(const radeon_t *dev)
{
    return (int) ((dev->dp_datatype >> 8) & 0x0fu);
}

static inline int
r100_src_dt(const radeon_t *dev)
{
    return (int) ((dev->dp_datatype >> 16) & 0x03u);
}

static inline int
r100_lsb_first(const radeon_t *dev)
{
    return (int) ((dev->dp_datatype >> 30) & 1u);
}

static inline uint8_t
r100_rop3(const radeon_t *dev)
{
    return (uint8_t) ((dev->dp_mix >> 16) & 0xffu);
}

static inline int
r100_src_source(const radeon_t *dev)
{
    return (int) ((dev->dp_mix >> 8) & 0x07u);
}

static inline uint32_t
r100_apply_rop3(uint8_t rop, uint32_t dst, uint32_t src, uint32_t pat)
{
    /* Fast paths for the overwhelmingly common Windows 2D ROPs. */
    if (rop == 0xcc)
        return src;
    if (rop == 0xf0)
        return pat;
    if (rop == 0x00)
        return 0;
    if (rop == 0xff)
        return 0xffffffffu;
    if (rop == 0x55)
        return ~dst;
    if (rop == 0x5a)
        return dst ^ pat;
    if (rop == 0x66)
        return dst ^ src;
    if (rop == 0x88)
        return dst & src;
    if (rop == 0xee)
        return dst | src;

    /* General bitwise ROP3. */
    uint32_t res = 0;
    if (rop & 0x01) res |= (~pat & ~src & ~dst);
    if (rop & 0x02) res |= (~pat & ~src &  dst);
    if (rop & 0x04) res |= (~pat &  src & ~dst);
    if (rop & 0x08) res |= (~pat &  src &  dst);
    if (rop & 0x10) res |= ( pat & ~src & ~dst);
    if (rop & 0x20) res |= ( pat & ~src &  dst);
    if (rop & 0x40) res |= ( pat &  src & ~dst);
    if (rop & 0x80) res |= ( pat &  src &  dst);
    return res;
}

static inline uint32_t
r100_read_pixel(const radeon_t *dev, uint32_t base_vram, uint32_t pitch, int x, int y, int bpp)
{
    uint32_t off = (base_vram + (uint32_t) y * pitch + (uint32_t) x * (uint32_t) bpp) & dev->vram_mask;
    const uint8_t *p = &dev->svga.vram[off];

    switch (bpp) {
        case 1:
            return p[0];
        case 2:
            return (uint32_t) p[0] | ((uint32_t) p[1] << 8);
        case 3:
            return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16);
        case 4:
            return *(const uint32_t *) p;
        default:
            return 0;
    }
}

static inline void
r100_write_pixel(radeon_t *dev, uint32_t base_vram, uint32_t pitch, int x, int y, int bpp, uint32_t val)
{
    uint32_t off = (base_vram + (uint32_t) y * pitch + (uint32_t) x * (uint32_t) bpp) & dev->vram_mask;
    uint8_t *p   = &dev->svga.vram[off];
    dev->r3d.vram_block_gen[(off >> 16) & RADEON_VRAM_BLOCK_MASK]++;

    switch (bpp) {
        case 1:
            p[0] = (uint8_t) val;
            break;
        case 2:
            p[0] = (uint8_t) val;
            p[1] = (uint8_t) (val >> 8);
            break;
        case 3:
            p[0] = (uint8_t) val;
            p[1] = (uint8_t) (val >> 8);
            p[2] = (uint8_t) (val >> 16);
            break;
        case 4:
            *(uint32_t *) p = val;
            break;
        default:
            return;
    }
    dev->svga.changedvram[off >> 12] = dev->svga.monitor->mon_changeframecount;
}

static int
r100_brush_pixel(const radeon_t *dev, int x, int y, int bpp, uint32_t *out_clr)
{
    int bdt = r100_brush_dt(dev);

    if (bdt == RADEON_BRUSH_SOLID_COLOR || bdt == RADEON_BRUSH_NONE) {
        *out_clr = dev->dp_brush_frgd_clr;
        return 1;
    }

    int ox = (int) (dev->brush_yx & 0x1fu);
    int oy = (int) ((dev->brush_yx >> 8) & 0x1fu);
    int lsb = r100_lsb_first(dev);

    if (bdt == RADEON_BRUSH_8X8_MONO_FG_BG || bdt == RADEON_BRUSH_8X8_MONO_FG_LA) {
        int     col  = (x + ox) & 7;
        int     row  = (y + oy) & 7;
        uint8_t byte = (uint8_t) (dev->brush_data[row >> 2] >> ((row & 3) * 8));
        int     bit  = lsb ? ((byte >> col) & 1) : ((byte >> (7 - col)) & 1);
        if (!bit && bdt == RADEON_BRUSH_8X8_MONO_FG_LA)
            return 0;
        *out_clr = bit ? dev->dp_brush_frgd_clr : dev->dp_brush_bkgd_clr;
        return 1;
    }

    if (bdt == RADEON_BRUSH_32X32_MONO_FG_BG || bdt == RADEON_BRUSH_32X32_MONO_FG_LA) {
        int      col  = (x + ox) & 31;
        int      row  = (y + oy) & 31;
        uint32_t dw   = dev->brush_data[row & 31];
        uint8_t  byte = (uint8_t) (dw >> ((col >> 3) * 8));
        int      bit  = lsb ? ((byte >> (col & 7)) & 1) : ((byte >> (7 - (col & 7))) & 1);
        if (!bit && bdt == RADEON_BRUSH_32X32_MONO_FG_LA)
            return 0;
        *out_clr = bit ? dev->dp_brush_frgd_clr : dev->dp_brush_bkgd_clr;
        return 1;
    }

    if (bdt == RADEON_BRUSH_8X8_COLOR) {
        int col = (x + ox) & 7;
        int row = (y + oy) & 7;
        int idx = row * 8 + col;
        if (bpp == 1) {
            *out_clr = (dev->brush_data[idx >> 2] >> ((idx & 3) * 8)) & 0xffu;
        } else if (bpp == 2) {
            *out_clr = (dev->brush_data[idx >> 1] >> ((idx & 1) * 16)) & 0xffffu;
        } else {
            *out_clr = dev->brush_data[idx & 63];
        }
        return 1;
    }

    *out_clr = dev->dp_brush_frgd_clr;
    return 1;
}

static inline uint32_t
r100_bpp_mask(int bpp)
{
    if (bpp == 1)
        return 0x000000ffu;
    if (bpp == 2)
        return 0x0000ffffu;
    if (bpp == 3)
        return 0x00ffffffu;
    return 0xffffffffu;
}

/* Evaluate R100/R200 2D color compare (CLR_CMP_CNTL).
 * Returns: 0 = draw normally, 1 = reject (skip pixel),
 *          2 = CLR_CMP_FCN_SRC 7 match (store src ^ dp_src_frgd_clr).
 * Per ATI RRG (CLR_CMP_CNTL):
 *   bits [2:0]   CLR_CMP_FCN_SRC: 0=FALSE (never reject / always draw),
 *                                 1=TRUE  (always reject / never draw),
 *                                 4=EQ    (reject if src == key; src color-key),
 *                                 5=NE    (reject if src != key),
 *                                 7=XOR src with dp_src_frgd_clr if EQ.
 *   bits [10:8]  CLR_CMP_FCN_DST: 0=FALSE (never reject), 1=TRUE (always reject),
 *                                 4=EQ    (reject if dst == key),
 *                                 5=NE    (reject if dst != key).
 *   bits [25:24] CLR_CMP_SRC:     0=DST only, 1=SRC only, 2=BOTH, 3=always draw. */
static int
r100_clr_cmp_eval(const radeon_t *dev, uint32_t src, uint32_t dst, int bpp)
{
    if (dev->dp_gui_master_cntl & RADEON_GMC_CLR_CMP_CNTL_DIS)
        return 0;

    uint32_t cntl = dev->clr_cmp_cntl;
    uint32_t sel  = (cntl >> 24) & 0x03u;
    uint32_t fs   = cntl & 0x07u;
    uint32_t fd   = (cntl >> 8) & 0x07u;
    uint32_t msk  = dev->clr_cmp_mask & r100_bpp_mask(bpp);
    int      flip = 0;

    if ((sel == 1u || sel == 2u) && fs != 0u) {
        int eq = ((src & msk) == (dev->clr_cmp_clr_src & msk));
        if (fs == 1u || (fs == 4u && eq) || (fs == 5u && !eq))
            return 1;
        if (fs == 7u && eq)
            flip = 1;
    }
    if ((sel == 0u || sel == 2u) && fd != 0u) {
        int eq = ((dst & msk) == (dev->clr_cmp_clr_dst & msk));
        if (fd == 1u || (fd == 4u && eq) || (fd == 5u && !eq))
            return 1;
    }
    return flip ? 2 : 0;
}

static void
r100_plot_pixel(radeon_t *dev, int x, int y, uint32_t src, int bpp,
                uint32_t dst_base, uint32_t dst_pitch)
{
    if (x < dev->sc_left || x > dev->sc_right || y < dev->sc_top || y > dev->sc_bottom)
        return;
    if (x < 0 || y < 0)
        return;

    uint32_t pat = 0;
    if (!r100_brush_pixel(dev, x, y, bpp, &pat))
        return;

    uint8_t  rop     = r100_rop3(dev);
    int      wmsk_on = !(dev->dp_gui_master_cntl & RADEON_GMC_WR_MSK_DIS);
    uint32_t dst     = r100_read_pixel(dev, dst_base, dst_pitch, x, y, bpp);

    int cc = r100_clr_cmp_eval(dev, src, dst, bpp);
    if (cc == 1)
        return;

    uint32_t out = (cc == 2) ? (src ^ dev->dp_src_frgd_clr) : r100_apply_rop3(rop, dst, src, pat);
    if (wmsk_on)
        out = (out & dev->dp_write_mask) | (dst & ~dev->dp_write_mask);

    r100_write_pixel(dev, dst_base, dst_pitch, x, y, bpp, out);
}

static inline uint32_t
r100_mc_read_pixel(radeon_t *dev, uint32_t base_mc, uint32_t pitch, int x, int y, int bpp)
{
    uint32_t mc  = base_mc + (uint32_t) y * pitch + (uint32_t) x * (uint32_t) bpp;
    uint8_t  buf[4] = { 0, 0, 0, 0 };
    radeon_mc_read_bytes(dev, mc, buf, (uint32_t) bpp);
    return (uint32_t) buf[0] | ((uint32_t) buf[1] << 8)
        | ((uint32_t) buf[2] << 16) | ((uint32_t) buf[3] << 24);
}

static inline void
r100_mc_write_pixel(radeon_t *dev, uint32_t base_mc, uint32_t pitch, int x, int y, int bpp, uint32_t val)
{
    uint32_t mc  = base_mc + (uint32_t) y * pitch + (uint32_t) x * (uint32_t) bpp;
    uint8_t  buf[4];
    buf[0] = (uint8_t) val;
    buf[1] = (uint8_t) (val >> 8);
    buf[2] = (uint8_t) (val >> 16);
    buf[3] = (uint8_t) (val >> 24);
    radeon_mc_write_bytes(dev, mc, buf, (uint32_t) bpp);
}

void
radeon_2d_materialize_fast_clear(radeon_t *dev)
{
    if (!dev->r3d.rt_fast_clear)
        return;

    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->r3d.rt_fast_clear_off);
    uint32_t dst_pitch = dev->r3d.rt_fast_clear_pitch;
    int      bpp       = dev->r3d.rt_fast_clear_bpp;
    int      w         = dev->r3d.rt_fast_clear_w;
    int      h         = dev->r3d.rt_fast_clear_h;
    uint32_t clr       = dev->r3d.rt_fast_clear_val;

    dev->r3d.rt_fast_clear = 0;

    if (bpp <= 0 || w <= 0 || h <= 0 || dst_pitch == 0)
        return;

    radeon_mark_vram_dirty_blocks(dev, dst_base, dst_pitch * (uint32_t) h);

    for (int y = 0; y < h; y++) {
        uint32_t row_off = (dst_base + (uint32_t) y * dst_pitch) & dev->vram_mask;
        if (bpp == 4 && row_off + (uint32_t) w * 4u <= dev->vram_size) {
            uint32_t *p = (uint32_t *) &dev->svga.vram[row_off];
            for (int i = 0; i < w; i++)
                p[i] = clr;
            uint32_t end_pg = (row_off + (uint32_t) w * 4u - 1u) >> 12;
            for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
        } else if (bpp == 2 && row_off + (uint32_t) w * 2u <= dev->vram_size) {
            uint16_t *p   = (uint16_t *) &dev->svga.vram[row_off];
            uint16_t  c16 = (uint16_t) clr;
            for (int i = 0; i < w; i++)
                p[i] = c16;
            uint32_t end_pg = (row_off + (uint32_t) w * 2u - 1u) >> 12;
            for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
        } else if (bpp == 1 && row_off + (uint32_t) w <= dev->vram_size) {
            memset(&dev->svga.vram[row_off], (int) (clr & 0xffu), (size_t) w);
            uint32_t end_pg = (row_off + (uint32_t) w - 1u) >> 12;
            for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
        }
    }

    uint32_t col_off = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    if (dev->r3d.rt_fast_clear_off == col_off)
        dev->r3d.rt_dirty_from_vram = 1;
}

static void
r100_2d_sync_3d(radeon_t *dev, int skip_fc_materialize_dst, int uses_src)
{
    if (!dev->r3d.vk)
        return;

    uint32_t col_off = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    uint32_t zb_off  = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
    uint32_t rt_w = 0u, rt_h = 0u;
    radeon_3d_rt_dims(dev, &rt_w, &rt_h);
    uint32_t col_p   = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
    uint32_t zb_p    = dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK;
    uint32_t col_fmt = (dev->r3d.rb3d_cntl >> RADEON_RB3D_COLOR_FORMAT_SHIFT) & 0x0fu;
    uint32_t col_cpp = (col_fmt == RADEON_COLOR_FORMAT_RGB332 || col_fmt == RADEON_COLOR_FORMAT_Y8) ? 1u
        : ((col_fmt == RADEON_COLOR_FORMAT_RGB565 || col_fmt == RADEON_COLOR_FORMAT_ARGB1555
            || col_fmt == RADEON_COLOR_FORMAT_ARGB4444) ? 2u : 4u);
    uint32_t zb_fmt  = dev->r3d.rb3d_zstencilcntl & RADEON_DEPTH_FORMAT_MASK;
    uint32_t zb_cpp  = (zb_fmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) ? 2u : 4u;
    uint32_t col_sz  = (col_p ? col_p : (rt_w ? rt_w : 1024u)) * col_cpp * (rt_h ? rt_h : 768u);
    uint32_t zb_sz   = (zb_p ? zb_p : (rt_w ? rt_w : 1024u)) * zb_cpp * (rt_h ? rt_h : 768u);

    int      ydir  = (dev->dp_cntl & RADEON_DST_Y_TOP_TO_BOTTOM) ? 1 : -1;
    int      h     = (dev->dst_height > 0) ? dev->dst_height : 1;
    int      dy_hi = (ydir > 0) ? (dev->dst_y + h) : (dev->dst_y + 1);
    int      sy_hi = (ydir > 0) ? (dev->src_y + h) : (dev->src_y + 1);
    uint32_t d_off = dev->dst_offset;
    uint32_t d_end = d_off + ((dy_hi > 0 && dev->dst_pitch) ? (dev->dst_pitch * (uint32_t) dy_hi) : 1u);
    uint32_t s_off = dev->src_offset;
    uint32_t s_end = s_off + ((sy_hi > 0 && dev->src_pitch) ? (dev->src_pitch * (uint32_t) sy_hi) : 1u);

    if (dev->r3d.rt_fast_clear) {
        uint32_t fc_off = dev->r3d.rt_fast_clear_off;
        uint32_t fc_sz  = dev->r3d.rt_fast_clear_pitch * (uint32_t) dev->r3d.rt_fast_clear_h;
        int      hit_d  = (!skip_fc_materialize_dst) && (d_off < fc_off + fc_sz && d_end > fc_off);
        int      hit_s  = uses_src && (s_off < fc_off + fc_sz && s_end > fc_off);
        if (hit_d || hit_s)
            radeon_2d_materialize_fast_clear(dev);
    }

    /* Sync ALL overlapping GPU-dirty RT slots (not just the currently bound
       RB3D_COLOROFFSET) and any up-to-date direct_fb slots BEFORE the 2D blit
       reads or partially overwrites VRAM, preventing stale svga.vram / old
       direct_fb frames from leaking into textures or backbuffers. */
    if (radeon_mc_is_vram(dev, d_off))
        radeon_3d_sync_vram_range(dev, d_off, d_end);
    else
        radeon_3d_flush_host_rt(dev);
    if (uses_src) {
        if (radeon_mc_is_vram(dev, s_off))
            radeon_3d_sync_vram_range(dev, s_off, s_end);
        else
            radeon_3d_flush_host_rt(dev);
    }

    int touch_col_dst = (d_off < col_off + col_sz && d_end > col_off);
    int touch_zb      = (zb_off != 0u && d_off < zb_off + zb_sz && d_end > zb_off);

    if (touch_col_dst)
        dev->r3d.rt_dirty_from_vram = 1;
    if (touch_zb) {
        radeon_3d_flush(dev);
        dev->r3d.zb_dirty_from_vram = 1;
        dev->r3d.zb_fast_clear      = 0;
    }
}

static void
r100_2d_blt(radeon_t *dev, int allow_hostdata)
{
    int     bpp    = r100_dst_bpp(dev);
    int     w      = dev->dst_width;
    int     h      = dev->dst_height;
    int     xdir   = (dev->dp_cntl & RADEON_DST_X_LEFT_TO_RIGHT) ? 1 : -1;
    int     ydir   = (dev->dp_cntl & RADEON_DST_Y_TOP_TO_BOTTOM) ? 1 : -1;
    int     src_op = r100_src_source(dev);
    uint8_t rop    = r100_rop3(dev);
    int     bdt    = r100_brush_dt(dev);
    int     wmsk_on = !(dev->dp_gui_master_cntl & RADEON_GMC_WR_MSK_DIS);
    int     cmp_on  = !(dev->dp_gui_master_cntl & RADEON_GMC_CLR_CMP_CNTL_DIS) && (dev->clr_cmp_cntl & 0x0707u);
    int     uses_src = r100_rop3_uses_src(rop)
        && src_op != RADEON_SRC_SOURCE_HOST_DATA
        && src_op != RADEON_SRC_SOURCE_HOST_DATA_ALIGN;
    int     is_solid_fill = (rop == 0xf0 && (bdt == RADEON_BRUSH_SOLID_COLOR || bdt == RADEON_BRUSH_NONE)
                             && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu)
                             && radeon_mc_is_vram(dev, dev->dst_offset));

    /* Hardware fast-clear interception for full-RT 3D color/depth clears BEFORE
       forcing a VRAM readback sync: a full Z-clear only needs a GPU-side flush
       (no 3 MB color readback), and a full color clear does not need to read back
       the pixels it is about to completely overwrite. */
    if (is_solid_fill && dev->r3d.vk && bpp > 0 && w > 0 && h > 0 && dev->dst_pitch != 0) {
        int x0 = (xdir > 0) ? dev->dst_x : (dev->dst_x - w + 1);
        int x1 = x0 + w - 1;
        int y0 = (ydir > 0) ? dev->dst_y : (dev->dst_y - h + 1);
        int y1 = y0 + h - 1;

        if (x0 < dev->sc_left) x0 = dev->sc_left;
        if (x1 > dev->sc_right) x1 = dev->sc_right;
        if (y0 < dev->sc_top) y0 = dev->sc_top;
        if (y1 > dev->sc_bottom) y1 = dev->sc_bottom;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x0 <= x1 && y0 <= y1 && x0 == 0 && y0 == 0) {
            uint32_t rt_w = 0u, rt_h = 0u;
            uint32_t cp   = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
            radeon_3d_rt_dims(dev, &rt_w, &rt_h);
            if (rt_w >= 64u && rt_h >= 64u
                && ((uint32_t) (x1 + 1) >= rt_w || (rt_w == 2048u && x1 + 1 >= 2047))
                && ((uint32_t) (y1 + 1) >= rt_h || (rt_h == 2048u && y1 + 1 >= 2047))) {
                uint32_t clr      = dev->dp_brush_frgd_clr;
                uint32_t zb_off   = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
                uint32_t col_off  = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
                int      large_rt = (rt_w >= 320u && rt_h >= 200u);
                if (zb_off != 0u && dev->dst_offset == zb_off) {
                    /* Finish prior draws on GPU (keeping color hot on GPU without VRAM readback). */
                    radeon_3d_flush(dev);
                    dev->r3d.zb_fast_clear      = 1;
                    dev->r3d.zb_fast_clear_off  = zb_off;
                    dev->r3d.zb_fast_clear_val  = clr;
                    dev->r3d.zb_dirty_from_vram = 0;
                    radeon_vk_arm_depth_fast_clear(dev, zb_off, 1, clr, 1.0f, 0u);
                    return;
                }
                if (dev->r3d.draw_count > 0u
                    && (dev->dst_offset == col_off
                        || (large_rt && dev->r3d.prev_col_off != 0u && dev->dst_offset == dev->r3d.prev_col_off)
                        || (large_rt && cp != 0u && dev->dst_pitch == cp * (uint32_t) bpp))) {
                    if (dev->dst_offset == col_off)
                        radeon_3d_flush(dev);
                    if (dev->r3d.rt_fast_clear && dev->r3d.rt_fast_clear_off != dev->dst_offset)
                        radeon_2d_materialize_fast_clear(dev);
                    radeon_vk_invalidate_mc(dev, dev->dst_offset,
                                            dev->dst_offset + dev->dst_pitch * (uint32_t) (y1 + 1));
                    dev->r3d.rt_fast_clear       = 1;
                    dev->r3d.rt_fast_clear_off   = dev->dst_offset;
                    dev->r3d.rt_fast_clear_pitch = dev->dst_pitch;
                    dev->r3d.fc_vram_start       = radeon_mc_to_vram(dev, dev->dst_offset);
                    dev->r3d.fc_vram_size        = dev->dst_pitch * (uint32_t) (y1 + 1);
                    dev->r3d.rt_fast_clear_bpp   = bpp;
                    dev->r3d.rt_fast_clear_w     = x1 + 1;
                    dev->r3d.rt_fast_clear_h     = y1 + 1;
                    dev->r3d.rt_fast_clear_val   = clr;
                    if (dev->dst_offset == col_off)
                        dev->r3d.rt_dirty_from_vram = 0;
                    return;
                }
            }
            /* Per-slot GPU fast-clear for offscreen/small RTTs (e.g. 128x128 cubemap & reflection targets)
               cleared via 2D PAINT while RB3D_COLOROFFSET still points to another render target. */
            if (dev->r3d.draw_count > 0u
                && radeon_vk_try_slot_fast_clear(dev, dev->dst_offset, dev->dst_pitch,
                                                 bpp, x1 + 1, y1 + 1, dev->dp_brush_frgd_clr))
                return;
        }
    }

    /* Zero-copy GPU-to-GPU blit fast path: when a 32bpp VRAM->VRAM SRCCOPY copies
       from a live GPU-resident 3D render target (e.g. Catalyst OpenGL
       glCopyTexSubImage2D / post-process buffer copy), execute it directly via
       vkCmdCopyImage inside the active Vulkan command buffer instead of stalling
       the GPU for a full-screen CPU readback + memcpy. */
    if (dev->r3d.vk && rop == 0xcc && src_op == RADEON_SRC_SOURCE_MEMORY
        && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu)
        && bpp == 4 && w > 0 && h > 0 && dev->dst_pitch != 0 && dev->src_pitch != 0
        && xdir > 0 && ydir > 0
        && dev->src_offset != dev->dst_offset
        && dev->src_offset != 0u
        && radeon_mc_is_vram(dev, dev->dst_offset)) {
        int x0 = dev->dst_x;
        int x1 = x0 + w - 1;
        int y0 = dev->dst_y;
        int y1 = y0 + h - 1;
        if (x0 < dev->sc_left) x0 = dev->sc_left;
        if (x1 > dev->sc_right) x1 = dev->sc_right;
        if (y0 < dev->sc_top) y0 = dev->sc_top;
        if (y1 > dev->sc_bottom) y1 = dev->sc_bottom;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        int sx0 = dev->src_x + (x0 - dev->dst_x);
        int sy0 = dev->src_y + (y0 - dev->dst_y);
        int cw  = x1 - x0 + 1;
        int ch  = y1 - y0 + 1;
        if (cw >= 16 && ch >= 16 && x0 >= 0 && y0 >= 0 && sx0 >= 0 && sy0 >= 0
            && radeon_vk_try_gpu_blit(dev, dev->src_offset, dev->src_pitch, sx0, sy0,
                                      dev->dst_offset, dev->dst_pitch, x0, y0, cw, ch, bpp)) {
            if (cw >= 64 && ch >= 64
                && (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                && (dev->crtc_gen_cntl & RADEON_CRTC_EN)
                && dev->dst_offset == (dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u)))
                radeon_note_3d_present(dev);
            return;
        }
    }

    r100_2d_sync_3d(dev, is_solid_fill, uses_src);

    if (bpp == 0 || w <= 0 || h <= 0)
        return;

    /* Host-data source (3 = dword-aligned, 4 = byte-aligned) arms streaming
       via HOST_DATA0..7 / HOST_DATA_LAST only for register-triggered ops whose
       ROP actually consumes a source operand (never for PM4 PAINT packets). */
    if (allow_hostdata
        && (src_op == RADEON_SRC_SOURCE_HOST_DATA || src_op == RADEON_SRC_SOURCE_HOST_DATA_ALIGN)
        && r100_rop3_uses_src(rop)) {
        if (dev->r3d.vk && radeon_mc_is_vram(dev, dev->dst_offset) && dev->dst_pitch != 0) {
            int y_hi = (ydir > 0) ? (dev->dst_y + h) : (dev->dst_y + 1);
            if (y_hi > 0)
                radeon_vk_invalidate_mc(dev, dev->dst_offset, dev->dst_offset + dev->dst_pitch * (uint32_t) y_hi);
        }
        dev->host2d.active    = 1;
        dev->host2d.start_x   = dev->dst_x;
        dev->host2d.start_y   = dev->dst_y;
        dev->host2d.cur_x     = 0;
        dev->host2d.cur_y     = 0;
        dev->host2d.width     = w;
        dev->host2d.height    = h;
        dev->host2d.xdir      = xdir;
        dev->host2d.ydir      = ydir;
        dev->host2d.bpp       = bpp;
        dev->host2d.src_dt    = r100_src_dt(dev);
        dev->host2d.lsb_first = r100_lsb_first(dev);
        dev->host2d.byte_cnt  = 0;
        dev->r3d.tex_gen++;
        return;
    }

    int      dst_vram  = radeon_mc_is_vram(dev, dev->dst_offset);
    int      src_vram  = radeon_mc_is_vram(dev, dev->src_offset);
    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t src_base  = radeon_mc_to_vram(dev, dev->src_offset);
    uint32_t dst_pitch = dev->dst_pitch;
    uint32_t src_pitch = dev->src_pitch;

    if (dst_pitch == 0)
        return;

    /* Fast path: solid fill (PATCOPY with solid brush, no color compare, full write mask). */
    if (is_solid_fill) {
        int x0 = (xdir > 0) ? dev->dst_x : (dev->dst_x - w + 1);
        int x1 = x0 + w - 1;
        int y0 = (ydir > 0) ? dev->dst_y : (dev->dst_y - h + 1);
        int y1 = y0 + h - 1;

        if (x0 < dev->sc_left) x0 = dev->sc_left;
        if (x1 > dev->sc_right) x1 = dev->sc_right;
        if (y0 < dev->sc_top) y0 = dev->sc_top;
        if (y1 > dev->sc_bottom) y1 = dev->sc_bottom;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x0 > x1 || y0 > y1)
            return;

        uint32_t clr = dev->dp_brush_frgd_clr;

        /* If a partial solid fill hits a pending fast-cleared RT, materialize it first. */
        if (dev->r3d.rt_fast_clear && dev->dst_offset == dev->r3d.rt_fast_clear_off)
            radeon_2d_materialize_fast_clear(dev);
        if (dev->r3d.vk)
            radeon_vk_invalidate_mc(dev, dev->dst_offset, dev->dst_offset + dst_pitch * (uint32_t) (y1 + 1));
        radeon_mark_vram_dirty_blocks(dev, dst_base + (uint32_t) y0 * dst_pitch,
                                      dst_pitch * (uint32_t) (y1 - y0 + 1));
        dev->r3d.tex_gen++;
        for (int y = y0; y <= y1; y++) {
            uint32_t row_off = (dst_base + (uint32_t) y * dst_pitch + (uint32_t) x0 * (uint32_t) bpp) & dev->vram_mask;
            int      cnt     = x1 - x0 + 1;
            if (bpp == 4 && row_off + (uint32_t) cnt * 4u <= dev->vram_size) {
                uint32_t *p = (uint32_t *) &dev->svga.vram[row_off];
                for (int i = 0; i < cnt; i++)
                    p[i] = clr;
                uint32_t end_pg = (row_off + (uint32_t) cnt * 4u - 1u) >> 12;
                for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                    dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
            } else if (bpp == 2 && row_off + (uint32_t) cnt * 2u <= dev->vram_size) {
                uint16_t *p   = (uint16_t *) &dev->svga.vram[row_off];
                uint16_t  c16 = (uint16_t) clr;
                for (int i = 0; i < cnt; i++)
                    p[i] = c16;
                uint32_t end_pg = (row_off + (uint32_t) cnt * 2u - 1u) >> 12;
                for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                    dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
            } else if (bpp == 1 && row_off + (uint32_t) cnt <= dev->vram_size) {
                memset(&dev->svga.vram[row_off], (int) (clr & 0xffu), (size_t) cnt);
                uint32_t end_pg = (row_off + (uint32_t) cnt - 1u) >> 12;
                for (uint32_t pg = row_off >> 12; pg <= end_pg; pg++)
                    dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
            } else {
                for (int x = x0; x <= x1; x++)
                    r100_write_pixel(dev, dst_base, dst_pitch, x, y, bpp, clr);
            }
        }
        return;
    }

    if (dev->r3d.vk && dst_vram) {
        int y_hi = (ydir > 0) ? (dev->dst_y + h) : (dev->dst_y + 1);
        if (y_hi > 0)
            radeon_vk_invalidate_mc(dev, dev->dst_offset, dev->dst_offset + dst_pitch * (uint32_t) y_hi);
    }
    if (dst_vram) {
        int y_lo = (ydir > 0) ? dev->dst_y : (dev->dst_y - h + 1);
        if (y_lo < 0)
            y_lo = 0;
        radeon_mark_vram_dirty_blocks(dev, dst_base + (uint32_t) y_lo * dst_pitch,
                                      dst_pitch * (uint32_t) h);
        dev->r3d.tex_gen++;
    }

    /* Fast path: screen-to-screen or PCI-GART SRCCOPY with no color compare or write mask. */
    if (rop == 0xcc && src_op == RADEON_SRC_SOURCE_MEMORY && src_pitch > 0
        && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu)) {
        if (!src_vram || !dst_vram) {
            uint8_t row_buf[16384];
            for (int row = 0; row < h; row++) {
                int dy = dev->dst_y + row * ydir;
                int sy = dev->src_y + row * ydir;
                if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0 || sy < 0)
                    continue;
                if (xdir > 0) {
                    int x_start = 0;
                    int x_end   = w;
                    if (dev->dst_x + x_start < dev->sc_left)
                        x_start = dev->sc_left - dev->dst_x;
                    if (dev->dst_x + x_end - 1 > dev->sc_right)
                        x_end = dev->sc_right - dev->dst_x + 1;
                    if (x_start < x_end) {
                        int      dx  = dev->dst_x + x_start;
                        int      sx  = dev->src_x + x_start;
                        uint32_t len = (uint32_t) (x_end - x_start) * (uint32_t) bpp;
                        if (dx >= 0 && sx >= 0 && len <= sizeof(row_buf)) {
                            uint32_t s_mc = dev->src_offset + (uint32_t) sy * src_pitch + (uint32_t) sx * (uint32_t) bpp;
                            uint32_t d_mc = dev->dst_offset + (uint32_t) dy * dst_pitch + (uint32_t) dx * (uint32_t) bpp;
                            radeon_mc_read_bytes(dev, s_mc, row_buf, len);
                            radeon_mc_write_bytes(dev, d_mc, row_buf, len);
                            continue;
                        }
                    }
                }
                for (int col = 0; col < w; col++) {
                    int dx = dev->dst_x + col * xdir;
                    int sx = dev->src_x + col * xdir;
                    if (dx < dev->sc_left || dx > dev->sc_right || dx < 0 || sx < 0)
                        continue;
                    uint32_t src = src_vram
                        ? r100_read_pixel(dev, src_base, src_pitch, sx, sy, bpp)
                        : r100_mc_read_pixel(dev, dev->src_offset, src_pitch, sx, sy, bpp);
                    if (dst_vram)
                        r100_write_pixel(dev, dst_base, dst_pitch, dx, dy, bpp, src);
                    else
                        r100_mc_write_pixel(dev, dev->dst_offset, dst_pitch, dx, dy, bpp, src);
                }
            }
            return;
        }
        for (int row = 0; row < h; row++) {
            int dy = dev->dst_y + row * ydir;
            int sy = dev->src_y + row * ydir;
            if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0 || sy < 0)
                continue;
            if (xdir > 0) {
                int x_start = 0;
                int x_end   = w;
                if (dev->dst_x + x_start < dev->sc_left)
                    x_start = dev->sc_left - dev->dst_x;
                if (dev->dst_x + x_end - 1 > dev->sc_right)
                    x_end = dev->sc_right - dev->dst_x + 1;
                if (x_start < x_end) {
                    int      dx     = dev->dst_x + x_start;
                    int      sx     = dev->src_x + x_start;
                    uint32_t len    = (uint32_t) (x_end - x_start) * (uint32_t) bpp;
                    uint32_t d_off  = (dst_base + (uint32_t) dy * dst_pitch + (uint32_t) dx * (uint32_t) bpp) & dev->vram_mask;
                    uint32_t s_off  = (src_base + (uint32_t) sy * src_pitch + (uint32_t) sx * (uint32_t) bpp) & dev->vram_mask;
                    if (dx >= 0 && sx >= 0 && d_off + len <= dev->vram_size && s_off + len <= dev->vram_size) {
                        memmove(&dev->svga.vram[d_off], &dev->svga.vram[s_off], len);
                        uint32_t end_pg = (d_off + len - 1u) >> 12;
                        for (uint32_t pg = d_off >> 12; pg <= end_pg; pg++)
                            dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
                        continue;
                    }
                }
            }
            for (int col = 0; col < w; col++) {
                int dx = dev->dst_x + col * xdir;
                int sx = dev->src_x + col * xdir;
                if (dx < dev->sc_left || dx > dev->sc_right || dx < 0 || sx < 0)
                    continue;
                uint32_t src = r100_read_pixel(dev, src_base, src_pitch, sx, sy, bpp);
                r100_write_pixel(dev, dst_base, dst_pitch, dx, dy, bpp, src);
            }
        }
        if (w >= 64 && h >= 64 && dev->src_offset != dev->dst_offset
            && (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
            && (dev->crtc_gen_cntl & RADEON_CRTC_EN)
            && dev->dst_offset == (dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u)))
            radeon_note_3d_present(dev);
        return;
    }

    /* General pixel-by-pixel ROP3 / pattern / color-compare loop. */
    int need_src = (src_op == RADEON_SRC_SOURCE_MEMORY) && (src_pitch > 0);
    for (int row = 0; row < h; row++) {
        int dy = dev->dst_y + row * ydir;
        int sy = dev->src_y + row * ydir;
        if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0)
            continue;
        for (int col = 0; col < w; col++) {
            int dx = dev->dst_x + col * xdir;
            int sx = dev->src_x + col * xdir;
            if (dx < dev->sc_left || dx > dev->sc_right || dx < 0)
                continue;
            uint32_t src = (need_src && sx >= 0 && sy >= 0)
                ? (src_vram ? r100_read_pixel(dev, src_base, src_pitch, sx, sy, bpp)
                            : r100_mc_read_pixel(dev, dev->src_offset, src_pitch, sx, sy, bpp))
                : dev->dp_src_frgd_clr;
            if (dst_vram)
                r100_plot_pixel(dev, dx, dy, src, bpp, dst_base, dst_pitch);
            else {
                uint32_t pat = 0;
                if (r100_brush_pixel(dev, dx, dy, bpp, &pat)) {
                    uint32_t dst = r100_mc_read_pixel(dev, dev->dst_offset, dst_pitch, dx, dy, bpp);
                    int      cc  = r100_clr_cmp_eval(dev, src, dst, bpp);
                    if (cc != 1) {
                        uint32_t out = (cc == 2) ? (src ^ dev->dp_src_frgd_clr) : r100_apply_rop3(rop, dst, src, pat);
                        if (wmsk_on)
                            out = (out & dev->dp_write_mask) | (dst & ~dev->dp_write_mask);
                        r100_mc_write_pixel(dev, dev->dst_offset, dst_pitch, dx, dy, bpp, out);
                    }
                }
            }
        }
    }
}

static void
r100_2d_hostdata_dword(radeon_t *dev, uint32_t dw, int is_last)
{
    radeon_2d_host_t *hd = &dev->host2d;

    if (!hd->active)
        return;

    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t dst_pitch = dev->dst_pitch;
    if (dst_pitch == 0) {
        hd->active = 0;
        return;
    }

    if (hd->src_dt == RADEON_SRC_DATATYPE_MONO_FG_BG || hd->src_dt == RADEON_SRC_DATATYPE_MONO_FG_LA) {
        /* 32 monochrome pixels packed per dword (byte order: low byte first). */
        for (int b = 0; b < 4 && hd->cur_y < hd->height; b++) {
            uint8_t byte = (uint8_t) (dw >> (b * 8));
            for (int bit_i = 0; bit_i < 8 && hd->cur_y < hd->height; bit_i++) {
                int bit = hd->lsb_first ? ((byte >> bit_i) & 1) : ((byte >> (7 - bit_i)) & 1);
                int dx  = hd->start_x + hd->cur_x * hd->xdir;
                int dy  = hd->start_y + hd->cur_y * hd->ydir;

                if (bit || hd->src_dt == RADEON_SRC_DATATYPE_MONO_FG_BG) {
                    uint32_t clr = bit ? dev->dp_src_frgd_clr : dev->dp_src_bkgd_clr;
                    r100_plot_pixel(dev, dx, dy, clr, hd->bpp, dst_base, dst_pitch);
                }

                hd->cur_x++;
                if (hd->cur_x >= hd->width) {
                    hd->cur_x = 0;
                    hd->cur_y++;
                    /* Mono host-data rows are byte- or dword-padded depending on driver;
                       when a row finishes mid-byte or mid-dword, advance to next byte/row. */
                    break;
                }
            }
        }
    } else {
        dev->r3d.perf_hostdata_bytes += 4u;
        /* Fast path for unclipped left-to-right SRCCOPY color HOST_DATA (e.g. video/texture upload). */
        uint8_t rop     = r100_rop3(dev);
        int     wmsk_on = !(dev->dp_gui_master_cntl & RADEON_GMC_WR_MSK_DIS);
        int     cmp_on  = !(dev->dp_gui_master_cntl & RADEON_GMC_CLR_CMP_CNTL_DIS) && (dev->clr_cmp_cntl & 0x0707u);
        if (rop == 0xcc && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu)
            && hd->xdir > 0 && hd->byte_cnt == 0 && hd->cur_y < hd->height
            && (hd->bpp == 4 || hd->bpp == 2 || hd->bpp == 1)) {
            int pxs = 4 / hd->bpp;
            int dx  = hd->start_x + hd->cur_x;
            int dy  = hd->start_y + hd->cur_y * hd->ydir;
            if (hd->cur_x + pxs <= hd->width
                && dy >= dev->sc_top && dy <= dev->sc_bottom && dy >= 0
                && dx >= dev->sc_left && dx + pxs - 1 <= dev->sc_right && dx >= 0) {
                uint32_t off = (dst_base + (uint32_t) dy * dst_pitch + (uint32_t) dx * (uint32_t) hd->bpp) & dev->vram_mask;
                if (off + 4u <= dev->vram_size) {
                    *(uint32_t *) &dev->svga.vram[off] = dw;
                    dev->svga.changedvram[off >> 12]   = dev->svga.monitor->mon_changeframecount;
                    dev->r3d.vram_block_gen[(off >> 16) & RADEON_VRAM_BLOCK_MASK]++;
                    hd->cur_x += pxs;
                    if (hd->cur_x >= hd->width) {
                        hd->cur_x = 0;
                        hd->cur_y++;
                    }
                    if (is_last || hd->cur_y >= hd->height) {
                        hd->active = 0;
                        dev->r3d.tex_gen++;
                    }
                    return;
                }
            }
        }
        /* General color host-data: feed 4 bytes into pixel assembler. */
        for (int b = 0; b < 4 && hd->cur_y < hd->height; b++) {
            hd->byte_buf[hd->byte_cnt++] = (uint8_t) (dw >> (b * 8));
            if (hd->byte_cnt == hd->bpp) {
                uint32_t px = 0;
                for (int k = 0; k < hd->bpp; k++)
                    px |= (uint32_t) hd->byte_buf[k] << (k * 8);
                hd->byte_cnt = 0;

                int dx = hd->start_x + hd->cur_x * hd->xdir;
                int dy = hd->start_y + hd->cur_y * hd->ydir;
                r100_plot_pixel(dev, dx, dy, px, hd->bpp, dst_base, dst_pitch);

                hd->cur_x++;
                if (hd->cur_x >= hd->width) {
                    hd->cur_x = 0;
                    hd->cur_y++;
                }
            }
        }
    }

    if (is_last || hd->cur_y >= hd->height) {
        hd->active = 0;
        dev->r3d.tex_gen++;
    }
}

void
radeon_2d_hostdata_bulk(radeon_t *dev, const uint32_t *dws, uint32_t count, int ends_with_last)
{
    radeon_2d_host_t *hd = &dev->host2d;

    if (!hd->active || count == 0u)
        return;

    uint32_t dst_pitch = dev->dst_pitch;
    if (dst_pitch == 0u) {
        hd->active = 0;
        return;
    }

    uint8_t rop     = r100_rop3(dev);
    int     wmsk_on = !(dev->dp_gui_master_cntl & RADEON_GMC_WR_MSK_DIS);
    int     cmp_on  = !(dev->dp_gui_master_cntl & RADEON_GMC_CLR_CMP_CNTL_DIS) && (dev->clr_cmp_cntl & 0x0707u);
    if (hd->src_dt != RADEON_SRC_DATATYPE_MONO_FG_BG && hd->src_dt != RADEON_SRC_DATATYPE_MONO_FG_LA
        && rop == 0xcc && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu)
        && hd->xdir > 0 && hd->byte_cnt == 0 && hd->cur_y < hd->height
        && (hd->bpp == 4 || hd->bpp == 2 || hd->bpp == 1)
        && radeon_mc_is_vram(dev, dev->dst_offset)) {
        int y0 = (hd->ydir > 0) ? (hd->start_y + hd->cur_y) : (hd->start_y - (hd->height - 1));
        int y1 = (hd->ydir > 0) ? (hd->start_y + hd->height - 1) : (hd->start_y - hd->cur_y);
        if (hd->start_x >= 0 && hd->start_x >= dev->sc_left
            && (hd->start_x + hd->width - 1) <= dev->sc_right
            && y0 >= 0 && y0 >= dev->sc_top && y1 <= dev->sc_bottom) {
            uint32_t       dst_base = radeon_mc_to_vram(dev, dev->dst_offset);
            const uint8_t *src      = (const uint8_t *) dws;
            uint32_t       avail    = count * 4u;
            uint32_t       bpp      = (uint32_t) hd->bpp;
            uint32_t       min_off  = 0xffffffffu;
            uint32_t       max_off  = 0u;
            uint32_t       copied   = 0u;

            while (avail >= bpp && hd->cur_y < hd->height) {
                uint32_t row_rem_bytes = (uint32_t) (hd->width - hd->cur_x) * bpp;
                uint32_t take_bytes    = (avail < row_rem_bytes) ? avail : row_rem_bytes;
                if (bpp > 1u)
                    take_bytes &= ~(bpp - 1u);
                if (take_bytes == 0u)
                    break;
                int      dx  = hd->start_x + hd->cur_x;
                int      dy  = hd->start_y + hd->cur_y * hd->ydir;
                uint32_t off = (dst_base + (uint32_t) dy * dst_pitch + (uint32_t) dx * bpp) & dev->vram_mask;
                if (off + take_bytes > dev->vram_size)
                    break;
                memcpy(&dev->svga.vram[off], src, take_bytes);
                if (off < min_off)
                    min_off = off;
                if (off + take_bytes > max_off)
                    max_off = off + take_bytes;
                src += take_bytes;
                avail -= take_bytes;
                copied += take_bytes;
                hd->cur_x += (int) (take_bytes / bpp);
                if (hd->cur_x >= hd->width) {
                    hd->cur_x = 0;
                    hd->cur_y++;
                }
            }

            if (min_off < max_off) {
                uint32_t p0 = min_off >> 12;
                uint32_t p1 = (max_off - 1u) >> 12;
                uint32_t fc = dev->svga.monitor->mon_changeframecount;
                for (uint32_t p = p0; p <= p1; p++)
                    dev->svga.changedvram[p] = fc;
                radeon_mark_vram_dirty_blocks(dev, min_off, max_off - min_off);
            }

            dev->r3d.perf_hostdata_bytes += copied;
            if (avail > 0u && hd->cur_y < hd->height) {
                dev->r3d.perf_hostdata_bytes += avail;
                for (uint32_t b = 0; b < avail && hd->cur_y < hd->height; b++) {
                    hd->byte_buf[hd->byte_cnt++] = src[b];
                    if (hd->byte_cnt == hd->bpp) {
                        uint32_t px = 0;
                        for (int k = 0; k < hd->bpp; k++)
                            px |= (uint32_t) hd->byte_buf[k] << (k * 8);
                        hd->byte_cnt = 0;
                        int dx       = hd->start_x + hd->cur_x;
                        int dy       = hd->start_y + hd->cur_y * hd->ydir;
                        r100_plot_pixel(dev, dx, dy, px, hd->bpp, dst_base, dst_pitch);
                        hd->cur_x++;
                        if (hd->cur_x >= hd->width) {
                            hd->cur_x = 0;
                            hd->cur_y++;
                        }
                    }
                }
            }

            if (ends_with_last || hd->cur_y >= hd->height) {
                hd->active = 0;
                dev->r3d.tex_gen++;
            }
            return;
        }
    }

    for (uint32_t k = 0; k < count && hd->active; k++)
        r100_2d_hostdata_dword(dev, dws[k], ends_with_last && (k + 1u == count));
}

static void
r100_2d_line(radeon_t *dev)
{
    int bpp = r100_dst_bpp(dev);
    if (bpp == 0 || dev->dst_pitch == 0)
        return;

    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t dst_pitch = dev->dst_pitch;

    int x0 = (int) (int16_t) ((dev->dst_line_start & 0x3fffu) << 2) >> 2;
    int y0 = (int) (int16_t) (((dev->dst_line_start >> 16) & 0x3fffu) << 2) >> 2;
    int x1 = (int) (int16_t) ((dev->dst_line_end & 0x3fffu) << 2) >> 2;
    int y1 = (int) (int16_t) (((dev->dst_line_end >> 16) & 0x3fffu) << 2) >> 2;

    int dx  = abs(x1 - x0);
    int sx  = (x0 < x1) ? 1 : -1;
    int dy  = -abs(y1 - y0);
    int sy  = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int steps = 0;
    while (steps++ < 16384) {
        r100_plot_pixel(dev, x0, y0, dev->dp_brush_frgd_clr, bpp, dst_base, dst_pitch);
        if (x0 == x1 && y0 == y1)
            break;
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void
r100_apply_gmc(radeon_t *dev, uint32_t data)
{
    dev->dp_gui_master_cntl = data;
    dev->dp_datatype        = ((data & 0x0f00u) >> 8)
        | ((data & 0x00f0u) << 4)
        | ((data & 0x3000u) << 4)
        | ((data & 0x4000u) << 16);
    dev->dp_mix = (data & 0x00ff0000u) | ((data & 0x07000000u) >> 16);

    if (!(data & RADEON_GMC_SRC_PITCH_OFFSET_CNTL)) {
        dev->src_offset = dev->default_offset;
        dev->src_pitch  = dev->default_pitch;
        dev->src_tile   = dev->default_tile;
    }
    if (!(data & RADEON_GMC_DST_PITCH_OFFSET_CNTL)) {
        dev->dst_offset = dev->default_offset;
        dev->dst_pitch  = dev->default_pitch;
        dev->dst_tile   = dev->default_tile;
    }
    if (!(data & RADEON_GMC_SRC_CLIPPING)) {
        dev->src_sc_right  = dev->default_sc_right;
        dev->src_sc_bottom = dev->default_sc_bottom;
    }
    if (!(data & RADEON_GMC_DST_CLIPPING)) {
        dev->sc_left   = 0;
        dev->sc_top    = 0;
        dev->sc_right  = dev->default_sc_right;
        dev->sc_bottom = dev->default_sc_bottom;
    }
    if (data & RADEON_GMC_WR_MSK_DIS) {
        dev->dp_write_mask = 0xffffffffu;
        dev->clr_cmp_mask  = 0xffffffffu;
    }
    if (data & RADEON_GMC_CLR_CMP_CNTL_DIS)
        dev->clr_cmp_cntl &= ~0x00000707u;
    dev->dp_cntl |= RADEON_DST_X_LEFT_TO_RIGHT | RADEON_DST_Y_TOP_TO_BOTTOM;
}

void
radeon_2d_reset(radeon_t *dev)
{
    dev->default_offset     = 0;
    dev->default_pitch      = 0;
    dev->default_tile       = 0;
    dev->dst_offset         = 0;
    dev->dst_pitch          = 0;
    dev->dst_tile           = 0;
    dev->src_offset         = 0;
    dev->src_pitch          = 0;
    dev->src_tile           = 0;
    dev->src_x              = 0;
    dev->src_y              = 0;
    dev->dst_x              = 0;
    dev->dst_y              = 0;
    dev->dst_width          = 0;
    dev->dst_height         = 0;
    dev->dp_gui_master_cntl = 0;
    dev->dp_cntl            = RADEON_DST_X_LEFT_TO_RIGHT | RADEON_DST_Y_TOP_TO_BOTTOM;
    dev->dp_datatype        = 0;
    dev->dp_mix             = 0;
    dev->dp_write_mask      = 0xffffffffu;
    dev->dp_brush_bkgd_clr  = 0;
    dev->dp_brush_frgd_clr  = 0;
    dev->dp_src_bkgd_clr    = 0;
    dev->dp_src_frgd_clr    = 0;
    dev->brush_scale        = 0;
    dev->brush_yx           = 0;
    memset(dev->brush_data, 0, sizeof(dev->brush_data));
    dev->default_sc_right  = 0x1fff;
    dev->default_sc_bottom = 0x1fff;
    dev->sc_left           = 0;
    dev->sc_top            = 0;
    dev->sc_right          = 0x1fff;
    dev->sc_bottom         = 0x1fff;
    dev->src_sc_right      = 0x1fff;
    dev->src_sc_bottom     = 0x1fff;
    dev->clr_cmp_cntl      = 0;
    dev->clr_cmp_clr_src   = 0;
    dev->clr_cmp_clr_dst   = 0;
    dev->clr_cmp_mask      = 0xffffffffu;
    dev->dst_line_start    = 0;
    dev->dst_line_end      = 0;
    dev->dst_line_patcount = 0;
    dev->dst_bres_err      = 0;
    dev->dst_bres_inc      = 0;
    dev->dst_bres_dec      = 0;
    dev->dst_bres_lnth     = 0;
    dev->rb2d_dstcache_mode = 0;
    dev->rb3d_zcache_mode   = 0;
    dev->rb3d_dstcache_mode = 0;
    dev->isync_cntl         = 0;
    memset(dev->scl_palette, 0, sizeof(dev->scl_palette));
    memset(&dev->host2d, 0, sizeof(dev->host2d));
}

void
radeon_2d_soft_reset(radeon_t *dev)
{
    /* RBBM SOFT_RESET_E2 aborts in-flight 2D execution/host-data transfers
       without erasing programmed default/context registers (DEFAULT_OFFSET,
       DEFAULT_PITCH, DEFAULT_SC_BOTTOM_RIGHT, etc.). */
    memset(&dev->host2d, 0, sizeof(dev->host2d));
}

uint32_t
radeon_2d_read(radeon_t *dev, uint32_t addr, int *handled)
{
    *handled = 1;
    switch (addr) {
        case RADEON_DST_OFFSET:
            return dev->dst_offset;
        case RADEON_DST_PITCH:
            return dev->dst_pitch;
        case RADEON_DST_WIDTH:
            return (uint32_t) dev->dst_width;
        case RADEON_DST_HEIGHT:
            return (uint32_t) dev->dst_height;
        case RADEON_SRC_X:
            return (uint32_t) dev->src_x;
        case RADEON_SRC_Y:
            return (uint32_t) dev->src_y;
        case RADEON_DST_X:
            return (uint32_t) dev->dst_x;
        case RADEON_DST_Y:
            return (uint32_t) dev->dst_y;
        case RADEON_SRC_PITCH_OFFSET:
            return ((dev->src_offset >> 10) & 0x3fffffu)
                | ((dev->src_pitch << 16) & 0x3fc00000u)
                | (dev->src_tile << 30);
        case RADEON_DST_PITCH_OFFSET:
            return ((dev->dst_offset >> 10) & 0x3fffffu)
                | ((dev->dst_pitch << 16) & 0x3fc00000u)
                | (dev->dst_tile << 30);
        case RADEON_DP_GUI_MASTER_CNTL:
            return dev->dp_gui_master_cntl;
        case RADEON_BRUSH_SCALE:
            return dev->brush_scale;
        case RADEON_BRUSH_Y_X:
            return dev->brush_yx;
        case RADEON_DP_BRUSH_BKGD_CLR:
            return dev->dp_brush_bkgd_clr;
        case RADEON_DP_BRUSH_FRGD_CLR:
            return dev->dp_brush_frgd_clr;
        case RADEON_SRC_OFFSET:
            return dev->src_offset;
        case RADEON_SRC_PITCH:
            return dev->src_pitch;
        case RADEON_CLR_CMP_CNTL:
            return dev->clr_cmp_cntl;
        case RADEON_CLR_CMP_CLR_SRC:
            return dev->clr_cmp_clr_src;
        case RADEON_CLR_CMP_CLR_DST:
            return dev->clr_cmp_clr_dst;
        case RADEON_CLR_CMP_MASK:
            return dev->clr_cmp_mask;
        case RADEON_DP_SRC_FRGD_CLR:
            return dev->dp_src_frgd_clr;
        case RADEON_DP_SRC_BKGD_CLR:
            return dev->dp_src_bkgd_clr;
        case RADEON_DP_CNTL:
            return dev->dp_cntl;
        case RADEON_DP_DATATYPE:
            return dev->dp_datatype;
        case RADEON_DP_MIX:
            return dev->dp_mix;
        case RADEON_DP_WRITE_MASK:
            return dev->dp_write_mask;
        case RADEON_DEFAULT_OFFSET:
            return ((dev->default_offset >> 10) & 0x3fffffu)
                | ((dev->default_pitch << 16) & 0x3fc00000u)
                | (dev->default_tile << 30);
        case RADEON_DEFAULT_PITCH:
            return dev->default_pitch;
        case RADEON_DEFAULT_SC_BOTTOM_RIGHT:
            return ((uint32_t) dev->default_sc_right & 0x3fffu)
                | (((uint32_t) dev->default_sc_bottom & 0x3fffu) << 16);
        case RADEON_SC_TOP_LEFT:
            return ((uint32_t) dev->sc_left & 0x3fffu)
                | (((uint32_t) dev->sc_top & 0x3fffu) << 16);
        case RADEON_SC_BOTTOM_RIGHT:
            return ((uint32_t) dev->sc_right & 0x3fffu)
                | (((uint32_t) dev->sc_bottom & 0x3fffu) << 16);
        case RADEON_SRC_SC_BOTTOM_RIGHT:
            return ((uint32_t) dev->src_sc_right & 0x3fffu)
                | (((uint32_t) dev->src_sc_bottom & 0x3fffu) << 16);
        case RADEON_DST_TILE:
            return dev->dst_tile;
        case RADEON_FLUSH_1:
        case RADEON_DSTCACHE_CTLSTAT:
        case RADEON_RB2D_DSTCACHE_CTLSTAT:
        case RADEON_RB3D_ZCACHE_CTLSTAT:
        case RADEON_RB3D_DSTCACHE_CTLSTAT:
            return 0; /* cache flush idle */
        case RADEON_RB2D_DSTCACHE_MODE:
            return dev->rb2d_dstcache_mode;
        case RADEON_RB3D_ZCACHE_MODE:
            return dev->rb3d_zcache_mode;
        case RADEON_RB3D_DSTCACHE_MODE:
            return dev->rb3d_dstcache_mode;
        case RADEON_ISYNC_CNTL:
            return dev->isync_cntl;
        case RADEON_WAIT_UNTIL:
            return 0;
        default:
            if (addr >= RADEON_BRUSH_DATA0 && addr <= RADEON_BRUSH_DATA63)
                return dev->brush_data[(addr - RADEON_BRUSH_DATA0) >> 2];
            *handled = 0;
            return 0;
    }
}

int
radeon_2d_write(radeon_t *dev, uint32_t addr, uint32_t val)
{
    switch (addr) {
        case RADEON_DST_OFFSET:
            dev->dst_offset = val & 0xfffffff0u;
            return 1;
        case RADEON_DST_PITCH:
            dev->dst_pitch = val & 0x3fffu;
            return 1;
        case RADEON_DST_TILE:
            dev->dst_tile = val & 3u;
            return 1;
        case RADEON_DST_WIDTH:
            dev->dst_width = (int32_t) (val & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_DST_HEIGHT:
            dev->dst_height = (int32_t) (val & 0x3fffu);
            return 1;
        case RADEON_SRC_X:
            dev->src_x = r100_sx14(val);
            return 1;
        case RADEON_SRC_Y:
            dev->src_y = r100_sx14(val);
            return 1;
        case RADEON_DST_X:
            dev->dst_x = r100_sx14(val);
            return 1;
        case RADEON_DST_Y:
            dev->dst_y = r100_sx14(val);
            return 1;
        case RADEON_SRC_PITCH_OFFSET:
            dev->src_offset = (val & 0x3fffffu) << 10;
            dev->src_pitch  = (val & 0x3fc00000u) >> 16;
            dev->src_tile   = (val >> 30) & 3u;
            return 1;
        case RADEON_DST_PITCH_OFFSET:
            dev->dst_offset = (val & 0x3fffffu) << 10;
            dev->dst_pitch  = (val & 0x3fc00000u) >> 16;
            dev->dst_tile   = (val >> 30) & 3u;
            return 1;
        case RADEON_SRC_Y_X:
            dev->src_x = r100_sx14(val);
            dev->src_y = r100_sx14(val >> 16);
            return 1;
        case RADEON_DST_Y_X:
            dev->dst_x = r100_sx14(val);
            dev->dst_y = r100_sx14(val >> 16);
            return 1;
        case RADEON_DST_HEIGHT_WIDTH:
            dev->dst_width  = (int32_t) (val & 0x3fffu);
            dev->dst_height = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_DP_GUI_MASTER_CNTL:
            if (radeon_do_log) {
                static uint32_t gmc_logs = 0;
                if (gmc_logs < 10u) {
                    gmc_logs++;
                    radeon_log("RADEON 2D: DP_GUI_MASTER_CNTL = 0x%08x\n", val);
                }
            }
            r100_apply_gmc(dev, val);
            return 1;
        case RADEON_BRUSH_SCALE:
            dev->brush_scale = val;
            return 1;
        case RADEON_BRUSH_Y_X:
            dev->brush_yx = val;
            return 1;
        case RADEON_DP_BRUSH_BKGD_CLR:
            dev->dp_brush_bkgd_clr = val;
            return 1;
        case RADEON_DP_BRUSH_FRGD_CLR:
            dev->dp_brush_frgd_clr = val;
            return 1;
        case RADEON_DST_WIDTH_X:
            dev->dst_x     = r100_sx14(val);
            dev->dst_width = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_DST_HEIGHT_WIDTH_8:
            dev->dst_width  = (int32_t) (val & 0x3fffu);
            dev->dst_height = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_SRC_X_Y:
            dev->src_y = r100_sx14(val);
            dev->src_x = r100_sx14(val >> 16);
            return 1;
        case RADEON_DST_X_Y:
            dev->dst_y = r100_sx14(val);
            dev->dst_x = r100_sx14(val >> 16);
            return 1;
        case RADEON_DST_WIDTH_HEIGHT:
            dev->dst_height = (int32_t) (val & 0x3fffu);
            dev->dst_width  = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_DST_WIDTH_X_INCY:
            dev->dst_x     = r100_sx14(val);
            dev->dst_width = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            dev->dst_y++;
            return 1;
        case RADEON_DST_HEIGHT_Y:
            dev->dst_y      = r100_sx14(val);
            dev->dst_height = (int32_t) ((val >> 16) & 0x3fffu);
            return 1;
        case RADEON_SRC_OFFSET:
            dev->src_offset = val & 0xfffffff0u;
            return 1;
        case RADEON_SRC_PITCH:
            dev->src_pitch = val & 0x3fffu;
            return 1;
        case RADEON_DST_HEIGHT_WIDTH_BW:
            dev->dst_width  = (int32_t) (val & 0x3fffu);
            dev->dst_height = (int32_t) ((val >> 16) & 0x3fffu);
            r100_2d_blt(dev, 1);
            return 1;
        case RADEON_CLR_CMP_CNTL:
            dev->clr_cmp_cntl = val;
            return 1;
        case RADEON_CLR_CMP_CLR_SRC:
            dev->clr_cmp_clr_src = val;
            return 1;
        case RADEON_CLR_CMP_CLR_DST:
            dev->clr_cmp_clr_dst = val;
            return 1;
        case RADEON_CLR_CMP_MASK:
            dev->clr_cmp_mask = val;
            return 1;
        case RADEON_DP_SRC_FRGD_CLR:
            dev->dp_src_frgd_clr = val;
            return 1;
        case RADEON_DP_SRC_BKGD_CLR:
            dev->dp_src_bkgd_clr = val;
            return 1;
        case RADEON_DST_LINE_START:
            dev->dst_line_start = val;
            return 1;
        case RADEON_DST_LINE_END:
            dev->dst_line_end = val;
            r100_2d_line(dev);
            return 1;
        case RADEON_DST_LINE_PATCOUNT:
            dev->dst_line_patcount = val;
            return 1;
        case RADEON_DST_BRES_ERR:
            dev->dst_bres_err = (int32_t) val;
            return 1;
        case RADEON_DST_BRES_INC:
            dev->dst_bres_inc = (int32_t) val;
            return 1;
        case RADEON_DST_BRES_DEC:
            dev->dst_bres_dec = (int32_t) val;
            return 1;
        case RADEON_DST_BRES_LNTH:
        case RADEON_DST_BRES_LNTH_SUB:
            dev->dst_bres_lnth = val;
            return 1;
        case RADEON_SC_LEFT:
            dev->sc_left = r100_sx14(val);
            return 1;
        case RADEON_SC_RIGHT:
            dev->sc_right = r100_sx14(val);
            return 1;
        case RADEON_SC_TOP:
            dev->sc_top = r100_sx14(val);
            return 1;
        case RADEON_SC_BOTTOM:
            dev->sc_bottom = r100_sx14(val);
            return 1;
        case RADEON_SRC_SC_RIGHT:
            dev->src_sc_right = r100_sx14(val);
            return 1;
        case RADEON_SRC_SC_BOTTOM:
            dev->src_sc_bottom = r100_sx14(val);
            return 1;
        case RADEON_DP_CNTL:
            dev->dp_cntl = val;
            return 1;
        case RADEON_DP_CNTL_XDIR_YDIR_YMAJOR:
            dev->dp_cntl = (dev->dp_cntl & ~3u)
                | ((val & (1u << 31)) ? RADEON_DST_X_LEFT_TO_RIGHT : 0u)
                | ((val & (1u << 15)) ? RADEON_DST_Y_TOP_TO_BOTTOM : 0u);
            return 1;
        case RADEON_DP_DATATYPE:
            dev->dp_datatype = val;
            return 1;
        case RADEON_DP_MIX:
            dev->dp_mix = val;
            return 1;
        case RADEON_DP_WRITE_MASK:
            dev->dp_write_mask = val;
            return 1;
        case RADEON_DEFAULT_OFFSET:
            if (radeon_do_log) {
                static uint32_t def_logs = 0;
                if (def_logs < 8u) {
                    def_logs++;
                    radeon_log("RADEON 2D: DEFAULT_OFFSET=0x%08x\n", val);
                }
            }
            dev->default_offset = (val & 0x3fffffu) << 10;
            if (val & 0x3fc00000u)
                dev->default_pitch = (val & 0x3fc00000u) >> 16;
            dev->default_tile = (val >> 30) & 3u;
            return 1;
        case RADEON_DEFAULT_PITCH:
            if (radeon_do_log) {
                static uint32_t dp_logs = 0;
                if (dp_logs < 8u) {
                    dp_logs++;
                    radeon_log("RADEON 2D: DEFAULT_PITCH=0x%08x\n", val);
                }
            }
            /* On R100 DEFAULT_PITCH [7:0] is in 64-byte units and [17:16] is tile. */
            dev->default_pitch = (val & 0xffu) << 6;
            dev->default_tile  = (val >> 16) & 3u;
            return 1;
        case RADEON_DEFAULT_SC_BOTTOM_RIGHT:
            dev->default_sc_right  = r100_sx14(val);
            dev->default_sc_bottom = r100_sx14(val >> 16);
            return 1;
        case RADEON_SC_TOP_LEFT:
            dev->sc_left = r100_sx14(val);
            dev->sc_top  = r100_sx14(val >> 16);
            return 1;
        case RADEON_SC_BOTTOM_RIGHT:
            dev->sc_right  = r100_sx14(val);
            dev->sc_bottom = r100_sx14(val >> 16);
            return 1;
        case RADEON_SRC_SC_BOTTOM_RIGHT:
            dev->src_sc_right  = r100_sx14(val);
            dev->src_sc_bottom = r100_sx14(val >> 16);
            return 1;
        case RADEON_FLUSH_1:
        case RADEON_DSTCACHE_CTLSTAT:
        case RADEON_RB2D_DSTCACHE_CTLSTAT:
        case RADEON_RB3D_ZCACHE_CTLSTAT:
        case RADEON_RB3D_DSTCACHE_CTLSTAT:
            /* Internal on-chip pixel/Z cache flush: VRAM Vulkan RTs stay coherent
               without forcing a mid-frame submit, while host AGP/GART RTs must
               read back before guest CPU reads them directly from system RAM. */
            radeon_3d_flush_host_rt(dev);
            return 1;
        case RADEON_WAIT_UNTIL:
            if (val & (RADEON_WAIT_3D_IDLE | RADEON_WAIT_3D_IDLECLEAN | RADEON_WAIT_HOST_IDLECLEAN))
                radeon_3d_flush_host_rt(dev);
            if ((val & (1u << 0)) && dev->crtc_pflip_pending && dev->cp_ib_depth <= 1) {
                uint32_t flip_mc = dev->display_base_addr + (dev->crtc_offset & 0x07fffff8u);
                radeon_3d_flush_target_vram_async(dev, flip_mc);
                dev->cp_wait_pflip = 1;
            }
            if (radeon_do_log && (val & 0x0fu)) {
                static uint32_t wu_logs = 0;
                if (wu_logs < 12u) {
                    wu_logs++;
                    radeon_log("RADEON WAIT_UNTIL: val=0x%08x pflip_pend=%d wait_pflip=%d\n",
                               val, dev->crtc_pflip_pending, dev->cp_wait_pflip);
                }
            }
            return 1;
        case RADEON_RB2D_DSTCACHE_MODE:
            dev->rb2d_dstcache_mode = val;
            return 1;
        case RADEON_RB3D_ZCACHE_MODE:
            dev->rb3d_zcache_mode = val;
            return 1;
        case RADEON_RB3D_DSTCACHE_MODE:
            dev->rb3d_dstcache_mode = val;
            return 1;
        case RADEON_ISYNC_CNTL:
            dev->isync_cntl = val;
            return 1;
        case RADEON_HOST_DATA_LAST:
            r100_2d_hostdata_dword(dev, val, 1);
            return 1;
        default:
            if (addr >= RADEON_BRUSH_DATA0 && addr <= RADEON_BRUSH_DATA63) {
                dev->brush_data[(addr - RADEON_BRUSH_DATA0) >> 2] = val;
                return 1;
            }
            if (addr >= RADEON_HOST_DATA0 && addr <= RADEON_HOST_DATA7) {
                r100_2d_hostdata_dword(dev, val, 0);
                return 1;
            }
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* PM4 Type-3 2D Packet Dispatcher (called from vid_ati_radeon_cp.c). */
/* ------------------------------------------------------------------ */
static void
r100_2d_set_pitch_offset(radeon_t *dev, int is_dst, uint32_t val)
{
    uint32_t off   = (val & 0x3fffffu) << 10;
    uint32_t pitch = (val & 0x3fc00000u) >> 16;
    uint32_t tile  = (val >> 30) & 3u;
    if (is_dst) {
        dev->dst_offset = off;
        dev->dst_pitch  = pitch;
        dev->dst_tile   = tile;
    } else {
        dev->src_offset = off;
        dev->src_pitch  = pitch;
        dev->src_tile   = tile;
    }
}

static int
r100_2d_parse_brush(radeon_t *dev, uint32_t g, const uint32_t *pl, uint32_t count, uint32_t *pp)
{
    uint32_t p  = *pp;
    uint32_t bt = (g >> RADEON_GMC_BRUSH_SHIFT) & 0x0fu;

    switch (bt) {
        case RADEON_BRUSH_NONE:
            break;
        case RADEON_BRUSH_SOLID_COLOR:
            if (p >= count)
                return 0;
            dev->dp_brush_frgd_clr = pl[p++];
            break;
        case RADEON_BRUSH_8X8_MONO_FG_BG:
            if (p + 4u > count)
                return 0;
            dev->dp_brush_bkgd_clr = pl[p++];
            dev->dp_brush_frgd_clr = pl[p++];
            dev->brush_data[0]     = pl[p++];
            dev->brush_data[1]     = pl[p++];
            break;
        case RADEON_BRUSH_8X8_MONO_FG_LA:
            if (p + 3u > count)
                return 0;
            dev->dp_brush_frgd_clr = pl[p++];
            dev->brush_data[0]     = pl[p++];
            dev->brush_data[1]     = pl[p++];
            break;
        case 2:
        case 3:
        case 4:
        case 5: {
            uint32_t need = (bt & 1u) ? 2u : 3u;
            if (p + need > count)
                return 0;
            if (!(bt & 1u))
                dev->dp_brush_bkgd_clr = pl[p++];
            dev->dp_brush_frgd_clr = pl[p++];
            uint32_t m             = pl[p++] & 0xffu;
            uint8_t  rows[8];
            for (int r = 0; r < 8; r++) {
                int sh = r100_lsb_first(dev) ? r : (7 - r);
                rows[r] = (bt <= 3u) ? (uint8_t) m : (uint8_t) (((m >> sh) & 1u) ? 0xffu : 0x00u);
            }
            memcpy(dev->brush_data, rows, 8);
            /* Treat expanded 8x1 / 1x8 as 8x8 mono in dp_datatype. */
            dev->dp_datatype = (dev->dp_datatype & ~(0x0fu << 8)) | ((bt & 1u) ? (1u << 8) : 0u);
            break;
        }
        case RADEON_BRUSH_32X1_MONO_FG_BG:
            if (p + 3u > count)
                return 0;
            dev->dp_brush_bkgd_clr = pl[p++];
            dev->dp_brush_frgd_clr = pl[p++];
            dev->brush_data[0]     = pl[p++];
            break;
        case RADEON_BRUSH_32X1_MONO_FG_LA:
            if (p + 2u > count)
                return 0;
            dev->dp_brush_frgd_clr = pl[p++];
            dev->brush_data[0]     = pl[p++];
            break;
        case RADEON_BRUSH_32X32_MONO_FG_BG:
        case RADEON_BRUSH_32X32_MONO_FG_LA: {
            uint32_t need = (bt & 1u) ? 33u : 34u;
            if (p + need > count)
                return 0;
            if (!(bt & 1u))
                dev->dp_brush_bkgd_clr = pl[p++];
            dev->dp_brush_frgd_clr = pl[p++];
            for (int i = 0; i < 32; i++)
                dev->brush_data[i] = pl[p++];
            break;
        }
        case RADEON_BRUSH_8X8_COLOR: {
            int      bpp = r100_dst_bpp(dev);
            uint32_t nb  = (bpp == 3) ? 64u : (uint32_t) ((64 * bpp + 3) / 4);
            if (nb == 0 || p + nb > count)
                return 0;
            if (nb > 64u)
                nb = 64u;
            for (uint32_t i = 0; i < nb; i++)
                dev->brush_data[i] = pl[p++];
            break;
        }
        case 11:
        case 12: {
            int      bpp = r100_dst_bpp(dev);
            uint32_t nb  = (uint32_t) (2 * bpp);
            if (nb == 0 || p + nb > count)
                return 0;
            p += nb;
            break;
        }
        default:
            return 0;
    }

    if (g & RADEON_GMC_LD_BRUSH_Y_X) {
        if (p >= count)
            return 0;
        dev->brush_yx = pl[p++];
    }

    *pp = p;
    return 1;
}

static void
r100_2d_mono_rect(radeon_t *dev, int x, int y, int w, int h,
                  const uint8_t *bits, uint32_t bitpitch)
{
    int bpp = r100_dst_bpp(dev);
    if (bpp == 0 || w <= 0 || h <= 0 || dev->dst_pitch == 0)
        return;

    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t dst_pitch = dev->dst_pitch;
    int      use_bkgd  = (r100_src_dt(dev) == RADEON_SRC_DATATYPE_MONO_FG_BG);
    int      lsb_first = r100_lsb_first(dev);

    for (int row = 0; row < h; row++) {
        int dy = y + row;
        if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0)
            continue;
        for (int col = 0; col < w; col++) {
            int dx = x + col;
            if (dx < dev->sc_left || dx > dev->sc_right || dx < 0)
                continue;
            uint32_t bit = (uint32_t) row * bitpitch + (uint32_t) col;
            int      set = lsb_first
                ? ((bits[bit >> 3] >> (bit & 7u)) & 1)
                : ((bits[bit >> 3] >> (7u - (bit & 7u))) & 1);
            if (!set && !use_bkgd)
                continue;
            uint32_t clr = set ? dev->dp_src_frgd_clr : dev->dp_src_bkgd_clr;
            r100_plot_pixel(dev, dx, dy, clr, bpp, dst_base, dst_pitch);
        }
    }
}

static void
r100_2d_color_rect(radeon_t *dev, int x, int y, int w, int h,
                   const uint8_t *data, uint32_t data_bytes)
{
    r100_2d_sync_3d(dev, 0, 0);
    dev->r3d.perf_hostdata_bytes += data_bytes;
    int bpp = r100_dst_bpp(dev);
    if (bpp == 0 || w <= 0 || h <= 0 || dev->dst_pitch == 0)
        return;

    int      dst_vram  = radeon_mc_is_vram(dev, dev->dst_offset);
    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t dst_pitch = dev->dst_pitch;
    if (dev->r3d.vk && dst_vram) {
        int y0 = (y < dev->sc_top) ? dev->sc_top : y;
        int y1 = (y + h - 1 > dev->sc_bottom) ? dev->sc_bottom : (y + h - 1);
        if (y0 < 0)
            y0 = 0;
        if (y0 <= y1)
            radeon_vk_invalidate_mc(dev,
                                    dev->dst_offset + (uint32_t) y0 * dst_pitch,
                                    dev->dst_offset + (uint32_t) (y1 + 1) * dst_pitch);
    }
    uint32_t row_bytes = (uint32_t) w * (uint32_t) bpp;
    uint8_t  rop       = r100_rop3(dev);
    int      wmsk_on   = !(dev->dp_gui_master_cntl & RADEON_GMC_WR_MSK_DIS);
    int      cmp_on    = !(dev->dp_gui_master_cntl & RADEON_GMC_CLR_CMP_CNTL_DIS) && (dev->clr_cmp_cntl & 0x0707u);
    int      fast_copy = (rop == 0xcc && !cmp_on && (!wmsk_on || dev->dp_write_mask == 0xffffffffu));

    for (int row = 0; row < h; row++) {
        uint32_t src_row_off = (uint32_t) row * row_bytes;
        if (src_row_off >= data_bytes)
            break;
        int dy = y + row;
        if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0)
            continue;

        if (fast_copy) {
            int x0 = (x < dev->sc_left) ? dev->sc_left : x;
            int x1 = (x + w - 1 > dev->sc_right) ? dev->sc_right : (x + w - 1);
            if (x0 < 0)
                x0 = 0;
            if (x0 <= x1) {
                uint32_t col_off = (uint32_t) (x0 - x) * (uint32_t) bpp;
                uint32_t len     = (uint32_t) (x1 - x0 + 1) * (uint32_t) bpp;
                if (src_row_off + col_off + len > data_bytes) {
                    if (src_row_off + col_off >= data_bytes)
                        continue;
                    len = data_bytes - (src_row_off + col_off);
                }
                if (!dst_vram) {
                    uint32_t d_mc = dev->dst_offset + (uint32_t) dy * dst_pitch + (uint32_t) x0 * (uint32_t) bpp;
                    radeon_mc_write_bytes(dev, d_mc, data + src_row_off + col_off, len);
                    continue;
                }
                uint32_t d_off = (dst_base + (uint32_t) dy * dst_pitch + (uint32_t) x0 * (uint32_t) bpp) & dev->vram_mask;
                if (d_off + len <= dev->vram_size) {
                    memcpy(&dev->svga.vram[d_off], data + src_row_off + col_off, len);
                    uint32_t end_pg = (d_off + len - 1u) >> 12;
                    for (uint32_t pg = d_off >> 12; pg <= end_pg; pg++)
                        dev->svga.changedvram[pg] = dev->svga.monitor->mon_changeframecount;
                    radeon_mark_vram_dirty_blocks(dev, d_off, len);
                    continue;
                }
            }
        }

        for (int col = 0; col < w; col++) {
            uint32_t off = src_row_off + (uint32_t) col * (uint32_t) bpp;
            if (off + (uint32_t) bpp > data_bytes)
                return;
            int dx = x + col;
            if (dx < dev->sc_left || dx > dev->sc_right || dx < 0)
                continue;
            uint32_t px = 0;
            for (int k = 0; k < bpp; k++)
                px |= (uint32_t) data[off + (uint32_t) k] << (k * 8);
            r100_plot_pixel(dev, dx, dy, px, bpp, dst_base, dst_pitch);
        }
    }
}

static void
r100_2d_clut_rect(radeon_t *dev, int x, int y, int w, int h,
                  const uint8_t *indices, uint32_t data_bytes)
{
    r100_2d_sync_3d(dev, 0, 0);
    int bpp = r100_dst_bpp(dev);
    if (bpp == 0 || w <= 0 || h <= 0 || dev->dst_pitch == 0)
        return;

    int      dst_vram  = radeon_mc_is_vram(dev, dev->dst_offset);
    uint32_t dst_base  = radeon_mc_to_vram(dev, dev->dst_offset);
    uint32_t dst_pitch = dev->dst_pitch;
    uint32_t dst_dt    = dev->dp_datatype & 0x0fu;

    if (dev->r3d.vk && dst_vram) {
        int y0 = (y < dev->sc_top) ? dev->sc_top : y;
        int y1 = (y + h - 1 > dev->sc_bottom) ? dev->sc_bottom : (y + h - 1);
        if (y0 < 0)
            y0 = 0;
        if (y0 <= y1)
            radeon_vk_invalidate_mc(dev,
                                    dev->dst_offset + (uint32_t) y0 * dst_pitch,
                                    dev->dst_offset + (uint32_t) (y1 + 1) * dst_pitch);
    }

    for (int row = 0; row < h; row++) {
        uint32_t row_off = (uint32_t) row * (uint32_t) w;
        if (row_off >= data_bytes)
            break;
        int dy = y + row;
        if (dy < dev->sc_top || dy > dev->sc_bottom || dy < 0)
            continue;
        for (int col = 0; col < w; col++) {
            uint32_t off = row_off + (uint32_t) col;
            if (off >= data_bytes)
                return;
            int dx = x + col;
            if (dx < dev->sc_left || dx > dev->sc_right || dx < 0)
                continue;
            uint8_t  idx = indices[off];
            uint32_t raw = dev->scl_palette[idx];
            uint32_t rgb = raw & 0x00ffffffu;
            uint32_t px  = rgb;
            if (dst_dt == RADEON_DST_8BPP_CI) {
                px = idx;
            } else if (dst_dt == RADEON_DST_15BPP) {
                px = (raw & 0x80000000u)
                    ? (rgb & 0x7fffu)
                    : ((((rgb >> 19) & 0x1fu) << 10) | (((rgb >> 11) & 0x1fu) << 5) | ((rgb >> 3) & 0x1fu));
            } else if (dst_dt == RADEON_DST_16BPP) {
                px = (raw & 0x80000000u)
                    ? (rgb & 0xffffu)
                    : ((((rgb >> 19) & 0x1fu) << 11) | (((rgb >> 10) & 0x3fu) << 5) | ((rgb >> 3) & 0x1fu));
            }
            r100_plot_pixel(dev, dx, dy, px, bpp, dst_base, dst_pitch);
        }
    }
    dev->r3d.tex_gen++;
}

static void
r100_2d_do_rect(radeon_t *dev, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    dev->dp_cntl   |= RADEON_DST_X_LEFT_TO_RIGHT | RADEON_DST_Y_TOP_TO_BOTTOM;
    dev->dst_x      = x;
    dev->dst_y      = y;
    dev->dst_width  = w;
    dev->dst_height = h;
    r100_2d_blt(dev, 0);
}

static void
r100_2d_do_blit(radeon_t *dev, int sx, int sy, int dx, int dy, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    int xdir = 1;
    int ydir = 1;
    /* Handle overlapping same-surface copies safely. */
    if (dev->src_offset == dev->dst_offset && dev->src_pitch == dev->dst_pitch) {
        if (dy > sy && dy < sy + h)
            ydir = -1;
        if (dy == sy && dx > sx && dx < sx + w)
            xdir = -1;
    }
    dev->dp_cntl = (dev->dp_cntl & ~3u)
        | (xdir > 0 ? RADEON_DST_X_LEFT_TO_RIGHT : 0u)
        | (ydir > 0 ? RADEON_DST_Y_TOP_TO_BOTTOM : 0u);
    dev->src_x      = (xdir > 0) ? sx : (sx + w - 1);
    dev->src_y      = (ydir > 0) ? sy : (sy + h - 1);
    dev->dst_x      = (xdir > 0) ? dx : (dx + w - 1);
    dev->dst_y      = (ydir > 0) ? dy : (dy + h - 1);
    dev->dst_width  = w;
    dev->dst_height = h;
    r100_2d_blt(dev, 0);
}

int
radeon_2d_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count)
{
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    if (count == 0)
        return 1;

    switch (op) {
        case RADEON_PKT3_PAINT_NC: {
            for (uint32_t p = 0; p + 1u < count; p += 2u) {
                int x = (int16_t) (pl[p] & 0xffffu);
                int y = (int16_t) (pl[p] >> 16);
                int w = (int16_t) (pl[p + 1u] & 0xffffu) - x;
                int h = (int16_t) (pl[p + 1u] >> 16) - y;
                r100_2d_do_rect(dev, x, y, w, h);
            }
            return 1;
        }

        case RADEON_PKT3_NEXT_CHAR: {
            if (count < 2u)
                return 0;
            int      x     = r100_sx14(pl[0]);
            int      y     = r100_sx14(pl[0] >> 16);
            int      w     = (int) (pl[1] & 0x3fffu);
            int      h     = (int) ((pl[1] >> 16) & 0x3fffu);
            uint32_t nd    = count - 2u;
            int      srcdt = r100_src_dt(dev);
            if (w <= 0 || h <= 0)
                return 1;
            if (srcdt == RADEON_SRC_DATATYPE_COLOR) {
                r100_2d_color_rect(dev, x, y, w, h,
                                   (const uint8_t *) &pl[2], nd * 4u);
            } else if ((uint64_t) nd * 32u >= (uint64_t) w * (uint64_t) h) {
                r100_2d_mono_rect(dev, x, y, w, h,
                                  (const uint8_t *) &pl[2], (uint32_t) w);
            }
            return 1;
        }

        case RADEON_PKT3_BITBLT_NC: {
            for (uint32_t p = 0; p + 2u < count; p += 3u) {
                int sx = r100_sx14(pl[p] >> 16);
                int sy = r100_sx14(pl[p]);
                int dx = r100_sx14(pl[p + 1u] >> 16);
                int dy = r100_sx14(pl[p + 1u]);
                int w  = (int) ((pl[p + 2u] >> 16) & 0x3fffu);
                int h  = (int) (pl[p + 2u] & 0x3fffu);
                r100_2d_do_blit(dev, sx, sy, dx, dy, w, h);
            }
            return 1;
        }

        case RADEON_PKT3_PLY_NEXTSCAN: {
            for (uint32_t p = 0; p + 1u < count; p += 2u) {
                int y  = r100_sx14(pl[p]);
                int h  = (int) ((pl[p] >> 16) & 0x3fffu);
                int xl = r100_sx14(pl[p + 1u]);
                int xr = r100_sx14(pl[p + 1u] >> 16);
                r100_2d_do_rect(dev, xl, y, xr - xl, h);
            }
            return 1;
        }

        case RADEON_PKT3_CNTL_PAINT:
        case RADEON_PKT3_CNTL_PAINT_MULTI:
        case RADEON_PKT3_CNTL_POLYLINE:
        case RADEON_PKT3_CNTL_POLYSCANLINES: {
            uint32_t g = pl[0];
            uint32_t p = 1;
            r100_apply_gmc(dev, g);
            if (g & RADEON_GMC_DST_PITCH_OFFSET_CNTL) {
                if (p >= count)
                    return 0;
                r100_2d_set_pitch_offset(dev, 1, pl[p++]);
            }
            if (g & RADEON_GMC_DST_CLIPPING) {
                if (p + 2u > count)
                    return 0;
                dev->sc_left   = r100_sx14(pl[p]);
                dev->sc_top    = r100_sx14(pl[p] >> 16);
                p++;
                dev->sc_right  = r100_sx14(pl[p]);
                dev->sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }
            if (!r100_2d_parse_brush(dev, g, pl, count, &p))
                return 0;

            if (op == RADEON_PKT3_CNTL_POLYLINE) {
                for (; p + 1u < count; p++) {
                    dev->dst_line_start = pl[p];
                    dev->dst_line_end   = pl[p + 1u];
                    r100_2d_line(dev);
                }
                return 1;
            }
            if (op == RADEON_PKT3_CNTL_POLYSCANLINES) {
                if (p >= count)
                    return 1;
                uint32_t nent = pl[p++];
                for (uint32_t e = 0; e < nent && p + 1u < count; e++) {
                    uint32_t nspan = pl[p++];
                    int      yy    = r100_sx14(pl[p]);
                    int      hh    = (int) ((pl[p] >> 16) & 0x3fffu);
                    p++;
                    for (uint32_t s = 0; s < nspan && p < count; s++, p++) {
                        int xl = r100_sx14(pl[p]);
                        int xr = r100_sx14(pl[p] >> 16);
                        r100_2d_do_rect(dev, xl, yy, xr - xl, hh);
                    }
                }
                return 1;
            }
            for (; p + 1u < count; p += 2u) {
                int x, y, w, h;
                if (op == RADEON_PKT3_CNTL_PAINT) {
                    x = (int16_t) (pl[p] & 0xffffu);
                    y = (int16_t) (pl[p] >> 16);
                    w = (int16_t) (pl[p + 1u] & 0xffffu) - x;
                    h = (int16_t) (pl[p + 1u] >> 16) - y;
                } else {
                    x = r100_sx14(pl[p] >> 16);
                    y = r100_sx14(pl[p]);
                    w = (int) ((pl[p + 1u] >> 16) & 0x3fffu);
                    h = (int) (pl[p + 1u] & 0x3fffu);
                }
                r100_2d_do_rect(dev, x, y, w, h);
            }
            return 1;
        }

        case RADEON_PKT3_CNTL_BITBLT:
        case RADEON_PKT3_CNTL_BITBLT_MULTI:
        case RADEON_PKT3_CNTL_TRANS_BITBLT: {
            uint32_t g = pl[0];
            uint32_t p = 1;
            r100_apply_gmc(dev, g);
            if (g & RADEON_GMC_SRC_PITCH_OFFSET_CNTL) {
                if (p >= count)
                    return 0;
                r100_2d_set_pitch_offset(dev, 0, pl[p++]);
            }
            if (g & RADEON_GMC_DST_PITCH_OFFSET_CNTL) {
                if (p >= count)
                    return 0;
                r100_2d_set_pitch_offset(dev, 1, pl[p++]);
            }
            if (g & RADEON_GMC_SRC_CLIPPING) {
                if (p >= count)
                    return 0;
                dev->src_sc_right  = r100_sx14(pl[p]);
                dev->src_sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }
            if (g & RADEON_GMC_DST_CLIPPING) {
                if (p + 2u > count)
                    return 0;
                dev->sc_left   = r100_sx14(pl[p]);
                dev->sc_top    = r100_sx14(pl[p] >> 16);
                p++;
                dev->sc_right  = r100_sx14(pl[p]);
                dev->sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }
            if (!r100_2d_parse_brush(dev, g, pl, count, &p))
                return 0;

            if (op == RADEON_PKT3_CNTL_TRANS_BITBLT) {
                if (p + 6u > count)
                    return 0;
                dev->clr_cmp_cntl    = pl[p++];
                dev->clr_cmp_clr_src = pl[p++];
                dev->clr_cmp_clr_dst = pl[p++];
                /* Enable color compare even if GMC had CLR_CMP_CNTL_DIS set. */
                dev->dp_gui_master_cntl &= ~RADEON_GMC_CLR_CMP_CNTL_DIS;
                int sx = r100_sx14(pl[p] >> 16);
                int sy = r100_sx14(pl[p]);
                p++;
                int dx = r100_sx14(pl[p] >> 16);
                int dy = r100_sx14(pl[p]);
                p++;
                int w = (int) ((pl[p] >> 16) & 0x3fffu);
                int h = (int) (pl[p] & 0x3fffu);
                r100_2d_do_blit(dev, sx, sy, dx, dy, w, h);
                return 1;
            }

            for (; p + 2u < count; p += 3u) {
                int sx = r100_sx14(pl[p] >> 16);
                int sy = r100_sx14(pl[p]);
                int dx = r100_sx14(pl[p + 1u] >> 16);
                int dy = r100_sx14(pl[p + 1u]);
                int w  = (int) ((pl[p + 2u] >> 16) & 0x3fffu);
                int h  = (int) (pl[p + 2u] & 0x3fffu);
                r100_2d_do_blit(dev, sx, sy, dx, dy, w, h);
            }
            return 1;
        }

        case RADEON_PKT3_CNTL_SMALLTEXT: {
            uint32_t g = pl[0];
            uint32_t p = 1;
            r100_apply_gmc(dev, g);
            if (g & RADEON_GMC_DST_PITCH_OFFSET_CNTL) {
                if (p >= count)
                    return 0;
                r100_2d_set_pitch_offset(dev, 1, pl[p++]);
            }
            if (g & RADEON_GMC_DST_CLIPPING) {
                if (p + 2u > count)
                    return 0;
                dev->sc_left   = r100_sx14(pl[p]);
                dev->sc_top    = r100_sx14(pl[p] >> 16);
                p++;
                dev->sc_right  = r100_sx14(pl[p]);
                dev->sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }
            if (p + 2u > count)
                return 0;
            dev->dp_src_frgd_clr = pl[p++];
            int x                = r100_sx14(pl[p]);
            int y                = r100_sx14(pl[p] >> 16);
            p++;
            while (p < count) {
                uint32_t geom   = pl[p++];
                int      adv    = (int8_t) (geom & 0xffu);
                int      ascent = (int8_t) ((geom >> 8) & 0xffu);
                int      w      = (int) ((geom >> 16) & 0xffu);
                int      h      = (int) ((geom >> 24) & 0xffu);
                uint32_t nd     = ((uint32_t) w * (uint32_t) h + 31u) / 32u;

                /* R100 CP microcode emits a second pre-decoded geometry dword:
                   dw1 = (h << 24) | (w << 16) | (abs(adv) << 8) | ascent. */
                if (p < count) {
                    uint8_t  adv_abs = (adv < 0) ? (uint8_t) (-adv) : (uint8_t) adv;
                    uint32_t exp_dw1 = (geom & 0xffff0000u)
                        | ((uint32_t) adv_abs << 8)
                        | ((geom >> 8) & 0xffu);
                    if (pl[p] == exp_dw1)
                        p++;
                }

                x += adv;
                if (w == 0 || h == 0)
                    continue;
                if (count - p < nd)
                    break;
                r100_2d_mono_rect(dev, x, y - ascent, w, h,
                                  (const uint8_t *) &pl[p], (uint32_t) w);
                p += nd;
            }
            return 1;
        }

        case RADEON_PKT3_CNTL_HOSTDATA_BLT: {
            uint32_t g = pl[0];
            uint32_t p = 1;
            r100_apply_gmc(dev, g);
            if (g & RADEON_GMC_DST_PITCH_OFFSET_CNTL) {
                if (p >= count)
                    return 0;
                r100_2d_set_pitch_offset(dev, 1, pl[p++]);
            }
            if (g & RADEON_GMC_SRC_CLIPPING) {
                if (p >= count)
                    return 0;
                dev->src_sc_right  = r100_sx14(pl[p]);
                dev->src_sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }
            if (g & RADEON_GMC_DST_CLIPPING) {
                if (p + 2u > count)
                    return 0;
                dev->sc_left   = r100_sx14(pl[p]);
                dev->sc_top    = r100_sx14(pl[p] >> 16);
                p++;
                dev->sc_right  = r100_sx14(pl[p]);
                dev->sc_bottom = r100_sx14(pl[p] >> 16);
                p++;
            }

            uint32_t src_src = (g >> RADEON_GMC_SRC_SOURCE_SHIFT) & 7u;
            uint32_t src_dt  = (g >> RADEON_GMC_SRC_DT_SHIFT) & 3u;
            if (src_src == RADEON_SRC_SOURCE_HOST_DATA && src_dt == RADEON_SRC_DATATYPE_MONO_FG_LA) {
                if (p + 2u > count)
                    return 0;
                dev->dp_src_frgd_clr = pl[p++];
                p++; /* unused bg */
                while (p + 3u <= count) {
                    int      x  = r100_sx14(pl[p]);
                    int      y  = r100_sx14(pl[p] >> 16);
                    int      w  = (int) (pl[p + 1u] & 0x3fffu);
                    int      h  = (int) ((pl[p + 1u] >> 16) & 0x3fffu);
                    uint32_t nd = pl[p + 2u];
                    p += 3u;
                    if (w <= 0 || h <= 0 || count - p < nd)
                        return 0;
                    r100_2d_mono_rect(dev, x, y, w, h,
                                      (const uint8_t *) &pl[p], (uint32_t) w);
                    p += nd;
                }
                return 1;
            }

            if (!r100_2d_parse_brush(dev, g, pl, count, &p))
                return 0;
            if (p + 5u > count)
                return 0;
            dev->dp_src_frgd_clr = pl[p++];
            dev->dp_src_bkgd_clr = pl[p++];
            int      x           = r100_sx14(pl[p]);
            int      y           = r100_sx14(pl[p] >> 16);
            p++;
            int      w           = (int) (pl[p] & 0x3fffu);
            int      h           = (int) ((pl[p] >> 16) & 0x3fffu);
            p++;
            uint32_t nd          = pl[p++];
            if (w <= 0 || h <= 0)
                return 1;
            if (src_dt == RADEON_SRC_DATATYPE_COLOR) {
                r100_2d_color_rect(dev, x, y, w, h,
                                   (const uint8_t *) &pl[p], (count - p) * 4u);
                dev->r3d.tex_gen++;
            } else if ((g & 0x08000000u) && src_dt == RADEON_SRC_DATATYPE_MONO_FG_LA
                       && src_src == RADEON_SRC_SOURCE_HOST_DATA_ALIGN) {
                /* 8-bit palettized host-data upload expanded through the 2D CLUT
                   loaded by PKT3_LOAD_PALETTE (0x2c). */
                r100_2d_clut_rect(dev, x, y, w, h,
                                  (const uint8_t *) &pl[p], (count - p) * 4u);
            } else {
                uint32_t bitpitch = ((uint32_t) w + 7u) & ~7u;
                uint32_t avail_dw = count - p;
                if (nd > avail_dw)
                    nd = avail_dw;
                if ((uint64_t) nd * 4u >= (uint64_t) (bitpitch / 8u) * (uint64_t) h)
                    r100_2d_mono_rect(dev, x, y, w, h, (const uint8_t *) &pl[p], bitpitch);
            }
            return 1;
        }

        default:
            return 0;
    }
}
