/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- internal device state and interfaces.
 */
#ifndef VIDEO_ATI_RADEON_H
#define VIDEO_ATI_RADEON_H

#include <stdint.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/vid_svga.h>
#include <86box/vid_ati_radeon_regs.h>

#define RADEON_PM4_MAX_PAYLOAD 16384u

typedef struct radeon_pm4_stream_t {
    int      state; /* 0 = idle (expect header), 1 = pkt0, 2 = pkt1, 3 = pkt3 */
    uint32_t reg;
    uint32_t reg1;
    int      one_reg;
    uint32_t opcode;
    uint32_t remain;
    uint32_t count;
    uint32_t idx;
    uint32_t *buf; /* dynamically allocated payload buffer */
} radeon_pm4_stream_t;

typedef struct radeon_2d_host_t {
    int      active;
    int      cur_x;
    int      cur_y;
    int      start_x;
    int      start_y;
    int      width;
    int      height;
    int      xdir;
    int      ydir;
    int      bpp;
    int      src_dt;
    int      lsb_first;
    uint32_t pending_bytes;
    uint8_t  byte_buf[4];
    int      byte_cnt;
} radeon_2d_host_t;

typedef struct radeon_t {
    svga_t svga;
    rom_t  bios_rom;

    mem_mapping_t lfb_mapping;
    mem_mapping_t mmio_mapping;

    uint8_t  pci_slot;
    uint8_t  pci_regs[256];
    uint16_t pci_device_id;
    uint16_t pci_subsys_vendor;
    uint16_t pci_subsys_id;
    int      is_agp;
    int      vga_disabled;
    int      has_bios_rom;

    uint32_t lfb_base;
    uint32_t io_base;
    uint32_t mmio_base;
    uint32_t io_mapped_base;
    int      io_mapped;

    uint32_t vram_size;
    uint32_t vram_mask;
    double   ref_freq_hz;

    /* Host / Bus / Config */
    uint32_t mm_index;
    uint32_t bios_scratch[8];
    uint32_t bus_cntl;
    uint32_t bus_cntl1;
    uint32_t config_cntl;
    uint32_t config_bonds;
    uint32_t config_memsize;
    uint32_t host_path_cntl;
    uint32_t rbbm_soft_reset;
    uint32_t rbbm_cntl;
    uint32_t test_debug_cntl;
    uint32_t test_debug_mux;
    uint32_t se_cntl_status;

    /* Interrupts */
    uint32_t gen_int_cntl;
    uint32_t gen_int_status;
    uint8_t  irq_state;

    /* Memory Controller & PCI GART (AIC) */
    uint32_t mem_cntl;
    uint32_t mem_timing_cntl;
    uint32_t mc_fb_location;
    uint32_t mc_agp_location;
    uint32_t mem_init_lat_timer;
    uint32_t mem_sdram_mode_reg;
    uint32_t mem_refresh_cntl;
    uint32_t agp_base;
    uint32_t agp_cntl;
    uint32_t aic_cntl;
    uint32_t aic_pt_base;
    uint32_t aic_lo_addr;
    uint32_t aic_hi_addr;
    uint32_t aic_tlb_addr;
    uint32_t aic_tlb_data;

    /* Surface aperture translation */
    uint32_t surface_cntl;
    uint32_t surf_lower[RADEON_NUM_SURFACES];
    uint32_t surf_upper[RADEON_NUM_SURFACES];
    uint32_t surf_info[RADEON_NUM_SURFACES];

    /* VGA aperture split-bank selects */
    uint32_t mem_vga_wp_sel;
    uint32_t mem_vga_rp_sel;
    uint32_t bank_r[2];
    uint32_t bank_w[2];

    /* GPIO / DDC / I2C */
    uint32_t gpio_vga_ddc;
    uint32_t gpio_dvi_ddc;
    uint32_t gpio_monid;
    uint32_t gpio_crt2_ddc;
    void    *i2c;
    void    *ddc;
    uint32_t i2c_cntl_0;
    uint32_t i2c_cntl_1;

    /* PLL register file */
    uint32_t clock_cntl_index;
    uint32_t pll_regs[RADEON_PLL_COUNT];
    uint32_t ppll_work[5]; /* PPLL_REF_DIV, PPLL_DIV_0..3 */
    uint8_t  pll_test_count_base;
    uint64_t pll_test_zero_tsc;
    double   pll_test_acc;

    /* CRTC / DAC / Palette / Cursor */
    uint32_t crtc_gen_cntl;
    uint32_t crtc_ext_cntl;
    uint32_t dac_cntl;
    uint32_t dac_cntl2;
    uint32_t dac_ext_cntl;
    uint8_t  dac_mask_prog;
    uint32_t crtc_status;
    uint32_t crtc_h_total_disp;
    uint32_t crtc_h_sync_strt_wid;
    uint32_t crtc_v_total_disp;
    uint32_t crtc_v_disp_active;
    uint32_t crtc_v_sync_strt_wid;
    uint32_t crtc_vline_crnt_vline;
    uint32_t crtc_crnt_frame;
    uint32_t crtc_gui_trig_vline;
    uint32_t crtc_offset;
    uint32_t crtc_offset_latched;
    uint32_t crtc_offset_cntl;
    uint32_t crtc_pitch;
    uint32_t display_base_addr;
    uint32_t ovr_clr;
    uint32_t ovr_wid_left_right;
    uint32_t ovr_wid_top_bottom;
    uint32_t fp_gen_cntl;
    uint32_t fp_horz_stretch;
    uint32_t fp_vert_stretch;
    uint32_t lvds_gen_cntl;
    uint32_t grph_buffer_cntl;
    uint32_t tmds_transmitter_cntl;
    uint32_t disp_misc_cntl;
    uint32_t disp_pwr_man;
    uint32_t disp_output_cntl;

    uint32_t palette_index;
    uint32_t cur_offset;
    uint32_t cur_horz_vert_posn;
    uint32_t cur_horz_vert_off;
    uint32_t cur_clr0;
    uint32_t cur_clr1;

    pc_timer_t vline_timer;

    /* Command Processor & Scratch */
    uint32_t cp_rb_base;
    uint32_t cp_rb_cntl;
    uint32_t cp_rb_rptr_addr;
    uint32_t cp_rb_rptr;
    uint32_t cp_rb_wptr;
    uint32_t cp_rb_wptr_delay;
    uint32_t cp_ib_base;
    uint32_t cp_ib_bufsz;
    uint32_t cp_csq_cntl;
    uint32_t cp_csq_mode;
    uint32_t cp_csq_addr;
    uint32_t cp_me_cntl;
    uint32_t cp_me_ram_addr;
    uint32_t cp_me_ram_raddr;
    uint32_t scratch_umsk;
    uint32_t scratch_addr;
    uint32_t scratch_reg[8];
    int      cp_ib_depth;
    radeon_pm4_stream_t cp_ring_stream;
    radeon_pm4_stream_t cp_pri_stream;
    radeon_pm4_stream_t cp_ind_stream;

    /* 2D GUI engine state */
    uint32_t default_offset; /* MC byte offset */
    uint32_t default_pitch;  /* bytes */
    uint32_t default_tile;
    uint32_t dst_offset;     /* MC byte offset */
    uint32_t dst_pitch;      /* bytes */
    uint32_t dst_tile;
    uint32_t src_offset;     /* MC byte offset */
    uint32_t src_pitch;      /* bytes */
    uint32_t src_tile;

    int32_t  src_x;
    int32_t  src_y;
    int32_t  dst_x;
    int32_t  dst_y;
    int32_t  dst_width;
    int32_t  dst_height;

    uint32_t dp_gui_master_cntl;
    uint32_t dp_cntl;
    uint32_t dp_datatype;
    uint32_t dp_mix;
    uint32_t dp_write_mask;
    uint32_t dp_brush_bkgd_clr;
    uint32_t dp_brush_frgd_clr;
    uint32_t dp_src_bkgd_clr;
    uint32_t dp_src_frgd_clr;
    uint32_t brush_scale;
    uint32_t brush_yx;
    uint32_t brush_data[64];

    int32_t  default_sc_right;
    int32_t  default_sc_bottom;
    int32_t  sc_left;
    int32_t  sc_top;
    int32_t  sc_right;
    int32_t  sc_bottom;
    int32_t  src_sc_right;
    int32_t  src_sc_bottom;

    uint32_t clr_cmp_cntl;
    uint32_t clr_cmp_clr_src;
    uint32_t clr_cmp_clr_dst;
    uint32_t clr_cmp_mask;

    uint32_t dst_line_start;
    uint32_t dst_line_end;
    uint32_t dst_line_patcount;
    int32_t  dst_bres_err;
    int32_t  dst_bres_inc;
    int32_t  dst_bres_dec;
    uint32_t dst_bres_lnth;

    uint32_t rb2d_dstcache_mode;
    uint32_t rb3d_zcache_mode;
    uint32_t rb3d_dstcache_mode;
    uint32_t isync_cntl;
    uint32_t scl_palette[256];

    radeon_2d_host_t host2d;
} radeon_t;

extern int radeon_do_log;
void       radeon_log(const char *fmt, ...);

/* Memory Controller address resolution */
static inline uint32_t
radeon_mc_fb_start(const radeon_t *dev)
{
    return (dev->mc_fb_location & 0xffffu) << 16;
}

static inline uint32_t
radeon_mc_fb_end(const radeon_t *dev)
{
    return ((dev->mc_fb_location >> 16) << 16) | 0xffffu;
}

static inline int
radeon_mc_is_vram(const radeon_t *dev, uint32_t mc_addr)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    return (mc_addr >= fb_start && mc_addr <= fb_end);
}

static inline uint32_t
radeon_mc_to_vram(const radeon_t *dev, uint32_t mc_addr)
{
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    if (mc_addr >= fb_start && mc_addr <= fb_end)
        return (mc_addr - fb_start) & dev->vram_mask;
    return mc_addr & dev->vram_mask;
}

/* Interrupt helper */
void radeon_gen_int_update(radeon_t *dev);
void radeon_gen_int_raise(radeon_t *dev, uint32_t bit);

/* VGA module (vid_ati_radeon_vga.c) */
void    radeon_vga_decode_update(radeon_t *dev);
void    radeon_updatemapping(radeon_t *dev);
uint8_t radeon_vga_in(uint16_t addr, void *priv);
void    radeon_vga_out(uint16_t addr, uint8_t val, void *priv);

/* Display / PLL / CRTC / DAC / Cursor module (vid_ati_radeon_display.c) */
void     radeon_display_reset(radeon_t *dev);
void     radeon_update_banking(radeon_t *dev);
void     radeon_dac_mask_apply(radeon_t *dev);
void     radeon_recalctimings(svga_t *svga);
void     radeon_hwcursor_draw(svga_t *svga, int displine);
uint32_t radeon_conv_16to32(svga_t *svga, uint16_t color, uint8_t bpp);
void     radeon_vsync_callback(svga_t *svga);
void     radeon_vblank_start(svga_t *svga);
void     radeon_vline_timer(void *priv);
uint32_t radeon_display_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_display_write(radeon_t *dev, uint32_t addr, uint32_t val);

/* Core MMIO entry points (shared with CP Packet0) */
uint32_t radeon_reg_readl(radeon_t *dev, uint32_t addr);
void     radeon_reg_writel(radeon_t *dev, uint32_t addr, uint32_t val);

/* Command Processor & PCI GART module (vid_ati_radeon_cp.c) */
void     radeon_cp_init(radeon_t *dev);
void     radeon_cp_close(radeon_t *dev);
void     radeon_cp_reset(radeon_t *dev);
void     radeon_cp_soft_reset(radeon_t *dev);
uint32_t radeon_mc_readl(radeon_t *dev, uint32_t mc_addr);
void     radeon_mc_writel(radeon_t *dev, uint32_t mc_addr, uint32_t val);
void     radeon_mc_read_bytes(radeon_t *dev, uint32_t mc_addr, uint8_t *dst, uint32_t len);
void     radeon_mc_write_bytes(radeon_t *dev, uint32_t mc_addr, const uint8_t *src, uint32_t len);
void     radeon_scratch_write(radeon_t *dev, int idx, uint32_t val);
uint32_t radeon_cp_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_cp_write(radeon_t *dev, uint32_t addr, uint32_t val);

/* 2D GUI engine module (vid_ati_radeon_2d.c) */
void     radeon_2d_reset(radeon_t *dev);
uint32_t radeon_2d_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_2d_write(radeon_t *dev, uint32_t addr, uint32_t val);
int      radeon_2d_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count);

#endif /* VIDEO_ATI_RADEON_H */
