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

typedef struct radeon_direct_fb_t {
    int             valid;
    const uint32_t *ptr;
    uint32_t        mc;
    uint32_t        vram;
    uint32_t        w;
    uint32_t        h;
    uint32_t        stride;
    uint32_t        size;
} radeon_direct_fb_t;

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
    int      is_r200;
    int      vga_disabled;
    int      has_bios_rom;

    uint32_t lfb_base;
    uint32_t lfb_size;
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
    int      crtc_pflip_pending;
    int      crtc_flip_fullchange;
    uint32_t crtc_flips_this_vsync;
    uint32_t perf_pflips;
    int      cp_wait_pflip;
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

    /* Async background scanout LUT/copy worker (offloads direct_fb -> target_buffer) */
    void           *scan_thread;
    void           *scan_wake;
    void           *scan_done;
    int             scan_stop;
    int             scan_busy;
    int             scan_frame_active;
    int             scan_hwcursor_deferred;
    int             scan_dfb_slot;
    const uint32_t *scan_src;
    uint32_t        scan_src_w;
    bitmap_t       *scan_target;
    int             scan_x_add;
    int             scan_y_add;
    int             scan_lines;
    int             scan_n;
    int             scan_count;
    int             scan_lut_map;
    uint32_t        scan_lut_r[256];
    uint32_t        scan_lut_g[256];
    uint32_t        scan_lut_b[256];
    uint32_t        scan_cached_pal[256];
    const uint32_t *scan_cached_pal_ptr;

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
    int      cp_in_ring;
    uint32_t cp_paused_ib_addr;
    uint32_t cp_paused_ib_rem;
    radeon_pm4_stream_t cp_ring_stream;
    radeon_pm4_stream_t cp_pri_stream;
    radeon_pm4_stream_t cp_ind_stream;
    radeon_pm4_stream_t cp_ib_stream;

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

    /* 3D / TCL Engine State (Phase 3/4) */
    struct {
        /* Pixel Pipeline */
        uint32_t pp_cntl;
        uint32_t pp_misc;
        uint32_t pp_fog_color;
        uint32_t re_solid_color;
        uint32_t pp_lum_matrix;
        uint32_t pp_rot_matrix[2];
        uint32_t pp_chroma_key[3];
        uint32_t pp_chroma_mask[3];

        /* 3 Texture Units */
        struct {
            uint32_t filter;
            uint32_t format;
            uint32_t offset;
            uint32_t cblend;
            uint32_t ablend;
            uint32_t tfactor;
            uint32_t tex_size;
            uint32_t tex_pitch;
            uint32_t border_color;
            uint32_t cubic_faces;
            uint32_t cubic_offset[5];
        } tex[3];

        /* Render Backend (Color / Depth / Stencil / Blend) */
        uint32_t rb3d_cntl;
        uint32_t rb3d_blendcntl;
        uint32_t rb3d_coloroffset;
        uint32_t rb3d_colorpitch;
        uint32_t rb3d_depthoffset;
        uint32_t rb3d_depthpitch;
        uint32_t rb3d_zstencilcntl;
        uint32_t rb3d_depthxy_offset;
        uint32_t rb3d_clrcmp_cntl;
        uint32_t rb3d_stencilrefmask;
        uint32_t rb3d_ropcntl;
        uint32_t rb3d_planemask;

        /* Raster / Setup Engine */
        uint32_t re_width_height;
        uint32_t re_top_left;
        uint32_t re_misc;
        uint32_t re_pointsize;
        uint32_t re_line_pattern;
        uint32_t re_line_state;
        uint32_t re_scissor_tl;
        uint32_t re_scissor_br;

        uint32_t se_cntl;
        uint32_t se_coord_fmt;
        uint32_t se_vport_xscale;
        uint32_t se_vport_xoffset;
        uint32_t se_vport_yscale;
        uint32_t se_vport_yoffset;
        uint32_t se_vport_zscale;
        uint32_t se_vport_zoffset;
        uint32_t se_zbias_factor;
        uint32_t se_zbias_constant;
        uint32_t se_line_width;
        uint32_t se_vtx_fmt;
        uint32_t se_vf_cntl;

        /* Hardware TCL */
        uint32_t tcl_vec_indx;
        uint32_t tcl_vec_comp;
        uint32_t tcl_scl_indx;
        float    tcl_vec[RADEON_VS_VEC_COUNT][4];
        float    tcl_scl[RADEON_SS_SCL_COUNT];
        float    tcl_mat_emissive[4];
        float    tcl_mat_ambient[4];
        float    tcl_mat_diffuse[4];
        float    tcl_mat_specular[4];
        float    tcl_shininess;
        uint32_t tcl_output_vtx_fmt;
        uint32_t tcl_output_vtx_sel;
        uint32_t tcl_matrix_select[2];
        uint32_t tcl_ucp_vert_blend_ctl;
        uint32_t tcl_texture_proc_ctl;
        uint32_t tcl_light_model_ctl;
        uint32_t tcl_per_light_ctl[4];

        /* Vertex Array / Index Buffer state (LOAD_VBPNTR / INDX_BUFFER) */
        uint32_t num_vb_arrays;
        struct {
            uint32_t addr;   /* MC byte address */
            uint32_t asize;  /* components per vertex (dwords) */
            uint32_t stride; /* stride between vertices (dwords) */
        } vb_arrays[16];
        uint32_t indx_buf_addr;
        uint32_t indx_buf_size;
        uint32_t indx_buf_skip;
        int      pending_indx_draw;
        uint32_t pending_indx_op;
        uint32_t pending_indx_vtx_fmt;
        uint32_t pending_indx_vf_cntl;

        /* Reusable scratch buffers for vertex/index unpacking */
        void     *scratch_verts;
        uint32_t  scratch_verts_cap;
        uint16_t *scratch_inds;
        uint32_t  scratch_inds_cap;
        uint32_t *scratch_ib_dw;
        uint32_t  scratch_ib_cap;

        /* Render-target coherency tracking */
        uint32_t rt_dirty_from_vram;
        uint32_t zb_dirty_from_vram;
        uint32_t tex_gen;
        uint32_t lfb_last_dirty_block; /* Coalesced 64KB VRAM block already bumped since last CP/3D/2D consumer */
        uint32_t ubo_gen;
        uint64_t draw_count;
        uint32_t prev_col_off;
        uint32_t col_vram_start;
        uint32_t col_vram_end;
        uint32_t zb_vram_start;
        uint32_t zb_vram_end;

        /* Hardware fast-clear tracking (2D PAINT -> Vulkan GPU clear) */
        int      rt_fast_clear;
        uint32_t rt_fast_clear_off;
        uint32_t rt_fast_clear_pitch;
        uint32_t fc_vram_start;
        uint32_t fc_vram_size;
        int      rt_fast_clear_bpp;
        int      rt_fast_clear_w;
        int      rt_fast_clear_h;
        uint32_t rt_fast_clear_val;
        int      zb_fast_clear; /* 0 = none, 1 = 2D PAINT val, 2 = 3D_CLEAR_ZMASK (1.0f), 3 = IM/quad float Z+stencil */
        uint32_t zb_fast_clear_off;
        uint32_t zb_fast_clear_val;

        /* Per-second perf telemetry accumulator (RADEON_LOG=1) -- ephemeral, NOT snapshot-serialized */
        uint32_t perf_hostdata_bytes;
        uint32_t perf_mmio_reads;
        uint32_t perf_top_rd_reg;
        uint64_t perf_unpack_us;
        uint64_t perf_cp_us;
        uint32_t       pvs_code_gen;
        float          zb_fast_clear_z;
        uint32_t       zb_fast_clear_stencil;
        uint32_t       cp_drain_gen;
        uint32_t       mc_pg_cache_gen;
        uint32_t       mc_pg_cache_tag[64];
        const uint8_t *mc_pg_cache_ptr[64];

        /* Async readback & 2-slot zero-copy direct scanout state (owned by Vulkan backend) */
        int                async_rb_pending;
        uint32_t           async_rb_vram;
        uint32_t           async_rb_size;
        radeon_direct_fb_t direct_fb[2];

        /* Opaque native Vulkan backend context */
        int                 vk_bgra_vtx;
        struct radeon_vk_t *vk;

        /* Ephemeral 64KB block write generation (covers up to 128MB VRAM; rebuilt on snapshot load) */
        uint32_t vram_block_gen[RADEON_VRAM_MAX_BLOCKS];

        /* Ephemeral 4096-entry static VRAM IB min/max cache (skips repeated AVX2 IB scans) */
        struct {
            uint32_t ib_mc;
            uint32_t eff_n;
            uint32_t bgen;
            uint16_t min_vi;
            uint16_t max_vi;
        } ib_minmax_cache[4096];

        /* Hardware 256-entry pixel/table fog state (outside v1/v2 POD; serialized in snapshot v3) */
        uint32_t fog_table_idx;
        uint32_t se_fog_w_scale;
        uint32_t se_fog_w_offset;
        uint32_t fog_table[64]; /* 256 x uint8_t entries packed little-endian */
    } r3d;

    /* R200-specific display / MC / 3D extension state */
    struct {
        uint32_t mc_agp_base_2;
        uint32_t fp2_gen_cntl;
        uint32_t crtc2_h_total_disp;
        uint32_t crtc2_h_sync_strt_wid;
        uint32_t crtc2_v_total_disp;
        uint32_t crtc2_v_sync_strt_wid;
        uint32_t crtc2_vline_crnt_vline;
        uint32_t crtc2_crnt_frame;
        uint32_t crtc2_gui_trig_vline;
        uint32_t crtc2_offset;
        uint32_t crtc2_offset_cntl;
        uint32_t crtc2_pitch;
        uint32_t crtc2_display_base_addr;
        uint32_t cur2_offset;
        uint32_t cur2_horz_vert_posn;
        uint32_t cur2_horz_vert_off;
        uint32_t cur2_clr0;
        uint32_t cur2_clr1;
        uint32_t grph2_buffer_cntl;
        uint32_t crtc2_gen_cntl;
        uint32_t crtc2_status;
        uint32_t tv_master_cntl;
        uint32_t tv_dac_cntl;
        uint32_t disp_hw_debug;
        uint32_t disp_merge_cntl;
        uint32_t disp2_merge_cntl;
        uint32_t pal2_index;
        uint32_t pal2[256];

        /* R200 3D / VAP / VTE / HW TCL / PVS 1.1 / 6-TU / PS 1.4 state */
        uint32_t se_vap_cntl;
        uint32_t se_vtx_fmt_0;
        uint32_t se_vtx_fmt_1;
        uint32_t se_tcl_output_vtx_fmt_0;
        uint32_t se_tcl_output_vtx_fmt_1;
        uint32_t se_vte_cntl;
        uint32_t re_cntl;
        uint32_t se_vtx_state_cntl;
        uint32_t se_vf_max_vtx_indx;
        uint32_t se_vf_min_vtx_indx;
        uint32_t vap_prog_stream_cntl[8];
        uint32_t vap_prog_stream_cntl_ext[8];
        uint32_t vap_vsm_vtx_assm;
        uint32_t vap_psc_sgn_norm_cntl;
        uint32_t re_pointsize;
        uint32_t re_aux_scissor_cntl;
        uint32_t re_scissor_tl[3];
        uint32_t re_scissor_br[3];
        uint32_t rb3d_blendcolor;
        uint32_t rb3d_ablendcntl;
        uint32_t rb3d_cblendcntl;
        uint32_t pp_cntl_x;
        uint32_t pp_tri_perf;
        uint32_t pp_perf_cntl;
        uint32_t pp_tam_debug3;

        /* R200 TCL & PVS 1.1 */
        uint32_t tcl_matrix_sel[5];
        uint32_t tcl_output_vtx_comp_sel;
        uint32_t tcl_input_vtx_vec_addr[4];
        uint32_t tcl_light_model_ctl[2];
        uint32_t tcl_per_light_ctl[4];
        uint32_t tcl_tex_proc_ctl[4]; /* [0]=CTL_0, [1]=CTL_1, [2]=CTL_2, [3]=CTL_3 */
        uint32_t tc_tex_cyl_wrap_ctl;
        uint32_t tcl_ucp_vert_blend_ctl;
        uint32_t tcl_point_sprite_cntl;
        uint32_t vap_pvs_cntl_1;
        uint32_t vap_pvs_cntl_2;

        uint32_t tcl_vec_indx;
        uint32_t tcl_vec_comp;
        uint32_t tcl_scl_indx;
        uint32_t tcl_vec[R200_VS_VEC_COUNT][4]; /* raw u32: floats for TCL/PVS params, u32 opcodes for PVS prog */
        float    tcl_scl[R200_SS_SCL_COUNT];

        /* R200 6 Texture Units & 8 PS Constants */
        uint32_t tfactor[8];
        struct {
            uint32_t filter;
            uint32_t format;
            uint32_t format_x;
            uint32_t size;
            uint32_t pitch;
            uint32_t border_color;
            uint32_t cubic_faces;
            uint32_t multi_ctl;
            uint32_t offset;
            uint32_t cubic_offset[5];
        } tex[6];

        /* R200 16 Combiner / PS 1.4 Stages (0..7 = Pass 2 / single-pass, 8..15 = Pass 1) */
        struct {
            uint32_t cblend;
            uint32_t cblend2;
            uint32_t ablend;
            uint32_t ablend2;
        } stage[16];
    } r200;

    /* Ephemeral R200 SE_VTX_ST_* immediate-mode vertex state (outside snapshotted r200 POD) */
    struct {
        float                        attr[16][4];
        uint32_t                     pk_clr[4];
        uint8_t                      pk_clr_valid[4];
        uint32_t                     vf_cntl;
        uint32_t                     count;
        uint32_t                     cap;
        struct radeon_r200_vertex_t *verts;
    } r200_imm;

    /* Ephemeral CP DMA & IB2 staging registers (0x0720..0x0734, outside snapshotted POD) */
    uint32_t cp_dma_src;
    uint32_t cp_dma_dst;
    uint32_t cp_ib2_base;
    uint32_t cp_ib2_bufsz;
} radeon_t;

/* R200 full 16-attribute vertex (256 bytes, matches PVS 1.1 attr[0..15] 1:1) */
typedef struct radeon_r200_vertex_t {
    float attr[16][4];
} radeon_r200_vertex_t;

typedef struct radeon_vk_vertex_t {
    float pos[4];     /* x, y, z, w */
    float norm[4];    /* nx, ny, nz, pad */
    float diffuse[4]; /* r, g, b, a */
    float spec[4];    /* sr, sg, sb, fog */
    float tc0[4];     /* s0, t0, q0, 1 */
    float tc1[4];     /* s1, t1, q1, 1 */
    float tc2[4];     /* s2, t2, q2, 1 */
    float weights[4]; /* blend weights 0..3 */
} radeon_vk_vertex_t;

/* Ultra-compact 32-byte (half cache line) Vulkan vertex matching R100 0x80000088 & 0x80000188 natively */
typedef struct radeon_vk_vtx32_t {
    float    pos[3];  /*  0..11: R32G32B32_SFLOAT -> (x, y, z, 1.0) */
    uint32_t diffuse; /* 12..15: R8G8B8A8_UNORM   -> (r, g, b, a)   */
    float    tc0[2];  /* 16..23: R32G32_SFLOAT    -> (s0, t0, 0, 1) */
    float    tc1[2];  /* 24..31: R32G32_SFLOAT    -> (s1, t1, 0, 1) */
} radeon_vk_vtx32_t;

/* Compact 64-byte (1 cache line, 4x16B SSE2 aligned) Vulkan vertex for common non-skinned, 2D-TC, PKCOLOR draws */
typedef struct radeon_vk_vtx64_t {
    float    pos[4];  /*  0..15: R32G32B32A32_SFLOAT -> (x, y, z, w) */
    float    tc0[2];  /* 16..23: R32G32_SFLOAT       -> (s0, t0, 0, 1) */
    float    tc1[2];  /* 24..31: R32G32_SFLOAT       -> (s1, t1, 0, 1) */
    float    tc2[2];  /* 32..39: R32G32_SFLOAT       -> (s2, t2, 0, 1) */
    uint32_t diffuse; /* 40..43: R8G8B8A8_UNORM      -> (r, g, b, a) */
    uint32_t spec;    /* 44..47: R8G8B8A8_UNORM      -> (sr, sg, sb, fog) */
    float    norm[3]; /* 48..59: R32G32B32_SFLOAT    -> (nx, ny, nz, 1.0) */
    uint32_t weights; /* 60..63: R8G8B8A8_UNORM      -> (1, 0, 0, 0) */
} radeon_vk_vtx64_t;

static inline void
radeon_mark_vram_dirty_blocks(radeon_t *dev, uint32_t vram_off, uint32_t len)
{
    if (len == 0u || dev->vram_size == 0u)
        return;
    if (len >= dev->vram_size) {
        for (uint32_t b = 0; b < RADEON_VRAM_MAX_BLOCKS; b++)
            dev->r3d.vram_block_gen[b]++;
        return;
    }
    uint32_t start = vram_off & dev->vram_mask;
    uint32_t end   = start + len - 1u;
    if (end >= dev->vram_size)
        end = dev->vram_size - 1u;
    uint32_t b0 = (start >> 16) & RADEON_VRAM_BLOCK_MASK;
    uint32_t b1 = (end >> 16) & RADEON_VRAM_BLOCK_MASK;
    for (uint32_t b = b0; b <= b1; b++)
        dev->r3d.vram_block_gen[b]++;
}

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
void     radeon_display_close(radeon_t *dev);
void     radeon_display_scanout_wait(radeon_t *dev);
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
void     radeon_cp_vsync_resume(radeon_t *dev);
uint32_t       radeon_mc_readl(radeon_t *dev, uint32_t mc_addr);
void           radeon_mc_writel(radeon_t *dev, uint32_t mc_addr, uint32_t val);
const uint8_t *radeon_mc_page_ptr(radeon_t *dev, uint32_t mc_addr);
void           radeon_mc_read_bytes(radeon_t *dev, uint32_t mc_addr, uint8_t *dst, uint32_t len);
void     radeon_mc_write_bytes(radeon_t *dev, uint32_t mc_addr, const uint8_t *src, uint32_t len);
void     radeon_scratch_write(radeon_t *dev, int idx, uint32_t val);
uint32_t radeon_cp_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_cp_write(radeon_t *dev, uint32_t addr, uint32_t val);

/* 2D GUI engine module (vid_ati_radeon_2d.c) */
void     radeon_2d_reset(radeon_t *dev);
void     radeon_2d_soft_reset(radeon_t *dev);
void     radeon_2d_materialize_fast_clear(radeon_t *dev);
uint32_t radeon_2d_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_2d_write(radeon_t *dev, uint32_t addr, uint32_t val);
void     radeon_2d_hostdata_bulk(radeon_t *dev, const uint32_t *dws, uint32_t count, int ends_with_last);
int      radeon_2d_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count);

/* 3D / TCL engine module (vid_ati_radeon_3d.c) */
void     radeon_3d_init(radeon_t *dev);
void     radeon_3d_close(radeon_t *dev);
void     radeon_3d_reset(radeon_t *dev);
void     radeon_3d_imm_reset(radeon_t *dev);
void     radeon_3d_soft_reset(radeon_t *dev);
void     radeon_3d_flush(radeon_t *dev);
void     radeon_3d_flush_host_rt(radeon_t *dev);
void     radeon_3d_flush_vram(radeon_t *dev);
void     radeon_3d_flush_target_vram(radeon_t *dev, uint32_t target_mc);
void     radeon_3d_flush_target_vram_async(radeon_t *dev, uint32_t target_mc);
void     radeon_3d_sync_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end);
void     radeon_3d_finish_async(radeon_t *dev);
void     radeon_3d_materialize_direct_fb(radeon_t *dev);
void     radeon_3d_materialize_direct_fb_slot(radeon_t *dev, int slot);
void     radeon_3d_rt_dims(const radeon_t *dev, uint32_t *out_w, uint32_t *out_h);
void     radeon_3d_update_rt_bounds(radeon_t *dev);
void     radeon_3d_notify_vram_write(radeon_t *dev, uint32_t vram_off, uint32_t len);
uint32_t radeon_3d_read(radeon_t *dev, uint32_t addr, int *handled);
int      radeon_3d_write(radeon_t *dev, uint32_t addr, uint32_t val);
void     radeon_3d_write_burst(radeon_t *dev, uint32_t reg, const uint32_t *dws, uint32_t count);
void     radeon_3d_reset_fog_table(radeon_t *dev);
int      radeon_3d_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count);

/* Branchless R200 3D register LUT for [0x1c00 .. 0x32fc] (1472 dwords = 5.8 KB, L1-resident):
   0            = slow path (side-effect / dual-write / unhandled -> radeon_3d_write / reg_writel)
   1            = pure no-op handled register
   0x40000000|o = plain uint32_t store at ((uint8_t *)dev + o)
   0x80000000|o = SET_UBO uint32_t store at ((uint8_t *)dev + o) (bumps ubo_gen iff value changed) */
#define RADEON_R200_LUT_BASE     0x1c00u
#define RADEON_R200_LUT_END      0x3300u
#define RADEON_R200_LUT_COUNT    ((RADEON_R200_LUT_END - RADEON_R200_LUT_BASE) >> 2)
#define RADEON_R200_LUT_NOOP     1u
#define RADEON_R200_LUT_PLAIN    0x40000000u
#define RADEON_R200_LUT_UBO      0x80000000u
#define RADEON_R200_LUT_OFF_MASK 0x3fffffffu
extern uint32_t radeon_r200_reg_lut[RADEON_R200_LUT_COUNT];

/* Native Vulkan 3D backend (vid_ati_radeon_vk.c) */
struct radeon_vk_t *radeon_vk_init(radeon_t *dev);
void                radeon_vk_close(struct radeon_vk_t *vk);
void                radeon_vk_reset(struct radeon_vk_t *vk);
void               *radeon_vk_try_reserve_vb(radeon_t *dev, uint32_t max_verts,
                                             uint32_t vtx_stride, uint32_t max_indices);
void                radeon_vk_copy_wc(void *dst, const void *src, size_t bytes);
void                radeon_vk_draw(radeon_t *dev, uint32_t prim_type, int tcl_en, int compact_vtx,
                                   const void *verts, uint32_t num_verts,
                                   const uint16_t *indices, uint32_t num_indices, int32_t vtx_bias);
void                radeon_vk_flush(radeon_t *dev);
void                radeon_vk_flush_host_rt(radeon_t *dev);
void                radeon_vk_flush_vram(radeon_t *dev);
void                radeon_vk_flush_target_vram(radeon_t *dev, uint32_t target_mc);
void                radeon_vk_flush_target_vram_async(radeon_t *dev, uint32_t target_mc);
extern uint64_t     radeon_vk_live_rt_2mb_mask;
extern uint64_t     radeon_vk_dirty_rt_2mb_mask;

static inline uint64_t
radeon_vram_2mb_range_mask(uint32_t vram_off, uint32_t vram_end)
{
    if (vram_end <= vram_off)
        return 0u;
    uint32_t b0 = vram_off >> 21;
    uint32_t b1 = (vram_end - 1u) >> 21;
    if (b0 >= 64u)
        return 0u;
    if (b1 >= 63u)
        return (~0ull) << b0;
    return (2ull << b1) - (1ull << b0);
}

void                radeon_vk_sync_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end);
void                radeon_vk_sync_and_invalidate_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end);
void                radeon_vk_finish_async(radeon_t *dev);
void                radeon_vk_materialize_direct_fb(radeon_t *dev);
void                radeon_vk_materialize_direct_fb_slot(radeon_t *dev, int slot);
void                radeon_vk_invalidate_mc(radeon_t *dev, uint32_t mc_start, uint32_t mc_end);
int                 radeon_vk_try_slot_fast_clear(radeon_t *dev, uint32_t dst_mc, uint32_t dst_pitch,
                                                  int bpp, int w, int h, uint32_t clr);
int                 radeon_vk_try_gpu_blit(radeon_t *dev, uint32_t src_mc, uint32_t src_pitch,
                                           int sx, int sy, uint32_t dst_mc, uint32_t dst_pitch,
                                           int dx, int dy, int w, int h, int bpp);
int                 radeon_vk_has_pending_draws(const radeon_t *dev);
int                 radeon_vk_prepare_depth_fast_clear(radeon_t *dev);
void                radeon_vk_arm_depth_fast_clear(radeon_t *dev, uint32_t zb_off, int mode,
                                                   uint32_t val, float z, uint32_t stencil);
void                radeon_3d_cp_dma_exec(radeon_t *dev, uint32_t src, uint32_t dst, uint32_t cmd);
void                radeon_vk_perf_pflip(radeon_t *dev);
void                radeon_vk_perf_vsync(radeon_t *dev);
void                radeon_note_3d_present(const radeon_t *dev);

#endif /* VIDEO_ATI_RADEON_H */
