/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- 3D & Hardware TCL register file,
 *          PM4 Type-3 3D packet execution (LOAD_VBPNTR, INDX_BUFFER,
 *          DRAW_VBUF/IMMD/INDX, RNDR_GEN_PRIM/INDX_PRIM), vertex stream
 *          unpacking, primitive assembly, and Vulkan backend dispatch.
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/plat.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_ati_radeon.h>
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#    if defined(__GNUC__) || defined(__clang__)
#        include <immintrin.h>
#    else
#        include <emmintrin.h>
#    endif
#    define R100_HAVE_SSE 1
#    define R100_HAVE_SSE2 1
#elif defined(__SSE__)
#    include <xmmintrin.h>
#    define R100_HAVE_SSE 1
#endif

static inline float
r100_u32_to_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static uint32_t
r100_f32_to_u32(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void
r200_copy_mc_to_wc(radeon_t *dev, uint32_t mc_addr, uint8_t *dst, uint32_t len)
{
    while (len > 0u) {
        uint32_t       off   = mc_addr & 0x0fffu;
        uint32_t       chunk = 0x1000u - off;
        const uint8_t *pg;
        if (chunk > len)
            chunk = len;
        pg = radeon_mc_page_ptr(dev, mc_addr & ~0x0fffu);
        if (pg)
            radeon_vk_copy_wc(dst, pg + off, chunk);
        else
            radeon_mc_read_bytes(dev, mc_addr, dst, chunk);
        dst     += chunk;
        mc_addr += chunk;
        len     -= chunk;
    }
}

static void r200_imm_flush(radeon_t *dev);
static void r200_imm_write(radeon_t *dev, uint32_t addr, uint32_t val);

uint32_t   radeon_r200_reg_lut[RADEON_R200_LUT_COUNT];
static int radeon_r200_reg_lut_ready = 0;

static void
radeon_r200_reg_lut_set(uint32_t addr, uint32_t desc)
{
    if (addr >= RADEON_R200_LUT_BASE && addr < RADEON_R200_LUT_END)
        radeon_r200_reg_lut[(addr - RADEON_R200_LUT_BASE) >> 2] = desc;
}

static void
radeon_r200_reg_lut_init(void)
{
    if (radeon_r200_reg_lut_ready)
        return;
    memset(radeon_r200_reg_lut, 0, sizeof(radeon_r200_reg_lut));

#define LUT_PLAIN(reg, field) radeon_r200_reg_lut_set((reg), RADEON_R200_LUT_PLAIN | (uint32_t) offsetof(radeon_t, field))
#define LUT_UBO(reg, field)   radeon_r200_reg_lut_set((reg), RADEON_R200_LUT_UBO | (uint32_t) offsetof(radeon_t, field))
#define LUT_NOOP(reg)         radeon_r200_reg_lut_set((reg), RADEON_R200_LUT_NOOP)

    /* Legacy R100 registers handled identically when R200 falls through (populated first so R200 overrides win). */
    for (uint32_t u = 0u; u < 3u; u++) {
        uint32_t base = RADEON_PP_TXFILTER_0 + u * 0x18u;
        LUT_UBO(base + 0x00u, r200.tex[u].filter);
        LUT_UBO(base + 0x04u, r200.tex[u].format);
        LUT_PLAIN(base + 0x08u, r200.tex[u].offset);
        LUT_PLAIN(base + 0x0cu, r3d.tex[u].cblend);
        LUT_PLAIN(base + 0x10u, r3d.tex[u].ablend);
        LUT_UBO(base + 0x14u, r200.tfactor[u]);
        LUT_PLAIN(RADEON_PP_TEX_SIZE_0 + u * 8u, r200.tex[u].size);
        LUT_PLAIN(RADEON_PP_TEX_SIZE_0 + u * 8u + 4u, r200.tex[u].pitch);
        LUT_PLAIN(RADEON_PP_BORDER_COLOR_0 + u * 4u, r200.tex[u].border_color);
        LUT_PLAIN(RADEON_PP_CUBIC_FACES_0 + u * 4u, r200.tex[u].cubic_faces);
    }
    for (uint32_t f = 0u; f < 5u; f++) {
        LUT_PLAIN(0x1dd0u + f * 4u, r200.tex[0].cubic_offset[f]);
        LUT_PLAIN(0x1e00u + f * 4u, r200.tex[1].cubic_offset[f]);
        LUT_PLAIN(0x1e14u + f * 4u, r200.tex[2].cubic_offset[f]);
    }
    LUT_UBO(RADEON_PP_MISC, r3d.pp_misc);
    LUT_UBO(RADEON_PP_FOG_COLOR, r3d.pp_fog_color);
    LUT_UBO(RADEON_RE_SOLID_COLOR, r3d.re_solid_color);
    LUT_PLAIN(RADEON_RB3D_DEPTHXY_OFFSET, r3d.rb3d_depthxy_offset);
    LUT_PLAIN(RADEON_RB3D_CLRCMP_CNTL, r3d.rb3d_clrcmp_cntl);
    LUT_UBO(RADEON_PP_CNTL, r3d.pp_cntl);
    LUT_UBO(RADEON_SE_CNTL, r3d.se_cntl);
    LUT_UBO(RADEON_SE_COORD_FMT, r3d.se_coord_fmt);
    LUT_NOOP(0x1cc8u);
    LUT_NOOP(0x1cccu);
    LUT_PLAIN(RADEON_RE_LINE_PATTERN, r3d.re_line_pattern);
    LUT_PLAIN(RADEON_RE_LINE_STATE, r3d.re_line_state);
    LUT_PLAIN(RADEON_PP_LUM_MATRIX, r3d.pp_lum_matrix);
    LUT_PLAIN(RADEON_PP_ROT_MATRIX_0, r3d.pp_rot_matrix[0]);
    LUT_PLAIN(RADEON_PP_ROT_MATRIX_1, r3d.pp_rot_matrix[1]);
    LUT_PLAIN(RADEON_PP_CHROMA_KEY_0, r3d.pp_chroma_key[0]);
    LUT_PLAIN(RADEON_PP_CHROMA_MASK_0, r3d.pp_chroma_mask[0]);
    LUT_PLAIN(RADEON_RB3D_STENCILREFMASK, r3d.rb3d_stencilrefmask);
    LUT_PLAIN(RADEON_RB3D_ROPCNTL, r3d.rb3d_ropcntl);
    LUT_PLAIN(RADEON_RB3D_PLANEMASK, r3d.rb3d_planemask);
    LUT_UBO(RADEON_SE_VPORT_XSCALE, r3d.se_vport_xscale);
    LUT_UBO(RADEON_SE_VPORT_XOFFSET, r3d.se_vport_xoffset);
    LUT_UBO(RADEON_SE_VPORT_YSCALE, r3d.se_vport_yscale);
    LUT_UBO(RADEON_SE_VPORT_YOFFSET, r3d.se_vport_yoffset);
    LUT_UBO(RADEON_SE_VPORT_ZSCALE, r3d.se_vport_zscale);
    LUT_UBO(RADEON_SE_VPORT_ZOFFSET, r3d.se_vport_zoffset);
    LUT_PLAIN(RADEON_SE_ZBIAS_FACTOR, r3d.se_zbias_factor);
    LUT_PLAIN(RADEON_SE_ZBIAS_CONSTANT, r3d.se_zbias_constant);
    LUT_PLAIN(RADEON_SE_LINE_WIDTH, r3d.se_line_width);
    LUT_UBO(RADEON_SE_FOG_W_SCALE, r3d.se_fog_w_scale);
    LUT_UBO(RADEON_SE_FOG_W_OFFSET, r3d.se_fog_w_offset);
    LUT_PLAIN(RADEON_RE_TOP_LEFT, r3d.re_top_left);
    LUT_PLAIN(RADEON_RE_MISC, r3d.re_misc);

    /* R200-specific registers (higher priority than legacy R100 fallbacks). */
    for (uint32_t u = 0u; u < 6u; u++) {
        uint32_t tbase = R200_PP_TXFILTER_0 + u * 0x20u;
        LUT_UBO(tbase + 0x00u, r200.tex[u].filter);
        LUT_UBO(tbase + 0x04u, r200.tex[u].format);
        LUT_UBO(tbase + 0x08u, r200.tex[u].format_x);
        LUT_PLAIN(tbase + 0x0cu, r200.tex[u].size);
        LUT_PLAIN(tbase + 0x10u, r200.tex[u].pitch);
        LUT_PLAIN(tbase + 0x14u, r200.tex[u].border_color);
        LUT_PLAIN(tbase + 0x18u, r200.tex[u].cubic_faces);
        LUT_UBO(tbase + 0x1cu, r200.tex[u].multi_ctl);

        uint32_t obase = R200_PP_TXOFFSET_0 + u * 0x18u;
        LUT_PLAIN(obase, r200.tex[u].offset);
        for (uint32_t f = 0u; f < 5u; f++)
            LUT_PLAIN(obase + 4u + f * 4u, r200.tex[u].cubic_offset[f]);
    }
    for (uint32_t i = 0u; i < 8u; i++)
        LUT_UBO(R200_PP_TFACTOR_0 + i * 4u, r200.tfactor[i]);
    for (uint32_t st = 0u; st < 16u; st++) {
        uint32_t sbase = R200_PP_TXCBLEND_0 + st * 0x10u;
        LUT_UBO(sbase + 0x00u, r200.stage[st].cblend);
        LUT_UBO(sbase + 0x04u, r200.stage[st].cblend2);
        LUT_UBO(sbase + 0x08u, r200.stage[st].ablend);
        LUT_UBO(sbase + 0x0cu, r200.stage[st].ablend2);
    }
    /* AOS array address registers (ATTR registers stay slow=0 due to packed bitfields). */
    for (uint32_t grp = 0u; grp < 6u; grp++) {
        uint32_t abase = R200_SE_VTX_AOS_ATTR01 + grp * 12u;
        uint32_t i0    = grp * 2u;
        LUT_PLAIN(abase + 4u, r3d.vb_arrays[i0].addr);
        LUT_PLAIN(abase + 8u, r3d.vb_arrays[i0 + 1u].addr);
    }
    LUT_UBO(R200_SE_VAP_CNTL, r200.se_vap_cntl);
    LUT_UBO(R200_SE_VTX_FMT_0, r200.se_vtx_fmt_0);
    LUT_UBO(R200_SE_VTX_FMT_1, r200.se_vtx_fmt_1);
    LUT_UBO(R200_SE_VTE_CNTL, r200.se_vte_cntl);
    LUT_PLAIN(R200_SE_VF_MAX_VTX_INDX, r200.se_vf_max_vtx_indx);
    LUT_PLAIN(R200_SE_VF_MIN_VTX_INDX, r200.se_vf_min_vtx_indx);
    LUT_UBO(R200_SE_VTX_STATE_CNTL, r200.se_vtx_state_cntl);

    for (uint32_t i = 0u; i < 8u; i++) {
        LUT_PLAIN(R200_VAP_PROG_STREAM_CNTL_0 + i * 4u, r200.vap_prog_stream_cntl[i]);
        LUT_PLAIN(R200_VAP_PROG_STREAM_CNTL_EXT_0 + i * 4u, r200.vap_prog_stream_cntl_ext[i]);
    }
    LUT_PLAIN(R200_SE_TCL_OUTPUT_VTX_FMT_0, r200.se_tcl_output_vtx_fmt_0);
    LUT_PLAIN(R200_SE_TCL_OUTPUT_VTX_FMT_1, r200.se_tcl_output_vtx_fmt_1);
    LUT_PLAIN(R200_VAP_VSM_VTX_ASSM, r200.vap_vsm_vtx_assm);
    LUT_PLAIN(R200_VAP_PSC_SGN_NORM_CNTL, r200.vap_psc_sgn_norm_cntl);
    LUT_NOOP(R200_VAP_PVS_STATE_FLUSH_REG);

    LUT_PLAIN(RADEON_SE_TCL_SCALAR_INDX_REG, r200.tcl_scl_indx);
    LUT_UBO(R200_SE_TCL_MATRIX_SEL_0, r200.tcl_matrix_sel[0]);
    LUT_UBO(R200_SE_TCL_MATRIX_SEL_1, r200.tcl_matrix_sel[1]);
    LUT_UBO(R200_SE_TCL_MATRIX_SEL_2, r200.tcl_matrix_sel[2]);
    LUT_UBO(R200_SE_TCL_MATRIX_SEL_3, r200.tcl_matrix_sel[3]);
    LUT_UBO(R200_SE_TCL_MATRIX_SEL_4, r200.tcl_matrix_sel[4]);
    LUT_UBO(R200_SE_TCL_OUTPUT_VTX_COMP_SEL, r200.tcl_output_vtx_comp_sel);
    LUT_UBO(R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_0, r200.tcl_input_vtx_vec_addr[0]);
    LUT_UBO(R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_1, r200.tcl_input_vtx_vec_addr[1]);
    LUT_UBO(R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_2, r200.tcl_input_vtx_vec_addr[2]);
    LUT_UBO(R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_3, r200.tcl_input_vtx_vec_addr[3]);
    LUT_UBO(R200_SE_TCL_LIGHT_MODEL_CTL_0, r200.tcl_light_model_ctl[0]);
    LUT_UBO(R200_SE_TCL_LIGHT_MODEL_CTL_1, r200.tcl_light_model_ctl[1]);
    LUT_UBO(R200_SE_TCL_PER_LIGHT_CTL_0, r200.tcl_per_light_ctl[0]);
    LUT_UBO(R200_SE_TCL_PER_LIGHT_CTL_1, r200.tcl_per_light_ctl[1]);
    LUT_UBO(R200_SE_TCL_PER_LIGHT_CTL_2, r200.tcl_per_light_ctl[2]);
    LUT_UBO(R200_SE_TCL_PER_LIGHT_CTL_3, r200.tcl_per_light_ctl[3]);
    LUT_UBO(R200_SE_TCL_TEX_PROC_CTL_0, r200.tcl_tex_proc_ctl[0]);
    LUT_UBO(R200_SE_TCL_TEX_PROC_CTL_1, r200.tcl_tex_proc_ctl[1]);
    LUT_UBO(R200_SE_TCL_TEX_PROC_CTL_2, r200.tcl_tex_proc_ctl[2]);
    LUT_UBO(R200_SE_TCL_TEX_PROC_CTL_3, r200.tcl_tex_proc_ctl[3]);
    LUT_PLAIN(R200_SE_TC_TEX_CYL_WRAP_CTL, r200.tc_tex_cyl_wrap_ctl);
    LUT_UBO(R200_SE_TCL_UCP_VERT_BLEND_CTL, r200.tcl_ucp_vert_blend_ctl);
    LUT_UBO(R200_SE_TCL_POINT_SPRITE_CNTL, r200.tcl_point_sprite_cntl);
    LUT_UBO(R200_VAP_PVS_CNTL_1, r200.vap_pvs_cntl_1);
    LUT_UBO(R200_VAP_PVS_CNTL_2, r200.vap_pvs_cntl_2);

    LUT_NOOP(0x2660u);
    LUT_NOOP(0x2680u);
    LUT_UBO(R200_RE_POINTSIZE, r200.re_pointsize);
    LUT_PLAIN(R200_RE_AUX_SCISSOR_CNTL, r200.re_aux_scissor_cntl);

    LUT_NOOP(0x3260u);
    LUT_PLAIN(R200_RB3D_BLENDCOLOR, r200.rb3d_blendcolor);
    LUT_PLAIN(R200_RB3D_ABLENDCNTL, r200.rb3d_ablendcntl);

    LUT_UBO(R200_RE_CNTL, r200.re_cntl);
    LUT_PLAIN(R200_RE_SCISSOR_TL_1, r200.re_scissor_tl[1]);
    LUT_PLAIN(R200_RE_SCISSOR_BR_1, r200.re_scissor_br[1]);
    LUT_PLAIN(R200_RE_SCISSOR_TL_2, r200.re_scissor_tl[2]);
    LUT_PLAIN(R200_RE_SCISSOR_BR_2, r200.re_scissor_br[2]);
    LUT_PLAIN(R200_RB3D_DEPTHXY_OFFSET, r3d.rb3d_depthxy_offset);
    LUT_UBO(R200_PP_CNTL_X, r200.pp_cntl_x);
    LUT_PLAIN(R200_PP_TRI_PERF, r200.pp_tri_perf);
    LUT_PLAIN(R200_PP_PERF_CNTL, r200.pp_perf_cntl);
    LUT_PLAIN(R200_PP_TAM_DEBUG3, r200.pp_tam_debug3);

#undef LUT_PLAIN
#undef LUT_UBO
#undef LUT_NOOP
    radeon_r200_reg_lut_ready = 1;
}

void
radeon_3d_imm_reset(radeon_t *dev)
{
    radeon_r200_vertex_t *v   = dev->r200_imm.verts;
    uint32_t              cap = dev->r200_imm.cap;
    memset(&dev->r200_imm, 0, sizeof(dev->r200_imm));
    dev->r200_imm.verts      = v;
    dev->r200_imm.cap        = cap;
    dev->r200_imm.attr[0][3] = 1.0f;
    dev->r200_imm.attr[1][2] = 1.0f;
    dev->r200_imm.attr[2][0] = 1.0f;
    dev->r200_imm.attr[2][1] = 1.0f;
    dev->r200_imm.attr[2][2] = 1.0f;
    dev->r200_imm.attr[2][3] = 1.0f;
    dev->r200_imm.attr[3][3] = 1.0f;
    dev->r200_imm.attr[4][0] = 1.0f;
    dev->r200_imm.attr[4][1] = 1.0f;
    dev->r200_imm.attr[4][2] = 1.0f;
    dev->r200_imm.attr[4][3] = 1.0f;
    dev->r200_imm.attr[5][3] = 1.0f;
    for (int i = 6; i <= 11; i++)
        dev->r200_imm.attr[i][3] = 1.0f;
    dev->r200_imm.attr[12][0] = 1.0f;
    dev->r200_imm.attr[13][3] = 1.0f;
    dev->r200_imm.attr[14][0] = 1.0f;
    dev->r200_imm.attr[15][0] = 1.0f;
    dev->r200_imm.attr[15][3] = 1.0f;
}

/* ------------------------------------------------------------------ */
/* Lifecycle & Coherency.                                              */
/* ------------------------------------------------------------------ */
void
radeon_3d_init(radeon_t *dev)
{
    radeon_r200_reg_lut_init();
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    radeon_3d_imm_reset(dev);
    dev->r3d.vk                   = radeon_vk_init(dev);
}

void
radeon_3d_close(radeon_t *dev)
{
    if (dev->r3d.vk) {
        radeon_vk_close(dev->r3d.vk);
        dev->r3d.vk = NULL;
    }
    free(dev->r3d.scratch_verts);
    free(dev->r3d.scratch_inds);
    free(dev->r3d.scratch_ib_dw);
    free(dev->r200_imm.verts);
    dev->r3d.scratch_verts     = NULL;
    dev->r3d.scratch_verts_cap = 0;
    dev->r3d.scratch_inds      = NULL;
    dev->r3d.scratch_inds_cap  = 0;
    dev->r3d.scratch_ib_dw     = NULL;
    dev->r3d.scratch_ib_cap    = 0;
    dev->r200_imm.verts        = NULL;
    dev->r200_imm.cap          = 0;
    dev->r200_imm.count        = 0;
}

void
radeon_3d_reset_fog_table(radeon_t *dev)
{
    dev->r3d.fog_table_idx   = 0u;
    dev->r3d.se_fog_w_scale  = 0x3f800000u; /* 1.0f */
    dev->r3d.se_fog_w_offset = 0u;          /* 0.0f */
    for (uint32_t w = 0u; w < 64u; w++) {
        uint32_t i0 = w * 4u;
        dev->r3d.fog_table[w] = ((255u - i0) & 0xffu)
            | (((255u - (i0 + 1u)) & 0xffu) << 8)
            | (((255u - (i0 + 2u)) & 0xffu) << 16)
            | (((255u - (i0 + 3u)) & 0xffu) << 24);
    }
}

void
radeon_3d_reset(radeon_t *dev)
{
    struct radeon_vk_t *vk          = dev->r3d.vk;
    int                 vk_bgra_vtx = dev->r3d.vk_bgra_vtx;
    void               *sv          = dev->r3d.scratch_verts;
    uint32_t            sv_cap      = dev->r3d.scratch_verts_cap;
    uint16_t           *si          = dev->r3d.scratch_inds;
    uint32_t            si_cap      = dev->r3d.scratch_inds_cap;
    uint32_t           *sib         = dev->r3d.scratch_ib_dw;
    uint32_t            sib_cap     = dev->r3d.scratch_ib_cap;

    if (vk)
        radeon_vk_reset(vk);

    memset(&dev->r3d, 0, sizeof(dev->r3d));
    dev->r3d.vk                = vk;
    dev->r3d.vk_bgra_vtx       = vk_bgra_vtx;
    dev->r3d.scratch_verts     = sv;
    dev->r3d.scratch_verts_cap = sv_cap;
    dev->r3d.scratch_inds      = si;
    dev->r3d.scratch_inds_cap  = si_cap;
    dev->r3d.scratch_ib_dw     = sib;
    dev->r3d.scratch_ib_cap    = sib_cap;
    dev->r3d.rb3d_planemask  = 0xffffffffu;
    dev->r3d.se_vport_xscale = 0x3f800000u; /* 1.0f */
    dev->r3d.se_vport_yscale = 0x3f800000u;
    dev->r3d.se_vport_zscale = 0x3f800000u;
    dev->r3d.se_line_width   = 0x00000010u; /* 1.0 in 12.4 */
    dev->r3d.re_pointsize    = 0x00100010u;
    dev->r3d.rt_dirty_from_vram = 1;
    dev->r3d.zb_dirty_from_vram = 1;
    radeon_3d_reset_fog_table(dev);

    if (dev->is_r200) {
        size_t off3d = offsetof(radeon_t, r200.se_vap_cntl) - offsetof(radeon_t, r200);
        memset((uint8_t *) &dev->r200 + off3d, 0, sizeof(dev->r200) - off3d);
        dev->r200.re_pointsize               = 0x7ff00010u;
        dev->r200.se_vte_cntl                = R200_VTX_W0_FMT;
        dev->r200.rb3d_ablendcntl            = (33u << 16) | (32u << 24);
        dev->r200.rb3d_cblendcntl            = (33u << 16) | (32u << 24);
        dev->r200.tcl_input_vtx_vec_addr[0]  = 0x00000000u;
        dev->r200.tcl_input_vtx_vec_addr[1]  = 0x00000302u;
        dev->r200.tcl_input_vtx_vec_addr[2]  = 0x09080706u;
        dev->r200.tcl_input_vtx_vec_addr[3]  = 0x00000b0au;
        dev->r200.tcl_matrix_sel[0]          = 0u;
        dev->r200.tcl_matrix_sel[1]          = 1u;
        dev->r200.tcl_matrix_sel[2]          = 2u;
        dev->r200.tcl_matrix_sel[3]          = (3u << 0) | (4u << 8) | (5u << 16) | (6u << 24);
        dev->r200.tcl_matrix_sel[4]          = (7u << 0) | (8u << 8);
        dev->r200.tcl_tex_proc_ctl[1]        = (0u << 0) | (1u << 4) | (2u << 8) | (3u << 12) | (4u << 16) | (5u << 20);
        dev->r200.tcl_tex_proc_ctl[2]        = 0x00ffffffu;
        dev->r200.tcl_tex_proc_ctl[3]        = (0u << 0) | (1u << 4) | (2u << 8) | (3u << 12) | (4u << 16) | (5u << 20);
        dev->r200.tcl_point_sprite_cntl      = (1u << 16) | 4u;
        radeon_3d_imm_reset(dev);
    }
}

void
radeon_3d_soft_reset(radeon_t *dev)
{
    /* RBBM SOFT_RESET_SE/RE/PP/RB flushes in-flight 3D work without wiping
       programmed 3D/TCL context registers. */
    radeon_3d_flush(dev);
    dev->r3d.pending_indx_draw = 0;
}

void
radeon_3d_flush(radeon_t *dev)
{
    if (dev->is_r200 && dev->r200_imm.count > 0u)
        r200_imm_flush(dev);
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    if (dev->r3d.vk)
        radeon_vk_flush(dev);
}

void
radeon_3d_flush_host_rt(radeon_t *dev)
{
    if (dev->is_r200 && dev->r200_imm.count > 0u) {
        uint32_t col = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
        if (col && !radeon_mc_is_vram(dev, col))
            r200_imm_flush(dev);
    }
    if (dev->r3d.vk)
        radeon_vk_flush_host_rt(dev);
}

void
radeon_3d_flush_vram(radeon_t *dev)
{
    if (dev->r3d.vk)
        radeon_vk_flush_vram(dev);
}

void
radeon_3d_flush_target_vram(radeon_t *dev, uint32_t target_mc)
{
    if (dev->r3d.vk)
        radeon_vk_flush_target_vram(dev, target_mc);
}

void
radeon_3d_flush_target_vram_async(radeon_t *dev, uint32_t target_mc)
{
    if (dev->r3d.vk)
        radeon_vk_flush_target_vram_async(dev, target_mc);
}

void
radeon_3d_sync_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end)
{
    if (dev->r3d.vk)
        radeon_vk_sync_vram_range(dev, mc_start, mc_end);
}

void
radeon_3d_finish_async(radeon_t *dev)
{
    if (dev->r3d.vk)
        radeon_vk_finish_async(dev);
}

void
radeon_3d_materialize_direct_fb(radeon_t *dev)
{
    if (dev->r3d.vk)
        radeon_vk_materialize_direct_fb(dev);
}

void
radeon_3d_materialize_direct_fb_slot(radeon_t *dev, int slot)
{
    if (dev->r3d.vk)
        radeon_vk_materialize_direct_fb_slot(dev, slot);
}

void
radeon_3d_rt_dims(const radeon_t *dev, uint32_t *out_w, uint32_t *out_h)
{
    uint32_t cp   = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
    uint32_t re_w = dev->r3d.re_width_height & 0x7ffu;
    uint32_t re_h = (dev->r3d.re_width_height >> 16) & 0x7ffu;

    if (re_w > 0u && (re_w & 1u) && (cp == 0u || cp >= re_w + 1u))
        re_w += 1u;
    if (re_h > 0u && (re_h & 1u))
        re_h += 1u;

    uint32_t disp_w = (dev->svga.hdisp >= 320) ? (uint32_t) dev->svga.hdisp : 0u;
    uint32_t disp_h = (dev->svga.dispend >= 200) ? (uint32_t) dev->svga.dispend : 0u;
    uint32_t w, h;

    if (disp_w > 0u && disp_h > 0u && cp >= disp_w && cp <= disp_w + 128u) {
        /* Main display / backbuffer render target: RE_WIDTH_HEIGHT is a per-draw
           viewport clip rect (not the RT image size), so use display dimensions. */
        w = disp_w;
        h = disp_h;
        if (re_w > w && re_w <= cp)
            w = re_w;
        if (re_h > h) {
            h = re_h;
            /* ATI Smoothvision 2x vertical FSAA renders into disp_w x (disp_h*2),
               with per-draw RE_WIDTH_HEIGHT clipped to 11-bit max (2047) or 2044. */
            if (disp_h * 2u <= 2048u && h + 16u >= disp_h * 2u && h < disp_h * 2u)
                h = disp_h * 2u;
        }
    } else {
        /* Offscreen render target or windowed surface: Catalyst pads non-64-aligned
           widths (e.g. 800 -> 832 at 1600x1200 half-res) in RB3D_COLORPITCH while
           setting RE_WIDTH_HEIGHT to the true logical RT width. */
        if (re_w > 0u && cp > re_w && (cp - re_w) < 64u && (cp & 31u) == 0u)
            w = re_w;
        else
            w = cp ? cp : (re_w ? re_w : disp_w);
        h = re_h ? re_h : disp_h;
    }

    /* If a full-RT 2D fast-clear is armed for this color target, never shrink the
       RT dimensions below the cleared extent on an initial scissored draw (which
       would otherwise consume rt_fast_clear and leave rows outside the scissor
       rect uncleared when the scissor later expands). */
    if (dev->r3d.rt_fast_clear
        && (dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK) == dev->r3d.rt_fast_clear_off) {
        if ((uint32_t) dev->r3d.rt_fast_clear_w > w && (cp == 0u || (uint32_t) dev->r3d.rt_fast_clear_w <= cp))
            w = (uint32_t) dev->r3d.rt_fast_clear_w;
        if ((uint32_t) dev->r3d.rt_fast_clear_h > h)
            h = (uint32_t) dev->r3d.rt_fast_clear_h;
    }

    *out_w = w;
    *out_h = h;
}

void
radeon_3d_update_rt_bounds(radeon_t *dev)
{
    uint32_t rt_w = 0u, rt_h = 0u;
    uint32_t cp   = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
    uint32_t zp   = dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK;

    radeon_3d_rt_dims(dev, &rt_w, &rt_h);
    if (rt_w == 0u || rt_h == 0u) {
        dev->r3d.col_vram_start = 0;
        dev->r3d.col_vram_end   = 0;
        dev->r3d.zb_vram_start  = 0;
        dev->r3d.zb_vram_end    = 0;
        return;
    }

    uint32_t cfmt = (dev->r3d.rb3d_cntl >> RADEON_RB3D_COLOR_FORMAT_SHIFT) & 0x0fu;
    uint32_t ccpp = (cfmt == RADEON_COLOR_FORMAT_RGB332 || cfmt == RADEON_COLOR_FORMAT_Y8)
        ? 1u
        : ((cfmt == RADEON_COLOR_FORMAT_RGB565 || cfmt == RADEON_COLOR_FORMAT_ARGB1555
            || cfmt == RADEON_COLOR_FORMAT_ARGB4444)
               ? 2u
               : 4u);
    uint32_t col_mc = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    if (col_mc && radeon_mc_is_vram(dev, col_mc)) {
        uint32_t start          = radeon_mc_to_vram(dev, col_mc);
        uint32_t sz             = (cp >= rt_w ? cp : rt_w) * ccpp * rt_h;
        dev->r3d.col_vram_start = start;
        dev->r3d.col_vram_end   = (start + sz <= dev->vram_size) ? (start + sz) : dev->vram_size;
    } else {
        dev->r3d.col_vram_start = 0;
        dev->r3d.col_vram_end   = 0;
    }

    uint32_t dfmt  = dev->r3d.rb3d_zstencilcntl & RADEON_DEPTH_FORMAT_MASK;
    uint32_t dcpp  = (dfmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) ? 2u : 4u;
    uint32_t zb_mc = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
    if (zb_mc && radeon_mc_is_vram(dev, zb_mc)) {
        uint32_t start         = radeon_mc_to_vram(dev, zb_mc);
        uint32_t sz            = (zp >= rt_w ? zp : rt_w) * dcpp * rt_h;
        dev->r3d.zb_vram_start = start;
        dev->r3d.zb_vram_end   = (start + sz <= dev->vram_size) ? (start + sz) : dev->vram_size;
    } else {
        dev->r3d.zb_vram_start = 0;
        dev->r3d.zb_vram_end   = 0;
    }
}

void
radeon_3d_notify_vram_write(radeon_t *dev, uint32_t vram_off, uint32_t len)
{
    if (!dev->r3d.vk || len == 0u)
        return;

    uint32_t w_end = vram_off + len;

    /* Check overlap with active color RT */
    uint32_t rt_w = 0u, rt_h = 0u;
    radeon_3d_rt_dims(dev, &rt_w, &rt_h);
    if (rt_w > 0u && rt_h > 0u) {
        uint32_t col_off   = radeon_mc_to_vram(dev, dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK);
        uint32_t col_pitch = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
        uint32_t col_sz    = (col_pitch ? col_pitch : rt_w) * 4u * rt_h;
        if (vram_off < col_off + col_sz && w_end > col_off) {
            radeon_vk_flush_target_vram(dev, dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK);
            dev->r3d.rt_dirty_from_vram = 1;
        }

        uint32_t zb_off   = radeon_mc_to_vram(dev, dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK);
        uint32_t zb_pitch = dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK;
        uint32_t zb_sz    = (zb_pitch ? zb_pitch : rt_w) * 4u * rt_h;
        if (vram_off < zb_off + zb_sz && w_end > zb_off) {
            radeon_vk_flush(dev);
            dev->r3d.zb_dirty_from_vram = 1;
        }
    }
    if (dev->r3d.vk) {
        uint32_t fb_start = radeon_mc_fb_start(dev);
        radeon_vk_invalidate_mc(dev, fb_start + vram_off, fb_start + w_end);
    }
    radeon_mark_vram_dirty_blocks(dev, vram_off, len);
    dev->r3d.tex_gen++;
}

/* ------------------------------------------------------------------ */
/* 3D & Hardware TCL MMIO Register Read / Write.                       */
/* ------------------------------------------------------------------ */
uint32_t
radeon_3d_read(radeon_t *dev, uint32_t addr, int *handled)
{
    *handled = 1;

    if (dev->is_r200) {
        switch (addr) {
            case R200_RE_CNTL:                        return dev->r200.re_cntl;
            case R200_RE_SCISSOR_TL_0:                return dev->r200.re_scissor_tl[0];
            case R200_RE_SCISSOR_BR_0:                return dev->r200.re_scissor_br[0];
            case R200_RE_SCISSOR_TL_1:                return dev->r200.re_scissor_tl[1];
            case R200_RE_SCISSOR_BR_1:                return dev->r200.re_scissor_br[1];
            case R200_RE_SCISSOR_TL_2:                return dev->r200.re_scissor_tl[2];
            case R200_RE_SCISSOR_BR_2:                return dev->r200.re_scissor_br[2];
            case R200_RB3D_DEPTHXY_OFFSET:            return dev->r3d.rb3d_depthxy_offset;
            case R200_SE_VAP_CNTL:                    return dev->r200.se_vap_cntl;
            case R200_SE_VTX_FMT_0:                   return dev->r200.se_vtx_fmt_0;
            case R200_SE_VTX_FMT_1:                   return dev->r200.se_vtx_fmt_1;
            case R200_SE_TCL_OUTPUT_VTX_FMT_0:        return dev->r200.se_tcl_output_vtx_fmt_0;
            case R200_SE_TCL_OUTPUT_VTX_FMT_1:        return dev->r200.se_tcl_output_vtx_fmt_1;
            case R200_SE_VTE_CNTL:                    return dev->r200.se_vte_cntl;
            case R200_SE_VTX_NUM_ARRAYS:              return dev->r3d.num_vb_arrays;
            case R200_SE_VF_MAX_VTX_INDX:             return dev->r200.se_vf_max_vtx_indx;
            case R200_SE_VF_MIN_VTX_INDX:             return dev->r200.se_vf_min_vtx_indx;
            case R200_SE_VTX_STATE_CNTL:              return dev->r200.se_vtx_state_cntl;
            case R200_VAP_VSM_VTX_ASSM:               return dev->r200.vap_vsm_vtx_assm;
            case R200_VAP_PSC_SGN_NORM_CNTL:          return dev->r200.vap_psc_sgn_norm_cntl;
            case R200_VAP_PVS_STATE_FLUSH_REG:        return 0;
            case RADEON_SE_TCL_VECTOR_INDX_REG:       return dev->r200.tcl_vec_indx;
            case RADEON_SE_TCL_SCALAR_INDX_REG:       return dev->r200.tcl_scl_indx;
            case R200_SE_TCL_MATRIX_SEL_0:            return dev->r200.tcl_matrix_sel[0];
            case R200_SE_TCL_MATRIX_SEL_1:            return dev->r200.tcl_matrix_sel[1];
            case R200_SE_TCL_MATRIX_SEL_2:            return dev->r200.tcl_matrix_sel[2];
            case R200_SE_TCL_MATRIX_SEL_3:            return dev->r200.tcl_matrix_sel[3];
            case R200_SE_TCL_MATRIX_SEL_4:            return dev->r200.tcl_matrix_sel[4];
            case R200_SE_TCL_OUTPUT_VTX_COMP_SEL:     return dev->r200.tcl_output_vtx_comp_sel;
            case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_0: return dev->r200.tcl_input_vtx_vec_addr[0];
            case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_1: return dev->r200.tcl_input_vtx_vec_addr[1];
            case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_2: return dev->r200.tcl_input_vtx_vec_addr[2];
            case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_3: return dev->r200.tcl_input_vtx_vec_addr[3];
            case R200_SE_TCL_LIGHT_MODEL_CTL_0:       return dev->r200.tcl_light_model_ctl[0];
            case R200_SE_TCL_LIGHT_MODEL_CTL_1:       return dev->r200.tcl_light_model_ctl[1];
            case R200_SE_TCL_PER_LIGHT_CTL_0:         return dev->r200.tcl_per_light_ctl[0];
            case R200_SE_TCL_PER_LIGHT_CTL_1:         return dev->r200.tcl_per_light_ctl[1];
            case R200_SE_TCL_PER_LIGHT_CTL_2:         return dev->r200.tcl_per_light_ctl[2];
            case R200_SE_TCL_PER_LIGHT_CTL_3:         return dev->r200.tcl_per_light_ctl[3];
            case R200_SE_TCL_TEX_PROC_CTL_0:          return dev->r200.tcl_tex_proc_ctl[0];
            case R200_SE_TCL_TEX_PROC_CTL_1:          return dev->r200.tcl_tex_proc_ctl[1];
            case R200_SE_TCL_TEX_PROC_CTL_2:          return dev->r200.tcl_tex_proc_ctl[2];
            case R200_SE_TCL_TEX_PROC_CTL_3:          return dev->r200.tcl_tex_proc_ctl[3];
            case R200_SE_TC_TEX_CYL_WRAP_CTL:         return dev->r200.tc_tex_cyl_wrap_ctl;
            case R200_SE_TCL_UCP_VERT_BLEND_CTL:      return dev->r200.tcl_ucp_vert_blend_ctl;
            case R200_SE_TCL_POINT_SPRITE_CNTL:       return dev->r200.tcl_point_sprite_cntl;
            case R200_VAP_PVS_CNTL_1:                 return dev->r200.vap_pvs_cntl_1;
            case R200_VAP_PVS_CNTL_2:                 return dev->r200.vap_pvs_cntl_2;
            case R200_RE_POINTSIZE:                   return dev->r200.re_pointsize;
            case R200_RE_AUX_SCISSOR_CNTL:            return dev->r200.re_aux_scissor_cntl;
            case R200_PP_CNTL_X:                      return dev->r200.pp_cntl_x;
            case R200_PP_TRI_PERF:                    return dev->r200.pp_tri_perf;
            case R200_PP_PERF_CNTL:                   return dev->r200.pp_perf_cntl;
            case R200_PP_TAM_DEBUG3:                  return dev->r200.pp_tam_debug3;
            case R200_RB3D_BLENDCOLOR:                return dev->r200.rb3d_blendcolor;
            case R200_RB3D_ABLENDCNTL:                return dev->r200.rb3d_ablendcntl;
            case R200_RB3D_CBLENDCNTL:                return dev->r200.rb3d_cblendcntl;
            default:
                break;
        }
        if (addr >= R200_PP_TXFILTER_0 && addr <= R200_PP_TXMULTI_CTL_5) {
            uint32_t off  = addr - R200_PP_TXFILTER_0;
            uint32_t unit = off >> 5;
            uint32_t sub  = off & 0x1fu;
            if (unit < 6u) {
                switch (sub) {
                    case 0x00: return dev->r200.tex[unit].filter;
                    case 0x04: return dev->r200.tex[unit].format;
                    case 0x08: return dev->r200.tex[unit].format_x;
                    case 0x0c: return dev->r200.tex[unit].size;
                    case 0x10: return dev->r200.tex[unit].pitch;
                    case 0x14: return dev->r200.tex[unit].border_color;
                    case 0x18: return dev->r200.tex[unit].cubic_faces;
                    case 0x1c: return dev->r200.tex[unit].multi_ctl;
                }
            }
        }
        if (addr >= R200_PP_TXOFFSET_0 && addr <= R200_PP_CUBIC_OFFSET_F5_5) {
            uint32_t off  = addr - R200_PP_TXOFFSET_0;
            uint32_t unit = off / 0x18u;
            uint32_t sub  = off % 0x18u;
            if (unit < 6u) {
                if (sub == 0u)
                    return dev->r200.tex[unit].offset;
                return dev->r200.tex[unit].cubic_offset[(sub >> 2) - 1u];
            }
        }
        if (addr >= R200_PP_TFACTOR_0 && addr <= R200_PP_TFACTOR_7)
            return dev->r200.tfactor[(addr - R200_PP_TFACTOR_0) >> 2];
        if (addr >= R200_PP_TXCBLEND_0 && addr <= R200_PP_TXABLEND2_15) {
            uint32_t off = addr - R200_PP_TXCBLEND_0;
            uint32_t st  = off >> 4;
            switch (off & 0x0fu) {
                case 0x00: return dev->r200.stage[st].cblend;
                case 0x04: return dev->r200.stage[st].cblend2;
                case 0x08: return dev->r200.stage[st].ablend;
                case 0x0c: return dev->r200.stage[st].ablend2;
            }
        }
        if (addr >= R200_VAP_PROG_STREAM_CNTL_0 && addr <= R200_VAP_PROG_STREAM_CNTL_7)
            return dev->r200.vap_prog_stream_cntl[(addr - R200_VAP_PROG_STREAM_CNTL_0) >> 2];
        if (addr >= R200_VAP_PROG_STREAM_CNTL_EXT_0 && addr <= R200_VAP_PROG_STREAM_CNTL_EXT_7)
            return dev->r200.vap_prog_stream_cntl_ext[(addr - R200_VAP_PROG_STREAM_CNTL_EXT_0) >> 2];
    }

    switch (addr) {
        case RADEON_PP_MISC:             return dev->r3d.pp_misc;
        case RADEON_PP_FOG_COLOR:        return dev->r3d.pp_fog_color;
        case RADEON_RE_SOLID_COLOR:      return dev->r3d.re_solid_color;
        case RADEON_RB3D_BLENDCNTL:      return dev->r3d.rb3d_blendcntl;
        case RADEON_RB3D_DEPTHOFFSET:    return dev->r3d.rb3d_depthoffset;
        case RADEON_RB3D_DEPTHPITCH:     return dev->r3d.rb3d_depthpitch;
        case RADEON_RB3D_ZSTENCILCNTL:   return dev->r3d.rb3d_zstencilcntl;
        case RADEON_RB3D_DEPTHXY_OFFSET: return dev->r3d.rb3d_depthxy_offset;
        case RADEON_RB3D_CLRCMP_CNTL:    return dev->r3d.rb3d_clrcmp_cntl;
        case RADEON_PP_CNTL:             return dev->r3d.pp_cntl;
        case RADEON_RB3D_CNTL:           return dev->r3d.rb3d_cntl;
        case RADEON_RB3D_COLOROFFSET:    return dev->r3d.rb3d_coloroffset;
        case RADEON_RE_WIDTH_HEIGHT:     return dev->r3d.re_width_height;
        case RADEON_RB3D_COLORPITCH:     return dev->r3d.rb3d_colorpitch;
        case RADEON_SE_CNTL:             return dev->r3d.se_cntl;
        case RADEON_SE_COORD_FMT:        return dev->r3d.se_coord_fmt;
        case RADEON_RE_LINE_PATTERN:     return dev->r3d.re_line_pattern;
        case RADEON_RE_LINE_STATE:       return dev->r3d.re_line_state;
        case RADEON_RE_SCISSOR_TL_0:     return dev->r3d.re_scissor_tl;
        case RADEON_RE_SCISSOR_BR_0:     return dev->r3d.re_scissor_br;
        case RADEON_PP_LUM_MATRIX:       return dev->r3d.pp_lum_matrix;
        case RADEON_PP_ROT_MATRIX_0:     return dev->r3d.pp_rot_matrix[0];
        case RADEON_PP_ROT_MATRIX_1:     return dev->r3d.pp_rot_matrix[1];
        case RADEON_PP_CHROMA_KEY_0:     return dev->r3d.pp_chroma_key[0];
        case RADEON_PP_CHROMA_MASK_0:    return dev->r3d.pp_chroma_mask[0];
        case RADEON_PP_FOG_TABLE_INDEX:
        case RADEON_FOG_TABLE_INDEX:     return dev->r3d.fog_table_idx & 0xffu;
        case RADEON_PP_FOG_TABLE_DATA:
        case RADEON_FOG_TABLE_DATA: {
            uint32_t idx = dev->r3d.fog_table_idx & 0xffu;
            return (dev->r3d.fog_table[idx >> 2] >> ((idx & 3u) * 8u)) & 0xffu;
        }
        case RADEON_RB3D_STENCILREFMASK: return dev->r3d.rb3d_stencilrefmask;
        case RADEON_RB3D_ROPCNTL:        return dev->r3d.rb3d_ropcntl;
        case RADEON_RB3D_PLANEMASK:      return dev->r3d.rb3d_planemask;
        case RADEON_SE_VPORT_XSCALE:     return dev->r3d.se_vport_xscale;
        case RADEON_SE_VPORT_XOFFSET:    return dev->r3d.se_vport_xoffset;
        case RADEON_SE_VPORT_YSCALE:     return dev->r3d.se_vport_yscale;
        case RADEON_SE_VPORT_YOFFSET:    return dev->r3d.se_vport_yoffset;
        case RADEON_SE_VPORT_ZSCALE:     return dev->r3d.se_vport_zscale;
        case RADEON_SE_VPORT_ZOFFSET:    return dev->r3d.se_vport_zoffset;
        case RADEON_SE_ZBIAS_FACTOR:     return dev->r3d.se_zbias_factor;
        case RADEON_SE_ZBIAS_CONSTANT:   return dev->r3d.se_zbias_constant;
        case RADEON_SE_LINE_WIDTH:       return dev->r3d.se_line_width;
        case RADEON_SE_FOG_W_SCALE:      return dev->r3d.se_fog_w_scale;
        case RADEON_SE_FOG_W_OFFSET:     return dev->r3d.se_fog_w_offset;
        case RADEON_SE_VTX_FMT:          return dev->r3d.se_vtx_fmt;
        case RADEON_SE_VF_CNTL:          return dev->r3d.se_vf_cntl;
        case RADEON_SE_TCL_VECTOR_INDX_REG: return dev->r3d.tcl_vec_indx;
        case RADEON_SE_TCL_SCALAR_INDX_REG: return dev->r3d.tcl_scl_indx;
        case RADEON_SE_TCL_SHININESS:       return r100_f32_to_u32(dev->r3d.tcl_shininess);
        case RADEON_SE_TCL_OUTPUT_VTX_FMT:  return dev->r3d.tcl_output_vtx_fmt;
        case RADEON_SE_TCL_OUTPUT_VTX_SEL:  return dev->r3d.tcl_output_vtx_sel;
        case RADEON_SE_TCL_MATRIX_SELECT_0: return dev->r3d.tcl_matrix_select[0];
        case RADEON_SE_TCL_MATRIX_SELECT_1: return dev->r3d.tcl_matrix_select[1];
        case RADEON_SE_TCL_UCP_VERT_BLEND_CTL: return dev->r3d.tcl_ucp_vert_blend_ctl;
        case RADEON_SE_TCL_TEXTURE_PROC_CTL:   return dev->r3d.tcl_texture_proc_ctl;
        case RADEON_SE_TCL_LIGHT_MODEL_CTL:    return dev->r3d.tcl_light_model_ctl;
        case RADEON_SE_TCL_PER_LIGHT_CTL_0:    return dev->r3d.tcl_per_light_ctl[0];
        case RADEON_SE_TCL_PER_LIGHT_CTL_1:    return dev->r3d.tcl_per_light_ctl[1];
        case RADEON_SE_TCL_PER_LIGHT_CTL_2:    return dev->r3d.tcl_per_light_ctl[2];
        case RADEON_SE_TCL_PER_LIGHT_CTL_3:    return dev->r3d.tcl_per_light_ctl[3];
        case RADEON_RE_TOP_LEFT:            return dev->r3d.re_top_left;
        case RADEON_RE_MISC:                return dev->r3d.re_misc;
        case RADEON_RE_POINTSIZE:           return dev->r3d.re_pointsize;
        case 0x2694:                        return 0; /* RE/SE status */
        default:
            break;
    }

    if (addr >= RADEON_PP_TXFILTER_0 && addr <= RADEON_PP_TFACTOR_2) {
        uint32_t off  = addr - RADEON_PP_TXFILTER_0;
        uint32_t unit = off / 0x18u;
        uint32_t sub  = off % 0x18u;
        if (unit < 3u) {
            if (dev->is_r200) {
                switch (sub) {
                    case 0x00: return dev->r200.tex[unit].filter;
                    case 0x04: return dev->r200.tex[unit].format;
                    case 0x08: return dev->r200.tex[unit].offset;
                    case 0x0c: return dev->r3d.tex[unit].cblend;
                    case 0x10: return dev->r3d.tex[unit].ablend;
                    case 0x14: return dev->r200.tfactor[unit];
                }
            }
            switch (sub) {
                case 0x00: return dev->r3d.tex[unit].filter;
                case 0x04: return dev->r3d.tex[unit].format;
                case 0x08: return dev->r3d.tex[unit].offset;
                case 0x0c: return dev->r3d.tex[unit].cblend;
                case 0x10: return dev->r3d.tex[unit].ablend;
                case 0x14: return dev->r3d.tex[unit].tfactor;
            }
        }
    }

    if (addr >= RADEON_PP_TEX_SIZE_0 && addr <= RADEON_PP_TEX_PITCH_2) {
        uint32_t off  = addr - RADEON_PP_TEX_SIZE_0;
        uint32_t unit = off >> 3;
        if (unit < 3u) {
            if (dev->is_r200)
                return (off & 4u) ? dev->r200.tex[unit].pitch : dev->r200.tex[unit].size;
            return (off & 4u) ? dev->r3d.tex[unit].tex_pitch : dev->r3d.tex[unit].tex_size;
        }
    }

    if (addr >= RADEON_PP_BORDER_COLOR_0 && addr <= RADEON_PP_BORDER_COLOR_2) {
        uint32_t unit = (addr - RADEON_PP_BORDER_COLOR_0) >> 2;
        return dev->is_r200 ? dev->r200.tex[unit].border_color : dev->r3d.tex[unit].border_color;
    }

    if (addr >= RADEON_PP_CUBIC_FACES_0 && addr <= RADEON_PP_CUBIC_FACES_2) {
        uint32_t unit = (addr - RADEON_PP_CUBIC_FACES_0) >> 2;
        return dev->is_r200 ? dev->r200.tex[unit].cubic_faces : dev->r3d.tex[unit].cubic_faces;
    }

    *handled = 0;
    return 0;
}

int
radeon_3d_write(radeon_t *dev, uint32_t addr, uint32_t val)
{
#define SET_UBO(field, v) do { if ((field) != (v)) { (field) = (v); dev->r3d.ubo_gen++; } } while (0)
    if (dev->is_r200) {
        if (addr >= RADEON_R200_LUT_BASE && addr < RADEON_R200_LUT_END) {
            uint32_t desc = radeon_r200_reg_lut[(addr - RADEON_R200_LUT_BASE) >> 2];
            if (desc > RADEON_R200_LUT_NOOP) {
                uint32_t *p   = (uint32_t *) ((uint8_t *) dev + (desc & RADEON_R200_LUT_OFF_MASK));
                uint32_t  old = *p;
                *p            = val;
                dev->r3d.ubo_gen += (desc >> 31) & (uint32_t) (old != val);
                return 1;
            }
            if (desc == RADEON_R200_LUT_NOOP)
                return 1;
        }
        /* Slow path for side-effect, dual-write, immediate-vertex, or TCL vector/scalar data regs. */
        switch (addr >> 8) {
            case 0x2cu:
                if (addr <= R200_PP_TXMULTI_CTL_5) {
                    uint32_t off  = addr - R200_PP_TXFILTER_0;
                    uint32_t unit = off >> 5;
                    if (unit < 6u) {
                        switch (off & 0x1fu) {
                            case 0x00: SET_UBO(dev->r200.tex[unit].filter, val); return 1;
                            case 0x04: SET_UBO(dev->r200.tex[unit].format, val); return 1;
                            case 0x08: SET_UBO(dev->r200.tex[unit].format_x, val); return 1;
                            case 0x0c: dev->r200.tex[unit].size         = val; return 1;
                            case 0x10: dev->r200.tex[unit].pitch        = val; return 1;
                            case 0x14: dev->r200.tex[unit].border_color = val; return 1;
                            case 0x18: dev->r200.tex[unit].cubic_faces  = val; return 1;
                            case 0x1c: SET_UBO(dev->r200.tex[unit].multi_ctl, val); return 1;
                        }
                    }
                }
                break;
            case 0x2du:
                if (addr <= R200_PP_CUBIC_OFFSET_F5_5) {
                    uint32_t off  = addr - R200_PP_TXOFFSET_0;
                    uint32_t unit = (off * 0xaaabu) >> 20; /* exact off / 24 for off < 256 */
                    uint32_t sub  = off - unit * 0x18u;
                    if (unit < 6u) {
                        if (sub == 0u)
                            dev->r200.tex[unit].offset = val;
                        else
                            dev->r200.tex[unit].cubic_offset[(sub >> 2) - 1u] = val;
                        return 1;
                    }
                }
                break;
            case 0x2eu:
                if (addr >= R200_PP_TFACTOR_0 && addr <= R200_PP_TFACTOR_7) {
                    SET_UBO(dev->r200.tfactor[(addr - R200_PP_TFACTOR_0) >> 2], val);
                    return 1;
                }
                break;
            case 0x2fu: {
                uint32_t off = addr - R200_PP_TXCBLEND_0;
                uint32_t st  = off >> 4;
                switch (off & 0x0fu) {
                    case 0x00: SET_UBO(dev->r200.stage[st].cblend, val); return 1;
                    case 0x04: SET_UBO(dev->r200.stage[st].cblend2, val); return 1;
                    case 0x08: SET_UBO(dev->r200.stage[st].ablend, val); return 1;
                    case 0x0c: SET_UBO(dev->r200.stage[st].ablend2, val); return 1;
                }
                return 1;
            }
            case 0x20u:
                if (addr >= R200_SE_VTX_AOS_ATTR01 && addr <= R200_SE_VTX_AOS_ADDR11) {
                    uint32_t off = addr - R200_SE_VTX_AOS_ATTR01;
                    uint32_t grp = (off * 0xaaabu) >> 19; /* exact off / 12 for off < 256 */
                    uint32_t sub = off - grp * 12u;
                    uint32_t i0  = grp * 2u;
                    if (i0 + 1u < 16u) {
                        if (sub == 0u) {
                            dev->r3d.vb_arrays[i0].asize       = val & 0xffu;
                            dev->r3d.vb_arrays[i0].stride      = (val >> 8) & 0xffu;
                            dev->r3d.vb_arrays[i0 + 1u].asize  = (val >> 16) & 0xffu;
                            dev->r3d.vb_arrays[i0 + 1u].stride = (val >> 24) & 0xffu;
                        } else if (sub == 4u) {
                            dev->r3d.vb_arrays[i0].addr = val;
                        } else if (sub == 8u) {
                            dev->r3d.vb_arrays[i0 + 1u].addr = val;
                        }
                    }
                    return 1;
                }
                switch (addr) {
                    case R200_SE_VAP_CNTL:             SET_UBO(dev->r200.se_vap_cntl, val); return 1;
                    case R200_SE_VTX_FMT_0:            SET_UBO(dev->r200.se_vtx_fmt_0, val); return 1;
                    case R200_SE_VTX_FMT_1:            SET_UBO(dev->r200.se_vtx_fmt_1, val); return 1;
                    case R200_SE_VTE_CNTL:             SET_UBO(dev->r200.se_vte_cntl, val); return 1;
                    case R200_SE_VTX_NUM_ARRAYS:       dev->r3d.num_vb_arrays = ((val & 0x1fu) <= 16u) ? (val & 0x1fu) : 16u; return 1;
                    case R200_SE_VF_MAX_VTX_INDX:      dev->r200.se_vf_max_vtx_indx = val; return 1;
                    case R200_SE_VF_MIN_VTX_INDX:      dev->r200.se_vf_min_vtx_indx = val; return 1;
                    case R200_SE_VTX_STATE_CNTL:       SET_UBO(dev->r200.se_vtx_state_cntl, val); return 1;
                    default:                           break;
                }
                break;
            case 0x21u:
                if (addr >= R200_VAP_PROG_STREAM_CNTL_0 && addr <= R200_VAP_PROG_STREAM_CNTL_7) {
                    dev->r200.vap_prog_stream_cntl[(addr - R200_VAP_PROG_STREAM_CNTL_0) >> 2] = val;
                    return 1;
                }
                if (addr >= R200_VAP_PROG_STREAM_CNTL_EXT_0 && addr <= R200_VAP_PROG_STREAM_CNTL_EXT_7) {
                    dev->r200.vap_prog_stream_cntl_ext[(addr - R200_VAP_PROG_STREAM_CNTL_EXT_0) >> 2] = val;
                    return 1;
                }
                if (addr >= R200_SE_VTX_AOS_ATTR01 && addr <= R200_SE_VTX_AOS_ADDR11) {
                    uint32_t off = addr - R200_SE_VTX_AOS_ATTR01;
                    uint32_t grp = (off * 0xaaabu) >> 19;
                    uint32_t sub = off - grp * 12u;
                    uint32_t i0  = grp * 2u;
                    if (i0 + 1u < 16u) {
                        if (sub == 0u) {
                            dev->r3d.vb_arrays[i0].asize       = val & 0xffu;
                            dev->r3d.vb_arrays[i0].stride      = (val >> 8) & 0xffu;
                            dev->r3d.vb_arrays[i0 + 1u].asize  = (val >> 16) & 0xffu;
                            dev->r3d.vb_arrays[i0 + 1u].stride = (val >> 24) & 0xffu;
                        } else if (sub == 4u) {
                            dev->r3d.vb_arrays[i0].addr = val;
                        } else if (sub == 8u) {
                            dev->r3d.vb_arrays[i0 + 1u].addr = val;
                        }
                    }
                    return 1;
                }
                switch (addr) {
                    case R200_SE_TCL_OUTPUT_VTX_FMT_0: dev->r200.se_tcl_output_vtx_fmt_0 = val; return 1;
                    case R200_SE_TCL_OUTPUT_VTX_FMT_1: dev->r200.se_tcl_output_vtx_fmt_1 = val; return 1;
                    case R200_VAP_VSM_VTX_ASSM:        dev->r200.vap_vsm_vtx_assm = val; return 1;
                    case R200_VAP_PSC_SGN_NORM_CNTL:   dev->r200.vap_psc_sgn_norm_cntl = val; return 1;
                    case R200_VAP_PVS_STATE_FLUSH_REG: return 1;
                    default:                           break;
                }
                break;
            case 0x22u:
                switch (addr) {
                    case RADEON_SE_TCL_VECTOR_INDX_REG:
                        dev->r200.tcl_vec_indx = val;
                        dev->r200.tcl_vec_comp = 0;
                        return 1;
                    case RADEON_SE_TCL_VECTOR_DATA_REG: {
                        uint32_t idx    = dev->r200.tcl_vec_indx & 0x1ffu;
                        uint32_t stride = (dev->r200.tcl_vec_indx >> 16) & 0xffu;
                        uint32_t comp   = dev->r200.tcl_vec_comp & 3u;
                        if (idx < R200_VS_VEC_COUNT) {
                            if (dev->r200.tcl_vec[idx][comp] != val) {
                                dev->r200.tcl_vec[idx][comp] = val;
                                dev->r3d.ubo_gen++;
                                if ((idx >= 0x80u && idx < 0xc0u) || (idx >= 0x180u && idx < 0x1c0u))
                                    dev->r3d.pvs_code_gen++;
                            }
                        }
                        dev->r200.tcl_vec_comp++;
                        if (dev->r200.tcl_vec_comp >= 4u) {
                            dev->r200.tcl_vec_comp = 0;
                            idx                    = (idx + stride) & 0x1ffu;
                            dev->r200.tcl_vec_indx = (dev->r200.tcl_vec_indx & ~0x1ffu) | idx;
                        }
                        return 1;
                    }
                    case RADEON_SE_TCL_SCALAR_INDX_REG:
                        dev->r200.tcl_scl_indx = val;
                        return 1;
                    case RADEON_SE_TCL_SCALAR_DATA_REG: {
                        uint32_t idx    = dev->r200.tcl_scl_indx & 0x1ffu;
                        uint32_t stride = (dev->r200.tcl_scl_indx >> 16) & 0xffu;
                        if (idx < R200_SS_SCL_COUNT) {
                            float f = r100_u32_to_f32(val);
                            SET_UBO(dev->r200.tcl_scl[idx], f);
                        }
                        idx                    = (idx + stride) & 0x1ffu;
                        dev->r200.tcl_scl_indx = (dev->r200.tcl_scl_indx & ~0x1ffu) | idx;
                        return 1;
                    }
                    case R200_SE_TCL_MATRIX_SEL_0:            SET_UBO(dev->r200.tcl_matrix_sel[0], val); return 1;
                    case R200_SE_TCL_MATRIX_SEL_1:            SET_UBO(dev->r200.tcl_matrix_sel[1], val); return 1;
                    case R200_SE_TCL_MATRIX_SEL_2:            SET_UBO(dev->r200.tcl_matrix_sel[2], val); return 1;
                    case R200_SE_TCL_MATRIX_SEL_3:            SET_UBO(dev->r200.tcl_matrix_sel[3], val); return 1;
                    case R200_SE_TCL_MATRIX_SEL_4:            SET_UBO(dev->r200.tcl_matrix_sel[4], val); return 1;
                    case R200_SE_TCL_OUTPUT_VTX_COMP_SEL:     SET_UBO(dev->r200.tcl_output_vtx_comp_sel, val); return 1;
                    case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_0: SET_UBO(dev->r200.tcl_input_vtx_vec_addr[0], val); return 1;
                    case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_1: SET_UBO(dev->r200.tcl_input_vtx_vec_addr[1], val); return 1;
                    case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_2: SET_UBO(dev->r200.tcl_input_vtx_vec_addr[2], val); return 1;
                    case R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_3: SET_UBO(dev->r200.tcl_input_vtx_vec_addr[3], val); return 1;
                    case R200_SE_TCL_LIGHT_MODEL_CTL_0:       SET_UBO(dev->r200.tcl_light_model_ctl[0], val); return 1;
                    case R200_SE_TCL_LIGHT_MODEL_CTL_1:       SET_UBO(dev->r200.tcl_light_model_ctl[1], val); return 1;
                    case R200_SE_TCL_PER_LIGHT_CTL_0:         SET_UBO(dev->r200.tcl_per_light_ctl[0], val); return 1;
                    case R200_SE_TCL_PER_LIGHT_CTL_1:         SET_UBO(dev->r200.tcl_per_light_ctl[1], val); return 1;
                    case R200_SE_TCL_PER_LIGHT_CTL_2:         SET_UBO(dev->r200.tcl_per_light_ctl[2], val); return 1;
                    case R200_SE_TCL_PER_LIGHT_CTL_3:         SET_UBO(dev->r200.tcl_per_light_ctl[3], val); return 1;
                    case R200_SE_TCL_TEX_PROC_CTL_0:          SET_UBO(dev->r200.tcl_tex_proc_ctl[0], val); return 1;
                    case R200_SE_TCL_TEX_PROC_CTL_1:          SET_UBO(dev->r200.tcl_tex_proc_ctl[1], val); return 1;
                    case R200_SE_TCL_TEX_PROC_CTL_2:          SET_UBO(dev->r200.tcl_tex_proc_ctl[2], val); return 1;
                    case R200_SE_TCL_TEX_PROC_CTL_3:          SET_UBO(dev->r200.tcl_tex_proc_ctl[3], val); return 1;
                    case R200_SE_TC_TEX_CYL_WRAP_CTL:         dev->r200.tc_tex_cyl_wrap_ctl = val; return 1;
                    case R200_SE_TCL_UCP_VERT_BLEND_CTL:      SET_UBO(dev->r200.tcl_ucp_vert_blend_ctl, val); return 1;
                    case R200_SE_TCL_POINT_SPRITE_CNTL:       SET_UBO(dev->r200.tcl_point_sprite_cntl, val); return 1;
                    case R200_VAP_PVS_CNTL_1:                 SET_UBO(dev->r200.vap_pvs_cntl_1, val); return 1;
                    case R200_VAP_PVS_CNTL_2:                 SET_UBO(dev->r200.vap_pvs_cntl_2, val); return 1;
                    default:                                  break;
                }
                break;
            case 0x23u:
            case 0x24u:
                if (addr <= 0x249cu) {
                    r200_imm_write(dev, addr, val);
                    return 1;
                }
                break;
            case 0x26u:
                if (addr == 0x2660u || addr == 0x2680u)
                    return 1;
                switch (addr) {
                    case R200_RE_POINTSIZE:          SET_UBO(dev->r200.re_pointsize, val); return 1;
                    case R200_RE_AUX_SCISSOR_CNTL:   dev->r200.re_aux_scissor_cntl = val; return 1;
                    default:                         break;
                }
                break;
            case 0x32u:
                if (addr == 0x3260u)
                    return 1;
                switch (addr) {
                    case R200_RB3D_BLENDCOLOR:       dev->r200.rb3d_blendcolor = val; return 1;
                    case R200_RB3D_ABLENDCNTL:       dev->r200.rb3d_ablendcntl = val; return 1;
                    case R200_RB3D_CBLENDCNTL:       dev->r200.rb3d_cblendcntl = val; dev->r3d.rb3d_blendcntl = val; return 1;
                    default:                         break;
                }
                break;
            case 0x1cu:
            case 0x1du:
            case 0x1eu:
                switch (addr) {
                    case R200_RE_CNTL:               SET_UBO(dev->r200.re_cntl, val); return 1;
                    case R200_RE_SCISSOR_TL_0:       dev->r200.re_scissor_tl[0] = val; dev->r3d.re_scissor_tl = val; return 1;
                    case R200_RE_SCISSOR_BR_0:       dev->r200.re_scissor_br[0] = val; dev->r3d.re_scissor_br = val; return 1;
                    case R200_RE_SCISSOR_TL_1:       dev->r200.re_scissor_tl[1] = val; return 1;
                    case R200_RE_SCISSOR_BR_1:       dev->r200.re_scissor_br[1] = val; return 1;
                    case R200_RE_SCISSOR_TL_2:       dev->r200.re_scissor_tl[2] = val; return 1;
                    case R200_RE_SCISSOR_BR_2:       dev->r200.re_scissor_br[2] = val; return 1;
                    case R200_RB3D_DEPTHXY_OFFSET:   dev->r3d.rb3d_depthxy_offset = val; return 1;
                    case R200_PP_CNTL_X:             SET_UBO(dev->r200.pp_cntl_x, val); return 1;
                    case R200_PP_TRI_PERF:           dev->r200.pp_tri_perf = val; return 1;
                    case R200_PP_PERF_CNTL:          dev->r200.pp_perf_cntl = val; return 1;
                    case R200_PP_TAM_DEBUG3:         dev->r200.pp_tam_debug3 = val; return 1;
                    case R200_RB3D_BLENDCOLOR:       dev->r200.rb3d_blendcolor = val; return 1;
                    case R200_RB3D_ABLENDCNTL:       dev->r200.rb3d_ablendcntl = val; return 1;
                    case R200_RB3D_CBLENDCNTL:       dev->r200.rb3d_cblendcntl = val; dev->r3d.rb3d_blendcntl = val; return 1;
                    default:                         break;
                }
                break;
            default:
                /* Fallback for any R200 register outside the pages above. */
                switch (addr) {
                    case R200_RE_CNTL:               SET_UBO(dev->r200.re_cntl, val); return 1;
                    case R200_RE_SCISSOR_TL_0:       dev->r200.re_scissor_tl[0] = val; dev->r3d.re_scissor_tl = val; return 1;
                    case R200_RE_SCISSOR_BR_0:       dev->r200.re_scissor_br[0] = val; dev->r3d.re_scissor_br = val; return 1;
                    case R200_RE_SCISSOR_TL_1:       dev->r200.re_scissor_tl[1] = val; return 1;
                    case R200_RE_SCISSOR_BR_1:       dev->r200.re_scissor_br[1] = val; return 1;
                    case R200_RE_SCISSOR_TL_2:       dev->r200.re_scissor_tl[2] = val; return 1;
                    case R200_RE_SCISSOR_BR_2:       dev->r200.re_scissor_br[2] = val; return 1;
                    case R200_RB3D_DEPTHXY_OFFSET:   dev->r3d.rb3d_depthxy_offset = val; return 1;
                    case R200_RE_POINTSIZE:          SET_UBO(dev->r200.re_pointsize, val); return 1;
                    case R200_RE_AUX_SCISSOR_CNTL:   dev->r200.re_aux_scissor_cntl = val; return 1;
                    case R200_PP_CNTL_X:             SET_UBO(dev->r200.pp_cntl_x, val); return 1;
                    case R200_PP_TRI_PERF:           dev->r200.pp_tri_perf = val; return 1;
                    case R200_PP_PERF_CNTL:          dev->r200.pp_perf_cntl = val; return 1;
                    case R200_PP_TAM_DEBUG3:         dev->r200.pp_tam_debug3 = val; return 1;
                    case R200_RB3D_BLENDCOLOR:       dev->r200.rb3d_blendcolor = val; return 1;
                    case R200_RB3D_ABLENDCNTL:       dev->r200.rb3d_ablendcntl = val; return 1;
                    case R200_RB3D_CBLENDCNTL:       dev->r200.rb3d_cblendcntl = val; dev->r3d.rb3d_blendcntl = val; return 1;
                    default:                         break;
                }
                break;
        }
    }

    /* Hot path: texture unit registers (0x1c54 - 0x1c98) & sizes/pitches (0x1d04 - 0x1d18)
       are written on nearly every material change; check before the large 3D switch.
       On R200 silicon, legacy R100 TU0..2 filter/format/offset/size/pitch/border/cubic
       addresses are direct hardware aliases of R200 TU0..2 (used by Catalyst 6.2). */
    if (addr >= RADEON_PP_TXFILTER_0 && addr <= RADEON_PP_TFACTOR_2) {
        uint32_t off  = addr - RADEON_PP_TXFILTER_0;
        uint32_t unit = (off >= 0x30u) ? 2u : ((off >= 0x18u) ? 1u : 0u);
        uint32_t sub  = off - unit * 0x18u;
        if (dev->is_r200) {
            switch (sub) {
                case 0x00: SET_UBO(dev->r200.tex[unit].filter, val); return 1;
                case 0x04: SET_UBO(dev->r200.tex[unit].format, val); return 1;
                case 0x08: dev->r200.tex[unit].offset = val; return 1;
                case 0x0c: dev->r3d.tex[unit].cblend  = val; return 1;
                case 0x10: dev->r3d.tex[unit].ablend  = val; return 1;
                case 0x14: SET_UBO(dev->r200.tfactor[unit], val); return 1;
            }
        }
        switch (sub) {
            case 0x00: dev->r3d.tex[unit].filter  = val; return 1;
            case 0x04: SET_UBO(dev->r3d.tex[unit].format, val); return 1;
            case 0x08: dev->r3d.tex[unit].offset  = val; return 1;
            case 0x0c: SET_UBO(dev->r3d.tex[unit].cblend, val); return 1;
            case 0x10: SET_UBO(dev->r3d.tex[unit].ablend, val); return 1;
            case 0x14: SET_UBO(dev->r3d.tex[unit].tfactor, val); return 1;
        }
    }
    if (addr >= RADEON_PP_TEX_SIZE_0 && addr <= RADEON_PP_TEX_PITCH_2) {
        uint32_t off  = addr - RADEON_PP_TEX_SIZE_0;
        uint32_t unit = off >> 3;
        if (unit < 3u) {
            if (dev->is_r200) {
                if (off & 4u)
                    dev->r200.tex[unit].pitch = val;
                else
                    dev->r200.tex[unit].size = val;
            } else {
                if (off & 4u)
                    dev->r3d.tex[unit].tex_pitch = val;
                else
                    dev->r3d.tex[unit].tex_size = val;
            }
            return 1;
        }
    }

    switch (addr) {
        case RADEON_PP_MISC:             SET_UBO(dev->r3d.pp_misc, val); return 1;
        case RADEON_PP_FOG_COLOR:        SET_UBO(dev->r3d.pp_fog_color, val); return 1;
        case RADEON_RE_SOLID_COLOR:      SET_UBO(dev->r3d.re_solid_color, val); return 1;
        case RADEON_RB3D_BLENDCNTL:
            dev->r3d.rb3d_blendcntl = val;
            if (dev->is_r200)
                dev->r200.rb3d_cblendcntl = val;
            return 1;
        case RADEON_RB3D_DEPTHOFFSET:
            if (dev->r3d.rb3d_depthoffset != val) {
                radeon_3d_flush(dev);
                dev->r3d.rb3d_depthoffset = val;
                radeon_3d_update_rt_bounds(dev);
            }
            return 1;
        case RADEON_RB3D_DEPTHPITCH:
            if (dev->r3d.rb3d_depthpitch != val) {
                radeon_3d_flush(dev);
                dev->r3d.rb3d_depthpitch = val;
                radeon_3d_update_rt_bounds(dev);
            }
            return 1;
        case RADEON_RB3D_ZSTENCILCNTL: {
            uint32_t prev = dev->r3d.rb3d_zstencilcntl;
            dev->r3d.rb3d_zstencilcntl = val;
            if ((prev & RADEON_DEPTH_FORMAT_MASK) != (val & RADEON_DEPTH_FORMAT_MASK))
                radeon_3d_update_rt_bounds(dev);
            return 1;
        }
        case RADEON_RB3D_DEPTHXY_OFFSET: dev->r3d.rb3d_depthxy_offset = val; return 1;
        case RADEON_RB3D_CLRCMP_CNTL:    dev->r3d.rb3d_clrcmp_cntl = val; return 1;
        case RADEON_PP_CNTL:             SET_UBO(dev->r3d.pp_cntl, val); return 1;
        case RADEON_RB3D_CNTL: {
            uint32_t prev = dev->r3d.rb3d_cntl;
            dev->r3d.rb3d_cntl = val;
            uint32_t rt_mask = RADEON_Z_ENABLE | RADEON_STENCIL_ENABLE
                | (0x0fu << RADEON_RB3D_COLOR_FORMAT_SHIFT);
            if ((prev & rt_mask) != (val & rt_mask))
                radeon_3d_update_rt_bounds(dev);
            return 1;
        }
        case RADEON_RB3D_COLOROFFSET:
            if (dev->r3d.rb3d_coloroffset != val) {
                radeon_3d_flush(dev);
                uint32_t old_col = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
                if (old_col)
                    dev->r3d.prev_col_off = old_col;
                dev->r3d.rb3d_coloroffset = val;
                radeon_3d_update_rt_bounds(dev);
            }
            return 1;
        case RADEON_RE_WIDTH_HEIGHT:
            /* RE_WIDTH_HEIGHT is a dynamic hardware viewport clip rect (bottom-right),
               not the RT dimensions; changing it never flushes or reallocates the RT.
               Refresh LFB RT bounds on display-pitched targets so switching from a
               2x vertical FSAA RT (e.g. 1280x2048) back to the 1280x1024 backbuffer
               shrinks col_vram_end instead of triggering spurious readbacks on nearby
               VRAM vertex/index buffers. */
            if (dev->r3d.re_width_height != val) {
                dev->r3d.re_width_height = val;
                uint32_t cp     = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
                uint32_t disp_w = (dev->svga.hdisp >= 320) ? (uint32_t) dev->svga.hdisp : 0u;
                if (disp_w > 0u && cp >= disp_w && cp <= disp_w + 128u)
                    radeon_3d_update_rt_bounds(dev);
            }
            return 1;
        case RADEON_RB3D_COLORPITCH:
            if (dev->r3d.rb3d_colorpitch != val) {
                radeon_3d_flush(dev);
                dev->r3d.rb3d_colorpitch = val;
                radeon_3d_update_rt_bounds(dev);
            }
            return 1;
        case RADEON_SE_CNTL:             SET_UBO(dev->r3d.se_cntl, val); return 1;
        case RADEON_SE_COORD_FMT:        SET_UBO(dev->r3d.se_coord_fmt, val); return 1;
        case 0x1cc8:
        case 0x1ccc:                     return 1; /* RE aux clip/misc */
        case RADEON_RE_LINE_PATTERN:     dev->r3d.re_line_pattern = val; return 1;
        case RADEON_RE_LINE_STATE:       dev->r3d.re_line_state = val; return 1;
        case RADEON_RE_SCISSOR_TL_0:     dev->r3d.re_scissor_tl = val; return 1;
        case RADEON_RE_SCISSOR_BR_0:     dev->r3d.re_scissor_br = val; return 1;
        case RADEON_PP_LUM_MATRIX:       dev->r3d.pp_lum_matrix = val; return 1;
        case RADEON_PP_ROT_MATRIX_0:     dev->r3d.pp_rot_matrix[0] = val; return 1;
        case RADEON_PP_ROT_MATRIX_1:     dev->r3d.pp_rot_matrix[1] = val; return 1;
        case RADEON_PP_CHROMA_KEY_0:     dev->r3d.pp_chroma_key[0] = val; return 1;
        case RADEON_PP_CHROMA_MASK_0:    dev->r3d.pp_chroma_mask[0] = val; return 1;
        case RADEON_PP_FOG_TABLE_INDEX:
        case RADEON_FOG_TABLE_INDEX:     dev->r3d.fog_table_idx = val & 0xffu; return 1;
        case RADEON_PP_FOG_TABLE_DATA:
        case RADEON_FOG_TABLE_DATA: {
            uint32_t idx   = dev->r3d.fog_table_idx & 0xffu;
            uint32_t shift = (idx & 3u) * 8u;
            uint32_t old_w = dev->r3d.fog_table[idx >> 2];
            uint32_t new_w = (old_w & ~(0xffu << shift)) | ((val & 0xffu) << shift);
            if (new_w != old_w) {
                dev->r3d.fog_table[idx >> 2] = new_w;
                dev->r3d.ubo_gen++;
            }
            dev->r3d.fog_table_idx = (idx + 1u) & 0xffu;
            return 1;
        }
        case RADEON_RB3D_STENCILREFMASK: dev->r3d.rb3d_stencilrefmask = val; return 1;
        case RADEON_RB3D_ROPCNTL:        dev->r3d.rb3d_ropcntl = val; return 1;
        case RADEON_RB3D_PLANEMASK:      dev->r3d.rb3d_planemask = val; return 1;
        case RADEON_SE_VPORT_XSCALE:     SET_UBO(dev->r3d.se_vport_xscale, val); return 1;
        case RADEON_SE_VPORT_XOFFSET:    SET_UBO(dev->r3d.se_vport_xoffset, val); return 1;
        case RADEON_SE_VPORT_YSCALE:     SET_UBO(dev->r3d.se_vport_yscale, val); return 1;
        case RADEON_SE_VPORT_YOFFSET:    SET_UBO(dev->r3d.se_vport_yoffset, val); return 1;
        case RADEON_SE_VPORT_ZSCALE:     SET_UBO(dev->r3d.se_vport_zscale, val); return 1;
        case RADEON_SE_VPORT_ZOFFSET:    SET_UBO(dev->r3d.se_vport_zoffset, val); return 1;
        case RADEON_SE_ZBIAS_FACTOR:     dev->r3d.se_zbias_factor = val; return 1;
        case RADEON_SE_ZBIAS_CONSTANT:   dev->r3d.se_zbias_constant = val; return 1;
        case RADEON_SE_LINE_WIDTH:       dev->r3d.se_line_width = val; return 1;
        case RADEON_SE_FOG_W_SCALE:      SET_UBO(dev->r3d.se_fog_w_scale, val); return 1;
        case RADEON_SE_FOG_W_OFFSET:     SET_UBO(dev->r3d.se_fog_w_offset, val); return 1;
        case RADEON_SE_VTX_FMT: {
            uint32_t ubo_mask = RADEON_SE_VTX_FMT_BLND_MASK | RADEON_SE_VTX_FMT_N0
                | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_FPCOLOR;
            if ((dev->r3d.se_vtx_fmt & ubo_mask) != (val & ubo_mask))
                dev->r3d.ubo_gen++;
            dev->r3d.se_vtx_fmt = val;
            return 1;
        }
        case RADEON_SE_VF_CNTL:
            if (dev->is_r200) {
                if (dev->r200_imm.count > 0u)
                    r200_imm_flush(dev);
                dev->r200_imm.vf_cntl = val;
            }
            dev->r3d.se_vf_cntl = val;
            return 1;

        /* Hardware TCL Vector RAM (128 x vec4) */
        case RADEON_SE_TCL_VECTOR_INDX_REG:
            dev->r3d.tcl_vec_indx = val;
            dev->r3d.tcl_vec_comp = 0;
            return 1;
        case RADEON_SE_TCL_VECTOR_DATA_REG: {
            uint32_t idx    = dev->r3d.tcl_vec_indx & 0x7fu;
            uint32_t stride = (dev->r3d.tcl_vec_indx >> 16) & 0xffu;
            uint32_t comp   = dev->r3d.tcl_vec_comp & 3u;
            float    f      = r100_u32_to_f32(val);
            SET_UBO(dev->r3d.tcl_vec[idx][comp], f);
            dev->r3d.tcl_vec_comp++;
            if (dev->r3d.tcl_vec_comp >= 4u) {
                dev->r3d.tcl_vec_comp = 0;
                idx                   = (idx + stride) & 0x7fu;
                dev->r3d.tcl_vec_indx = (dev->r3d.tcl_vec_indx & ~0x7fu) | idx;
            }
            return 1;
        }

        /* Hardware TCL Scalar RAM (64 x float) */
        case RADEON_SE_TCL_SCALAR_INDX_REG:
            dev->r3d.tcl_scl_indx = val;
            return 1;
        case RADEON_SE_TCL_SCALAR_DATA_REG: {
            uint32_t idx    = dev->r3d.tcl_scl_indx & 0x3fu;
            uint32_t stride = (dev->r3d.tcl_scl_indx >> 16) & 0xffu;
            float    f      = r100_u32_to_f32(val);
            SET_UBO(dev->r3d.tcl_scl[idx], f);
            idx                   = (idx + stride) & 0x3fu;
            dev->r3d.tcl_scl_indx = (dev->r3d.tcl_scl_indx & ~0x3fu) | idx;
            return 1;
        }

        case RADEON_SE_TCL_SHININESS:          { float f = r100_u32_to_f32(val); SET_UBO(dev->r3d.tcl_shininess, f); return 1; }
        case RADEON_SE_TCL_OUTPUT_VTX_FMT:     dev->r3d.tcl_output_vtx_fmt = val; return 1;
        case RADEON_SE_TCL_OUTPUT_VTX_SEL:     SET_UBO(dev->r3d.tcl_output_vtx_sel, val); return 1;
        case RADEON_SE_TCL_MATRIX_SELECT_0:    SET_UBO(dev->r3d.tcl_matrix_select[0], val); return 1;
        case RADEON_SE_TCL_MATRIX_SELECT_1:    SET_UBO(dev->r3d.tcl_matrix_select[1], val); return 1;
        case RADEON_SE_TCL_UCP_VERT_BLEND_CTL: SET_UBO(dev->r3d.tcl_ucp_vert_blend_ctl, val); return 1;
        case RADEON_SE_TCL_TEXTURE_PROC_CTL:   SET_UBO(dev->r3d.tcl_texture_proc_ctl, val); return 1;
        case RADEON_SE_TCL_LIGHT_MODEL_CTL:    SET_UBO(dev->r3d.tcl_light_model_ctl, val); return 1;
        case RADEON_SE_TCL_PER_LIGHT_CTL_0:    SET_UBO(dev->r3d.tcl_per_light_ctl[0], val); return 1;
        case RADEON_SE_TCL_PER_LIGHT_CTL_1:    SET_UBO(dev->r3d.tcl_per_light_ctl[1], val); return 1;
        case RADEON_SE_TCL_PER_LIGHT_CTL_2:    SET_UBO(dev->r3d.tcl_per_light_ctl[2], val); return 1;
        case RADEON_SE_TCL_PER_LIGHT_CTL_3:    SET_UBO(dev->r3d.tcl_per_light_ctl[3], val); return 1;

        case RADEON_RE_TOP_LEFT:               dev->r3d.re_top_left = val; return 1;
        case RADEON_RE_MISC:                   dev->r3d.re_misc = val; return 1;
        case RADEON_RE_POINTSIZE:              SET_UBO(dev->r3d.re_pointsize, val); return 1;

        default:
            break;
    }

    /* TCL Material RGBA floats (0x2210 - 0x224c) */
    if (addr >= RADEON_SE_TCL_MATERIAL_EMMISSIVE_RED && addr <= 0x224cu) {
        uint32_t grp  = (addr - RADEON_SE_TCL_MATERIAL_EMMISSIVE_RED) >> 4;
        uint32_t comp = ((addr - RADEON_SE_TCL_MATERIAL_EMMISSIVE_RED) >> 2) & 3u;
        float    f    = r100_u32_to_f32(val);
        if (grp == 0u)      SET_UBO(dev->r3d.tcl_mat_emissive[comp], f);
        else if (grp == 1u) SET_UBO(dev->r3d.tcl_mat_ambient[comp], f);
        else if (grp == 2u) SET_UBO(dev->r3d.tcl_mat_diffuse[comp], f);
        else if (grp == 3u) SET_UBO(dev->r3d.tcl_mat_specular[comp], f);
        return 1;
    }

    if (addr >= RADEON_PP_BORDER_COLOR_0 && addr <= RADEON_PP_BORDER_COLOR_2) {
        uint32_t unit = (addr - RADEON_PP_BORDER_COLOR_0) >> 2;
        if (dev->is_r200)
            dev->r200.tex[unit].border_color = val;
        else
            dev->r3d.tex[unit].border_color = val;
        return 1;
    }

    if (addr >= RADEON_PP_CUBIC_FACES_0 && addr <= RADEON_PP_CUBIC_FACES_2) {
        uint32_t unit = (addr - RADEON_PP_CUBIC_FACES_0) >> 2;
        if (dev->is_r200)
            dev->r200.tex[unit].cubic_faces = val;
        else
            dev->r3d.tex[unit].cubic_faces = val;
        return 1;
    }

    if (addr >= RADEON_PP_CUBIC_OFFSET_T0_0 && addr <= RADEON_PP_CUBIC_OFFSET_T2_4) {
        if (dev->is_r200) {
            if (addr <= 0x1de0u)
                dev->r200.tex[0].cubic_offset[(addr - 0x1dd0u) >> 2] = val;
            else if (addr >= 0x1e00u && addr <= 0x1e10u)
                dev->r200.tex[1].cubic_offset[(addr - 0x1e00u) >> 2] = val;
            else if (addr >= 0x1e14u && addr <= 0x1e24u)
                dev->r200.tex[2].cubic_offset[(addr - 0x1e14u) >> 2] = val;
        } else {
            if (addr <= 0x1de0u)
                dev->r3d.tex[0].cubic_offset[(addr - 0x1dd0u) >> 2] = val;
            else if (addr >= 0x1e00u && addr <= 0x1e10u)
                dev->r3d.tex[1].cubic_offset[(addr - 0x1e00u) >> 2] = val;
            else if (addr >= 0x1e14u && addr <= 0x1e24u)
                dev->r3d.tex[2].cubic_offset[(addr - 0x1e14u) >> 2] = val;
        }
        return 1;
    }

#undef SET_UBO
    return 0;
}

void
radeon_3d_write_burst(radeon_t *dev, uint32_t reg, const uint32_t *dws, uint32_t count)
{
    uint32_t k = 0u;
    if (dev->is_r200) {
        while (k < count) {
            uint32_t rem = count - k;
            switch (reg >> 8) {
                case 0x2cu:
                    if (reg <= R200_PP_TXMULTI_CTL_5) {
                        uint32_t off  = reg - R200_PP_TXFILTER_0;
                        uint32_t unit = off >> 5;
                        if (unit < 6u && (off & 0x1fu) == 0u && rem >= 8u) {
                            int chg = (dev->r200.tex[unit].filter != dws[k])
                                | (dev->r200.tex[unit].format != dws[k + 1u])
                                | (dev->r200.tex[unit].format_x != dws[k + 2u])
                                | (dev->r200.tex[unit].multi_ctl != dws[k + 7u]);
                            dev->r200.tex[unit].filter       = dws[k];
                            dev->r200.tex[unit].format       = dws[k + 1u];
                            dev->r200.tex[unit].format_x     = dws[k + 2u];
                            dev->r200.tex[unit].size         = dws[k + 3u];
                            dev->r200.tex[unit].pitch        = dws[k + 4u];
                            dev->r200.tex[unit].border_color = dws[k + 5u];
                            dev->r200.tex[unit].cubic_faces  = dws[k + 6u];
                            dev->r200.tex[unit].multi_ctl    = dws[k + 7u];
                            if (chg)
                                dev->r3d.ubo_gen++;
                            reg += 32u;
                            k   += 8u;
                            continue;
                        }
                    }
                    break;
                case 0x2du:
                    if (reg <= R200_PP_CUBIC_OFFSET_F5_5) {
                        uint32_t off  = reg - R200_PP_TXOFFSET_0;
                        uint32_t unit = (off * 0xaaabu) >> 20;
                        uint32_t sub  = off - unit * 0x18u;
                        if (unit < 6u) {
                            if (sub == 0u)
                                dev->r200.tex[unit].offset = dws[k++];
                            else
                                dev->r200.tex[unit].cubic_offset[(sub >> 2) - 1u] = dws[k++];
                            reg += 4u;
                            continue;
                        }
                    }
                    break;
                case 0x2fu:
                    if ((reg & 0x0fu) == 0u && rem >= 4u) {
                        uint32_t st  = (reg - R200_PP_TXCBLEND_0) >> 4;
                        uint32_t nst = rem >> 2;
                        if (st + nst > 16u)
                            nst = 16u - st;
                        size_t bytes = (size_t) nst * 16u;
                        if (memcmp(&dev->r200.stage[st], &dws[k], bytes) != 0) {
                            memcpy(&dev->r200.stage[st], &dws[k], bytes);
                            dev->r3d.ubo_gen++;
                        }
                        reg += nst * 16u;
                        k   += nst * 4u;
                        continue;
                    }
                    break;
                case 0x2eu:
                    if (reg >= R200_PP_TFACTOR_0 && reg <= R200_PP_TFACTOR_7) {
                        uint32_t idx = (reg - R200_PP_TFACTOR_0) >> 2;
                        uint32_t n   = 8u - idx;
                        if (rem < n)
                            n = rem;
                        size_t bytes = (size_t) n * 4u;
                        if (memcmp(&dev->r200.tfactor[idx], &dws[k], bytes) != 0) {
                            memcpy(&dev->r200.tfactor[idx], &dws[k], bytes);
                            dev->r3d.ubo_gen++;
                        }
                        reg += n * 4u;
                        k   += n;
                        continue;
                    }
                    break;
                case 0x20u:
                case 0x21u:
                    if (reg >= R200_SE_VTX_AOS_ATTR01 && reg <= R200_SE_VTX_AOS_ADDR11) {
                        uint32_t off = reg - R200_SE_VTX_AOS_ATTR01;
                        uint32_t grp = (off * 0xaaabu) >> 19;
                        uint32_t sub = off - grp * 12u;
                        if (sub == 0u && rem >= 3u) {
                            uint32_t i0 = grp * 2u;
                            while (rem >= 3u && (i0 + 1u) < 16u) {
                                uint32_t v0                        = dws[k];
                                dev->r3d.vb_arrays[i0].asize       = v0 & 0xffu;
                                dev->r3d.vb_arrays[i0].stride      = (v0 >> 8) & 0xffu;
                                dev->r3d.vb_arrays[i0].addr        = dws[k + 1u];
                                dev->r3d.vb_arrays[i0 + 1u].asize  = (v0 >> 16) & 0xffu;
                                dev->r3d.vb_arrays[i0 + 1u].stride = (v0 >> 24) & 0xffu;
                                dev->r3d.vb_arrays[i0 + 1u].addr   = dws[k + 2u];
                                reg += 12u;
                                k   += 3u;
                                rem -= 3u;
                                i0  += 2u;
                            }
                            continue;
                        }
                    } else if (reg >= R200_VAP_PROG_STREAM_CNTL_0 && reg <= R200_VAP_PROG_STREAM_CNTL_7) {
                        uint32_t idx = (reg - R200_VAP_PROG_STREAM_CNTL_0) >> 2;
                        uint32_t n   = 8u - idx;
                        if (rem < n)
                            n = rem;
                        memcpy(&dev->r200.vap_prog_stream_cntl[idx], &dws[k], (size_t) n * 4u);
                        reg += n * 4u;
                        k   += n;
                        continue;
                    } else if (reg >= R200_VAP_PROG_STREAM_CNTL_EXT_0 && reg <= R200_VAP_PROG_STREAM_CNTL_EXT_7) {
                        uint32_t idx = (reg - R200_VAP_PROG_STREAM_CNTL_EXT_0) >> 2;
                        uint32_t n   = 8u - idx;
                        if (rem < n)
                            n = rem;
                        memcpy(&dev->r200.vap_prog_stream_cntl_ext[idx], &dws[k], (size_t) n * 4u);
                        reg += n * 4u;
                        k   += n;
                        continue;
                    }
                    break;
                default:
                    break;
            }
            /* Branchless 5.8 KB L1-resident LUT fast path for all remaining R200 3D regs. */
            if (reg >= RADEON_R200_LUT_BASE && reg < RADEON_R200_LUT_END) {
                uint32_t desc = radeon_r200_reg_lut[(reg - RADEON_R200_LUT_BASE) >> 2];
                if (desc > RADEON_R200_LUT_NOOP) {
                    uint32_t *p   = (uint32_t *) ((uint8_t *) dev + (desc & RADEON_R200_LUT_OFF_MASK));
                    uint32_t  old = *p;
                    uint32_t  v   = dws[k++];
                    *p            = v;
                    dev->r3d.ubo_gen += (desc >> 31) & (uint32_t) (old != v);
                    reg += 4u;
                    continue;
                }
                if (desc == RADEON_R200_LUT_NOOP) {
                    k++;
                    reg += 4u;
                    continue;
                }
            }
            uint32_t v = dws[k++];
            if (!radeon_3d_write(dev, reg, v))
                radeon_reg_writel(dev, reg, v);
            reg += 4u;
        }
        return;
    }
    while (k < count) {
        /* Fast path: full 6-dword R100 texture-unit burst (PP_TXFILTER_n .. PP_TFACTOR_n). */
        if ((reg == RADEON_PP_TXFILTER_0 || reg == RADEON_PP_TXFILTER_1 || reg == RADEON_PP_TXFILTER_2)
            && (count - k) >= 6u) {
            uint32_t unit = (reg == RADEON_PP_TXFILTER_0) ? 0u : ((reg == RADEON_PP_TXFILTER_1) ? 1u : 2u);
            uint32_t v0   = dws[k];
            uint32_t v1   = dws[k + 1u];
            uint32_t v2   = dws[k + 2u];
            uint32_t v3   = dws[k + 3u];
            uint32_t v4   = dws[k + 4u];
            uint32_t v5   = dws[k + 5u];
            int      chg  = (dev->r3d.tex[unit].format != v1) | (dev->r3d.tex[unit].cblend != v3)
                | (dev->r3d.tex[unit].ablend != v4) | (dev->r3d.tex[unit].tfactor != v5);
            dev->r3d.tex[unit].filter  = v0;
            dev->r3d.tex[unit].format  = v1;
            dev->r3d.tex[unit].offset  = v2;
            dev->r3d.tex[unit].cblend  = v3;
            dev->r3d.tex[unit].ablend  = v4;
            dev->r3d.tex[unit].tfactor = v5;
            if (chg)
                dev->r3d.ubo_gen++;
            reg += 24u;
            k   += 6u;
            continue;
        }
        uint32_t v = dws[k++];
        if (!radeon_3d_write(dev, reg, v))
            radeon_reg_writel(dev, reg, v);
        reg += 4u;
    }
}

/* ------------------------------------------------------------------ */
/* Vertex Stream Unpacking & Primitive Assembly.                       */
/* ------------------------------------------------------------------ */
static uint32_t
r100_vtx_dwords(uint32_t vtx_fmt)
{
    uint32_t n = 2u; /* XY */
    if (vtx_fmt & RADEON_SE_VTX_FMT_Z)       n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_W0)      n += 1u;
    n += (vtx_fmt >> RADEON_SE_VTX_FMT_BLND_SHIFT) & 7u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_XY1)     n += 2u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_Z1)      n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_W1)      n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_N0)      n += 3u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_N1)      n += 3u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPCOLOR) n += 3u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPALPHA) n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKCOLOR) n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPSPEC)  n += 3u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPFOG)   n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKSPEC)  n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST0)     n += 2u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q0)      n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST1)     n += 2u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q1)      n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST2)     n += 2u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q2)      n += 1u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST3)     n += 2u;
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q3)      n += 1u;
    return n;
}

static const float r100_u8_to_f32[256] = {
    0.0f / 255.0f,   1.0f / 255.0f,   2.0f / 255.0f,   3.0f / 255.0f,   4.0f / 255.0f,   5.0f / 255.0f,   6.0f / 255.0f,   7.0f / 255.0f,
    8.0f / 255.0f,   9.0f / 255.0f,   10.0f / 255.0f,  11.0f / 255.0f,  12.0f / 255.0f,  13.0f / 255.0f,  14.0f / 255.0f,  15.0f / 255.0f,
    16.0f / 255.0f,  17.0f / 255.0f,  18.0f / 255.0f,  19.0f / 255.0f,  20.0f / 255.0f,  21.0f / 255.0f,  22.0f / 255.0f,  23.0f / 255.0f,
    24.0f / 255.0f,  25.0f / 255.0f,  26.0f / 255.0f,  27.0f / 255.0f,  28.0f / 255.0f,  29.0f / 255.0f,  30.0f / 255.0f,  31.0f / 255.0f,
    32.0f / 255.0f,  33.0f / 255.0f,  34.0f / 255.0f,  35.0f / 255.0f,  36.0f / 255.0f,  37.0f / 255.0f,  38.0f / 255.0f,  39.0f / 255.0f,
    40.0f / 255.0f,  41.0f / 255.0f,  42.0f / 255.0f,  43.0f / 255.0f,  44.0f / 255.0f,  45.0f / 255.0f,  46.0f / 255.0f,  47.0f / 255.0f,
    48.0f / 255.0f,  49.0f / 255.0f,  50.0f / 255.0f,  51.0f / 255.0f,  52.0f / 255.0f,  53.0f / 255.0f,  54.0f / 255.0f,  55.0f / 255.0f,
    56.0f / 255.0f,  57.0f / 255.0f,  58.0f / 255.0f,  59.0f / 255.0f,  60.0f / 255.0f,  61.0f / 255.0f,  62.0f / 255.0f,  63.0f / 255.0f,
    64.0f / 255.0f,  65.0f / 255.0f,  66.0f / 255.0f,  67.0f / 255.0f,  68.0f / 255.0f,  69.0f / 255.0f,  70.0f / 255.0f,  71.0f / 255.0f,
    72.0f / 255.0f,  73.0f / 255.0f,  74.0f / 255.0f,  75.0f / 255.0f,  76.0f / 255.0f,  77.0f / 255.0f,  78.0f / 255.0f,  79.0f / 255.0f,
    80.0f / 255.0f,  81.0f / 255.0f,  82.0f / 255.0f,  83.0f / 255.0f,  84.0f / 255.0f,  85.0f / 255.0f,  86.0f / 255.0f,  87.0f / 255.0f,
    88.0f / 255.0f,  89.0f / 255.0f,  90.0f / 255.0f,  91.0f / 255.0f,  92.0f / 255.0f,  93.0f / 255.0f,  94.0f / 255.0f,  95.0f / 255.0f,
    96.0f / 255.0f,  97.0f / 255.0f,  98.0f / 255.0f,  99.0f / 255.0f,  100.0f / 255.0f, 101.0f / 255.0f, 102.0f / 255.0f, 103.0f / 255.0f,
    104.0f / 255.0f, 105.0f / 255.0f, 106.0f / 255.0f, 107.0f / 255.0f, 108.0f / 255.0f, 109.0f / 255.0f, 110.0f / 255.0f, 111.0f / 255.0f,
    112.0f / 255.0f, 113.0f / 255.0f, 114.0f / 255.0f, 115.0f / 255.0f, 116.0f / 255.0f, 117.0f / 255.0f, 118.0f / 255.0f, 119.0f / 255.0f,
    120.0f / 255.0f, 121.0f / 255.0f, 122.0f / 255.0f, 123.0f / 255.0f, 124.0f / 255.0f, 125.0f / 255.0f, 126.0f / 255.0f, 127.0f / 255.0f,
    128.0f / 255.0f, 129.0f / 255.0f, 130.0f / 255.0f, 131.0f / 255.0f, 132.0f / 255.0f, 133.0f / 255.0f, 134.0f / 255.0f, 135.0f / 255.0f,
    136.0f / 255.0f, 137.0f / 255.0f, 138.0f / 255.0f, 139.0f / 255.0f, 140.0f / 255.0f, 141.0f / 255.0f, 142.0f / 255.0f, 143.0f / 255.0f,
    144.0f / 255.0f, 145.0f / 255.0f, 146.0f / 255.0f, 147.0f / 255.0f, 148.0f / 255.0f, 149.0f / 255.0f, 150.0f / 255.0f, 151.0f / 255.0f,
    152.0f / 255.0f, 153.0f / 255.0f, 154.0f / 255.0f, 155.0f / 255.0f, 156.0f / 255.0f, 157.0f / 255.0f, 158.0f / 255.0f, 159.0f / 255.0f,
    160.0f / 255.0f, 161.0f / 255.0f, 162.0f / 255.0f, 163.0f / 255.0f, 164.0f / 255.0f, 165.0f / 255.0f, 166.0f / 255.0f, 167.0f / 255.0f,
    168.0f / 255.0f, 169.0f / 255.0f, 170.0f / 255.0f, 171.0f / 255.0f, 172.0f / 255.0f, 173.0f / 255.0f, 174.0f / 255.0f, 175.0f / 255.0f,
    176.0f / 255.0f, 177.0f / 255.0f, 178.0f / 255.0f, 179.0f / 255.0f, 180.0f / 255.0f, 181.0f / 255.0f, 182.0f / 255.0f, 183.0f / 255.0f,
    184.0f / 255.0f, 185.0f / 255.0f, 186.0f / 255.0f, 187.0f / 255.0f, 188.0f / 255.0f, 189.0f / 255.0f, 190.0f / 255.0f, 191.0f / 255.0f,
    192.0f / 255.0f, 193.0f / 255.0f, 194.0f / 255.0f, 195.0f / 255.0f, 196.0f / 255.0f, 197.0f / 255.0f, 198.0f / 255.0f, 199.0f / 255.0f,
    200.0f / 255.0f, 201.0f / 255.0f, 202.0f / 255.0f, 203.0f / 255.0f, 204.0f / 255.0f, 205.0f / 255.0f, 206.0f / 255.0f, 207.0f / 255.0f,
    208.0f / 255.0f, 209.0f / 255.0f, 210.0f / 255.0f, 211.0f / 255.0f, 212.0f / 255.0f, 213.0f / 255.0f, 214.0f / 255.0f, 215.0f / 255.0f,
    216.0f / 255.0f, 217.0f / 255.0f, 218.0f / 255.0f, 219.0f / 255.0f, 220.0f / 255.0f, 221.0f / 255.0f, 222.0f / 255.0f, 223.0f / 255.0f,
    224.0f / 255.0f, 225.0f / 255.0f, 226.0f / 255.0f, 227.0f / 255.0f, 228.0f / 255.0f, 229.0f / 255.0f, 230.0f / 255.0f, 231.0f / 255.0f,
    232.0f / 255.0f, 233.0f / 255.0f, 234.0f / 255.0f, 235.0f / 255.0f, 236.0f / 255.0f, 237.0f / 255.0f, 238.0f / 255.0f, 239.0f / 255.0f,
    240.0f / 255.0f, 241.0f / 255.0f, 242.0f / 255.0f, 243.0f / 255.0f, 244.0f / 255.0f, 245.0f / 255.0f, 246.0f / 255.0f, 247.0f / 255.0f,
    248.0f / 255.0f, 249.0f / 255.0f, 250.0f / 255.0f, 251.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 254.0f / 255.0f, 255.0f / 255.0f,
};

static inline void
r100_unpack_pkcolor(uint32_t c, int is_rgba, float out[4])
{
    if (is_rgba) {
        out[0] = r100_u8_to_f32[(c >> 0) & 0xffu];
        out[1] = r100_u8_to_f32[(c >> 8) & 0xffu];
        out[2] = r100_u8_to_f32[(c >> 16) & 0xffu];
        out[3] = r100_u8_to_f32[(c >> 24) & 0xffu];
    } else {
        /* Standard D3D / R100 BGRA byte order (0xAARRGGBB in LE uint32) */
        out[0] = r100_u8_to_f32[(c >> 16) & 0xffu];
        out[1] = r100_u8_to_f32[(c >> 8) & 0xffu];
        out[2] = r100_u8_to_f32[(c >> 0) & 0xffu];
        out[3] = r100_u8_to_f32[(c >> 24) & 0xffu];
    }
}

static void
r100_unpack_vertex(uint32_t vtx_fmt, uint32_t vf_cntl,
                   const uint32_t *dw, uint32_t n_dw, radeon_vk_vertex_t *out_v)
{
    /* Assemble on L1-cached stack then copy sequentially so WC ReBAR targets never stall. */
    radeon_vk_vertex_t  tmp;
    radeon_vk_vertex_t *v       = &tmp;
    uint32_t            p       = 0;
    int                 is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);

    v->pos[0]     = 0.0f; v->pos[1]     = 0.0f; v->pos[2]     = 0.0f; v->pos[3]     = 1.0f;
    v->norm[0]    = 0.0f; v->norm[1]    = 0.0f; v->norm[2]    = 1.0f; v->norm[3]    = 0.0f;
    v->diffuse[0] = 1.0f; v->diffuse[1] = 1.0f; v->diffuse[2] = 1.0f; v->diffuse[3] = 1.0f;
    v->spec[0]    = 0.0f; v->spec[1]    = 0.0f; v->spec[2]    = 0.0f; v->spec[3]    = 1.0f;
    v->tc0[0]     = 0.0f; v->tc0[1]     = 0.0f; v->tc0[2]     = 1.0f; v->tc0[3]     = 1.0f;
    v->tc1[0]     = 0.0f; v->tc1[1]     = 0.0f; v->tc1[2]     = 1.0f; v->tc1[3]     = 1.0f;
    v->tc2[0]     = 0.0f; v->tc2[1]     = 0.0f; v->tc2[2]     = 1.0f; v->tc2[3]     = 1.0f;
    v->weights[0] = 1.0f; v->weights[1] = 0.0f; v->weights[2] = 0.0f; v->weights[3] = 0.0f;

#define NEXT_F() ((p < n_dw) ? r100_u32_to_f32(dw[p++]) : 0.0f)
#define NEXT_U() ((p < n_dw) ? dw[p++] : 0u)

    /* Position 0: X, Y [, Z] [, W0] */
    v->pos[0] = NEXT_F();
    v->pos[1] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_Z)
        v->pos[2] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_W0)
        v->pos[3] = NEXT_F();

    /* Blend weights */
    uint32_t blnd_cnt = (vtx_fmt >> RADEON_SE_VTX_FMT_BLND_SHIFT) & 7u;
    for (uint32_t i = 0; i < blnd_cnt; i++) {
        float w = NEXT_F();
        if (i < 4u)
            v->weights[i] = w;
    }

    /* Secondary position (tweening, rarely used) */
    if (vtx_fmt & RADEON_SE_VTX_FMT_XY1) { (void) NEXT_U(); (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Z1)  { (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_W1)  { (void) NEXT_U(); }

    /* Normals */
    if (vtx_fmt & RADEON_SE_VTX_FMT_N0) {
        v->norm[0] = NEXT_F();
        v->norm[1] = NEXT_F();
        v->norm[2] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_N1) {
        (void) NEXT_U(); (void) NEXT_U(); (void) NEXT_U();
    }

    /* Diffuse & Specular Colors */
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPCOLOR) {
        v->diffuse[0] = NEXT_F();
        v->diffuse[1] = NEXT_F();
        v->diffuse[2] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPALPHA)
        v->diffuse[3] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKCOLOR)
        r100_unpack_pkcolor(NEXT_U(), is_rgba, v->diffuse);

    if (vtx_fmt & RADEON_SE_VTX_FMT_FPSPEC) {
        v->spec[0] = NEXT_F();
        v->spec[1] = NEXT_F();
        v->spec[2] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_FPFOG)
        v->spec[3] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKSPEC)
        r100_unpack_pkcolor(NEXT_U(), is_rgba, v->spec);

    /* Texture Coordinates */
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST0) {
        v->tc0[0] = NEXT_F();
        v->tc0[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q0)
        v->tc0[2] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST1) {
        v->tc1[0] = NEXT_F();
        v->tc1[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q1)
        v->tc1[2] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST2) {
        v->tc2[0] = NEXT_F();
        v->tc2[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q2)
        v->tc2[2] = NEXT_F();
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST3) { (void) NEXT_U(); (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q3)  { (void) NEXT_U(); }

#undef NEXT_F
#undef NEXT_U
#ifdef R100_HAVE_SSE
    const float *sp = (const float *) &tmp;
    float       *dp = (float *) out_v;
    _mm_storeu_ps(dp + 0, _mm_loadu_ps(sp + 0));
    _mm_storeu_ps(dp + 4, _mm_loadu_ps(sp + 4));
    _mm_storeu_ps(dp + 8, _mm_loadu_ps(sp + 8));
    _mm_storeu_ps(dp + 12, _mm_loadu_ps(sp + 12));
    _mm_storeu_ps(dp + 16, _mm_loadu_ps(sp + 16));
    _mm_storeu_ps(dp + 20, _mm_loadu_ps(sp + 20));
    _mm_storeu_ps(dp + 24, _mm_loadu_ps(sp + 24));
    _mm_storeu_ps(dp + 28, _mm_loadu_ps(sp + 28));
#else
    *out_v = tmp;
#endif
}

static inline void
r100_store_vec4(float dst[4], float x, float y, float z, float w)
{
#ifdef R100_HAVE_SSE
    _mm_storeu_ps(dst, _mm_set_ps(w, z, y, x));
#else
    dst[0] = x; dst[1] = y; dst[2] = z; dst[3] = w;
#endif
}

static inline void
r100_store_pkcolor(float dst[4], uint32_t c, int is_rgba)
{
    if (is_rgba)
        r100_store_vec4(dst, r100_u8_to_f32[c & 0xffu], r100_u8_to_f32[(c >> 8) & 0xffu],
                        r100_u8_to_f32[(c >> 16) & 0xffu], r100_u8_to_f32[(c >> 24) & 0xffu]);
    else
        r100_store_vec4(dst, r100_u8_to_f32[(c >> 16) & 0xffu], r100_u8_to_f32[(c >> 8) & 0xffu],
                        r100_u8_to_f32[c & 0xffu], r100_u8_to_f32[(c >> 24) & 0xffu]);
}

static inline void
r100_unpack_vertex_fast(uint32_t vtx_fmt, uint32_t vf_cntl,
                        const uint32_t *dw, uint32_t n_dw, radeon_vk_vertex_t *v)
{
    int is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);

    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0) && n_dw >= 6u) {
        /* 0x80000088: XYZ + PKCOLOR + ST0 (primary 3D mesh format) */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, 0.0f, 0.0f, 1.0f, 0.0f);
        r100_store_pkcolor(v->diffuse, dw[3], is_rgba);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0) && n_dw >= 7u) {
        /* 0x80000089: XYZW + PKCOLOR + ST0 (primary UI/HUD format) */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), r100_u32_to_f32(dw[3]));
        r100_store_vec4(v->norm, 0.0f, 0.0f, 1.0f, 0.0f);
        r100_store_pkcolor(v->diffuse, dw[4], is_rgba);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[5]), r100_u32_to_f32(dw[6]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0) && n_dw >= 9u) {
        /* 0x80040088: XYZ + N0 + PKCOLOR + ST0 */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, r100_u32_to_f32(dw[3]), r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 0.0f);
        r100_store_pkcolor(v->diffuse, dw[6], is_rgba);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[7]), r100_u32_to_f32(dw[8]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_ST0) && n_dw >= 8u) {
        /* 0x80040080: XYZ + N0 + ST0 */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, r100_u32_to_f32(dw[3]), r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 0.0f);
        r100_store_vec4(v->diffuse, 1.0f, 1.0f, 1.0f, 1.0f);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[6]), r100_u32_to_f32(dw[7]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1) && n_dw >= 8u) {
        /* XYZ + PKCOLOR + ST0 + ST1 (multi-textured road/track) */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, 0.0f, 0.0f, 1.0f, 0.0f);
        r100_store_pkcolor(v->diffuse, dw[3], is_rgba);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, r100_u32_to_f32(dw[6]), r100_u32_to_f32(dw[7]), 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1) && n_dw >= 10u) {
        /* XYZ + N0 + ST0 + ST1 (lit multi-textured/env-mapped car) */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, r100_u32_to_f32(dw[3]), r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 0.0f);
        r100_store_vec4(v->diffuse, 1.0f, 1.0f, 1.0f, 1.0f);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[6]), r100_u32_to_f32(dw[7]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, r100_u32_to_f32(dw[8]), r100_u32_to_f32(dw[9]), 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1 | RADEON_SE_VTX_FMT_ST2) && n_dw >= 10u) {
        /* 0x80000588: XYZ + PKCOLOR + ST0 + ST1 + ST2 */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, 0.0f, 0.0f, 1.0f, 0.0f);
        r100_store_pkcolor(v->diffuse, dw[3], is_rgba);
        r100_store_vec4(v->spec, 0.0f, 0.0f, 0.0f, 1.0f);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[4]), r100_u32_to_f32(dw[5]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, r100_u32_to_f32(dw[6]), r100_u32_to_f32(dw[7]), 1.0f, 1.0f);
        r100_store_vec4(v->tc2, r100_u32_to_f32(dw[8]), r100_u32_to_f32(dw[9]), 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    if (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0) && n_dw >= 7u) {
        /* XYZ + PKCOLOR + PKSPEC + ST0 */
        r100_store_vec4(v->pos, r100_u32_to_f32(dw[0]), r100_u32_to_f32(dw[1]), r100_u32_to_f32(dw[2]), 1.0f);
        r100_store_vec4(v->norm, 0.0f, 0.0f, 1.0f, 0.0f);
        r100_store_pkcolor(v->diffuse, dw[3], is_rgba);
        r100_store_pkcolor(v->spec, dw[4], is_rgba);
        r100_store_vec4(v->tc0, r100_u32_to_f32(dw[5]), r100_u32_to_f32(dw[6]), 1.0f, 1.0f);
        r100_store_vec4(v->tc1, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->tc2, 0.0f, 0.0f, 1.0f, 1.0f);
        r100_store_vec4(v->weights, 1.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    r100_unpack_vertex(vtx_fmt, vf_cntl, dw, n_dw, v);
}

static inline uint32_t
r100_pack_rgba8(uint32_t c, int is_rgba)
{
    if (is_rgba)
        return c;
    return (c & 0xff00ff00u) | ((c & 0x00ff0000u) >> 16) | ((c & 0x000000ffu) << 16);
}

static void
r100_unpack_vtx64(uint32_t vtx_fmt, uint32_t vf_cntl,
                  const uint32_t *dw, uint32_t n_dw, radeon_vk_vtx64_t *v)
{
    if (radeon_do_log) {
        static uint32_t seen_fmts[4];
        static uint32_t num_seen = 0;
        int             found    = 0;
        for (uint32_t s = 0; s < num_seen; s++) {
            if (seen_fmts[s] == vtx_fmt) {
                found = 1;
                break;
            }
        }
        if (!found && num_seen < 4u) {
            seen_fmts[num_seen++] = vtx_fmt;
            radeon_log("RADEON 3D: generic vtx64 fallback fmt=0x%08x n_dw=%u\n", vtx_fmt, n_dw);
        }
    }
    uint32_t p       = 0;
    int      is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);

#define NEXT_U() ((p < n_dw) ? dw[p++] : 0u)
#define NEXT_F() r100_u32_to_f32(NEXT_U())

    v->pos[0]  = NEXT_F();
    v->pos[1]  = NEXT_F();
    v->pos[2]  = (vtx_fmt & RADEON_SE_VTX_FMT_Z) ? NEXT_F() : 0.0f;
    v->pos[3]  = (vtx_fmt & RADEON_SE_VTX_FMT_W0) ? NEXT_F() : 1.0f;
    v->norm[0] = 0.0f;
    v->norm[1] = 0.0f;
    v->norm[2] = 1.0f;
    v->diffuse = 0xffffffffu;
    v->spec    = 0xff000000u;
    v->tc0[0]  = 0.0f;
    v->tc0[1]  = 0.0f;
    v->tc1[0]  = 0.0f;
    v->tc1[1]  = 0.0f;
    v->tc2[0]  = 0.0f;
    v->tc2[1]  = 0.0f;
    v->weights = 0x000000ffu;

    if (vtx_fmt & RADEON_SE_VTX_FMT_XY1) { (void) NEXT_U(); (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Z1)  { (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_W1)  { (void) NEXT_U(); }

    if (vtx_fmt & RADEON_SE_VTX_FMT_N0) {
        v->norm[0] = NEXT_F();
        v->norm[1] = NEXT_F();
        v->norm[2] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_N1) {
        (void) NEXT_U(); (void) NEXT_U(); (void) NEXT_U();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKCOLOR)
        v->diffuse = r100_pack_rgba8(NEXT_U(), is_rgba);
    if (vtx_fmt & RADEON_SE_VTX_FMT_PKSPEC)
        v->spec = r100_pack_rgba8(NEXT_U(), is_rgba);

    if (vtx_fmt & RADEON_SE_VTX_FMT_ST0) {
        v->tc0[0] = NEXT_F();
        v->tc0[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST1) {
        v->tc1[0] = NEXT_F();
        v->tc1[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST2) {
        v->tc2[0] = NEXT_F();
        v->tc2[1] = NEXT_F();
    }
    if (vtx_fmt & RADEON_SE_VTX_FMT_ST3) { (void) NEXT_U(); (void) NEXT_U(); }
    if (vtx_fmt & RADEON_SE_VTX_FMT_Q3)  { (void) NEXT_U(); }

#undef NEXT_F
#undef NEXT_U
}

#ifdef R100_HAVE_SSE2
static inline __m128i
r100_load_xyz1(const uint32_t *dw)
{
    __m128i lo = _mm_loadl_epi64((const __m128i *) dw);
    __m128i hi = _mm_cvtsi64_si128((int64_t) (((uint64_t) 0x3f800000u << 32) | (uint64_t) dw[2]));
    return _mm_unpacklo_epi64(lo, hi);
}

static inline __m128i
r100_load_n0_w(const uint32_t *dw)
{
    __m128i lo = _mm_loadl_epi64((const __m128i *) dw);
    __m128i hi = _mm_cvtsi64_si128((int64_t) (((uint64_t) 0x000000ffu << 32) | (uint64_t) dw[2]));
    return _mm_unpacklo_epi64(lo, hi);
}

static inline __m128i
r100_pack_col2(uint32_t diff, uint32_t spec)
{
    __m128i hi = _mm_cvtsi64_si128((int64_t) (((uint64_t) spec << 32) | (uint64_t) diff));
    return _mm_unpacklo_epi64(_mm_setzero_si128(), hi);
}

static inline __m128i
r100_pack_tc2_col(const uint32_t *tc2, uint32_t diff, uint32_t spec)
{
    __m128i lo = _mm_loadl_epi64((const __m128i *) tc2);
    __m128i hi = _mm_cvtsi64_si128((int64_t) (((uint64_t) spec << 32) | (uint64_t) diff));
    return _mm_unpacklo_epi64(lo, hi);
}
#endif

static inline int
r100_vtx64_classify(uint32_t vtx_fmt, uint32_t n_dw)
{
    switch (vtx_fmt) {
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 6u) ? 0 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 8u) ? 1 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1 | RADEON_SE_VTX_FMT_ST2):
            return (n_dw >= 10u) ? 2 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 7u) ? 3 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 9u) ? 4 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 8u) ? 5 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 10u) ? 6 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 7u) ? 7 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 9u) ? 8 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 11u) ? 9 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_N0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 10u) ? 10 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 9u) ? 11 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR):
            return (n_dw >= 4u) ? 12 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR):
            return (n_dw >= 5u) ? 13 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC):
            return (n_dw >= 6u) ? 14 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0):
            return (n_dw >= 8u) ? 15 : -1;
        case (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_W0 | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_PKSPEC | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1):
            return (n_dw >= 10u) ? 16 : -1;
        default:
            return -1;
    }
}

static inline void
r100_unpack_vtx64_kind(int kind, int is_rgba, uint32_t vtx_fmt, uint32_t vf_cntl,
                       const uint32_t *dw, uint32_t n_dw, radeon_vk_vtx64_t *v)
{
#ifdef R100_HAVE_SSE2
    __m128i      *dst      = (__m128i *) v;
    const __m128i k_def_nw = _mm_setr_epi32(0, 0, 0x3f800000, 0x000000ff);

    switch (kind) {
        case 0: {
            /* 0x80000088: XYZ + PKCOLOR + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[4]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 1: {
            /* 0x80000188: XYZ + PKCOLOR + ST0 + ST1 */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[4]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 2: {
            /* 0x80000588: XYZ + PKCOLOR + ST0 + ST1 + ST2 */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[4]));
            _mm_storeu_si128(dst + 2, r100_pack_tc2_col(&dw[8], diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 3: {
            /* 0x80000089: XYZW + PKCOLOR + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[5]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 4: {
            /* 0x80040088: XYZ + N0 + PKCOLOR + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[6], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[7]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, r100_load_n0_w(&dw[3]));
            return;
        }
        case 5: {
            /* 0x80040080: XYZ + N0 + ST0 */
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[6]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(0xffffffffu, 0xff000000u));
            _mm_storeu_si128(dst + 3, r100_load_n0_w(&dw[3]));
            return;
        }
        case 6: {
            /* 0x80040180: XYZ + N0 + ST0 + ST1 */
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[6]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(0xffffffffu, 0xff000000u));
            _mm_storeu_si128(dst + 3, r100_load_n0_w(&dw[3]));
            return;
        }
        case 7: {
            /* 0x800000c8: XYZ + PKCOLOR + PKSPEC + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[4], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[5]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 8: {
            /* 0x800001c8: XYZ + PKCOLOR + PKSPEC + ST0 + ST1 */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[4], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[5]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 9: {
            /* 0x80040188: XYZ + N0 + PKCOLOR + ST0 + ST1 */
            uint32_t diff = r100_pack_rgba8(dw[6], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[7]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, r100_load_n0_w(&dw[3]));
            return;
        }
        case 10: {
            /* 0x800400c8: XYZ + N0 + PKCOLOR + PKSPEC + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[6], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[7], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[8]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, r100_load_n0_w(&dw[3]));
            return;
        }
        case 11: {
            /* 0x80000189: XYZW + PKCOLOR + ST0 + ST1 */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[5]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 12: {
            /* 0x80000008: XYZ + PKCOLOR */
            uint32_t diff = r100_pack_rgba8(dw[3], is_rgba);
            _mm_storeu_si128(dst + 0, r100_load_xyz1(&dw[0]));
            _mm_storeu_si128(dst + 1, _mm_setzero_si128());
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 13: {
            /* 0x80000009: XYZW + PKCOLOR */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_setzero_si128());
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, 0xff000000u));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 14: {
            /* 0x80000049: XYZW + PKCOLOR + PKSPEC */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[5], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_setzero_si128());
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 15: {
            /* 0x800000c9: XYZW + PKCOLOR + PKSPEC + ST0 */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[5], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[6]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        case 16: {
            /* 0x800001c9: XYZW + PKCOLOR + PKSPEC + ST0 + ST1 */
            uint32_t diff = r100_pack_rgba8(dw[4], is_rgba);
            uint32_t spec = r100_pack_rgba8(dw[5], is_rgba);
            _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
            _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[6]));
            _mm_storeu_si128(dst + 2, r100_pack_col2(diff, spec));
            _mm_storeu_si128(dst + 3, k_def_nw);
            return;
        }
        default:
            break;
    }
#else
    if (kind == 0) {
        v->pos[0]  = r100_u32_to_f32(dw[0]);
        v->pos[1]  = r100_u32_to_f32(dw[1]);
        v->pos[2]  = r100_u32_to_f32(dw[2]);
        v->pos[3]  = 1.0f;
        v->tc0[0]  = r100_u32_to_f32(dw[4]);
        v->tc0[1]  = r100_u32_to_f32(dw[5]);
        v->tc1[0]  = 0.0f;
        v->tc1[1]  = 0.0f;
        v->tc2[0]  = 0.0f;
        v->tc2[1]  = 0.0f;
        v->diffuse = r100_pack_rgba8(dw[3], is_rgba);
        v->spec    = 0xff000000u;
        v->norm[0] = 0.0f;
        v->norm[1] = 0.0f;
        v->norm[2] = 1.0f;
        v->weights = 0x000000ffu;
        return;
    }
#endif
    r100_unpack_vtx64(vtx_fmt, vf_cntl, dw, n_dw, v);
}

static inline void
r100_unpack_vtx64_fast(uint32_t vtx_fmt, uint32_t vf_cntl,
                       const uint32_t *dw, uint32_t n_dw, radeon_vk_vtx64_t *v)
{
    int is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);
    int kind    = r100_vtx64_classify(vtx_fmt, n_dw);
    r100_unpack_vtx64_kind(kind, is_rgba, vtx_fmt, vf_cntl, dw, n_dw, v);
}

static inline void
r100_unpack_vtx32_st0_bgra(const uint32_t *dw, radeon_vk_vtx32_t *v)
{
    /* Direct 64-bit GPR loads/stores without stack array (avoids store-to-load stalls). */
    uint64_t q0, q1, q2;
    uint64_t zero = 0ull;
    memcpy(&q0, &dw[0], 8);
    memcpy(&q1, &dw[2], 8);
    memcpy(&q2, &dw[4], 8);
    uint64_t rb  = ((q1 >> 16) & 0x000000ff00000000ull) | ((q1 & 0x000000ff00000000ull) << 16);
    q1           = (q1 & 0xff00ff00ffffffffull) | rb;
    uint8_t *dst = (uint8_t *) v;
    memcpy(dst + 0, &q0, 8);
    memcpy(dst + 8, &q1, 8);
    memcpy(dst + 16, &q2, 8);
    memcpy(dst + 24, &zero, 8);
}

static inline void
r100_unpack_vtx32_st1_bgra(const uint32_t *dw, radeon_vk_vtx32_t *v)
{
    uint64_t q0, q1, q2, q3;
    memcpy(&q0, &dw[0], 8);
    memcpy(&q1, &dw[2], 8);
    memcpy(&q2, &dw[4], 8);
    memcpy(&q3, &dw[6], 8);
    uint64_t rb  = ((q1 >> 16) & 0x000000ff00000000ull) | ((q1 & 0x000000ff00000000ull) << 16);
    q1           = (q1 & 0xff00ff00ffffffffull) | rb;
    uint8_t *dst = (uint8_t *) v;
    memcpy(dst + 0, &q0, 8);
    memcpy(dst + 8, &q1, 8);
    memcpy(dst + 16, &q2, 8);
    memcpy(dst + 24, &q3, 8);
}

#if defined(R100_HAVE_SSE2) && (defined(__GNUC__) || defined(__clang__))
static int r100_has_avx2 = -1;

static __attribute__((target("avx2"), noinline)) void
r100_ib16_minmax_avx2(const uint16_t *ib, uint32_t count, uint32_t *out_min, uint32_t *out_max)
{
    uint32_t i     = 0u;
    __m256i  vmin0 = _mm256_set1_epi16((short) 0xffff);
    __m256i  vmax0 = _mm256_setzero_si256();
    __m256i  vmin1 = vmin0;
    __m256i  vmax1 = vmax0;
    for (; i + 32u <= count; i += 32u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *) (ib + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i *) (ib + i + 16u));
        vmin0      = _mm256_min_epu16(vmin0, v0);
        vmax0      = _mm256_max_epu16(vmax0, v0);
        vmin1      = _mm256_min_epu16(vmin1, v1);
        vmax1      = _mm256_max_epu16(vmax1, v1);
    }
    vmin0 = _mm256_min_epu16(vmin0, vmin1);
    vmax0 = _mm256_max_epu16(vmax0, vmax1);
    for (; i + 16u <= count; i += 16u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *) (ib + i));
        vmin0      = _mm256_min_epu16(vmin0, v0);
        vmax0      = _mm256_max_epu16(vmax0, v0);
    }
    __m128i mn = _mm_min_epu16(_mm256_castsi256_si128(vmin0), _mm256_extracti128_si256(vmin0, 1));
    __m128i mx = _mm_max_epu16(_mm256_castsi256_si128(vmax0), _mm256_extracti128_si256(vmax0, 1));
    mn         = _mm_min_epu16(mn, _mm_srli_si128(mn, 8));
    mn         = _mm_min_epu16(mn, _mm_srli_si128(mn, 4));
    mn         = _mm_min_epu16(mn, _mm_srli_si128(mn, 2));
    mx         = _mm_max_epu16(mx, _mm_srli_si128(mx, 8));
    mx         = _mm_max_epu16(mx, _mm_srli_si128(mx, 4));
    mx         = _mm_max_epu16(mx, _mm_srli_si128(mx, 2));
    uint32_t min_v = (uint16_t) _mm_cvtsi128_si32(mn);
    uint32_t max_v = (uint16_t) _mm_cvtsi128_si32(mx);
    for (; i < count; i++) {
        uint32_t v = ib[i];
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }
    *out_min = min_v;
    *out_max = max_v;
}
#endif

static inline void
r100_ib16_minmax(const uint16_t *ib, uint32_t count, uint32_t *out_min, uint32_t *out_max)
{
#if defined(R100_HAVE_SSE2) && (defined(__GNUC__) || defined(__clang__))
    if (count >= 32u) {
        if (r100_has_avx2 < 0)
            r100_has_avx2 = __builtin_cpu_supports("avx2") ? 1 : 0;
        if (r100_has_avx2 > 0) {
            r100_ib16_minmax_avx2(ib, count, out_min, out_max);
            return;
        }
    }
#endif
    uint32_t min_v = 0xffffu;
    uint32_t max_v = 0u;
    uint32_t i     = 0u;
#ifdef R100_HAVE_SSE2
    if (count >= 8u) {
        __m128i sign = _mm_set1_epi16((short) 0x8000);
        __m128i vmin = _mm_set1_epi16((short) 0x7fff);
        __m128i vmax = _mm_set1_epi16((short) 0x8000);
        for (; i + 8u <= count; i += 8u) {
            __m128i v = _mm_xor_si128(_mm_loadu_si128((const __m128i *) (ib + i)), sign);
            vmin      = _mm_min_epi16(vmin, v);
            vmax      = _mm_max_epi16(vmax, v);
        }
        vmin  = _mm_min_epi16(vmin, _mm_srli_si128(vmin, 8));
        vmin  = _mm_min_epi16(vmin, _mm_srli_si128(vmin, 4));
        vmin  = _mm_min_epi16(vmin, _mm_srli_si128(vmin, 2));
        vmax  = _mm_max_epi16(vmax, _mm_srli_si128(vmax, 8));
        vmax  = _mm_max_epi16(vmax, _mm_srli_si128(vmax, 4));
        vmax  = _mm_max_epi16(vmax, _mm_srli_si128(vmax, 2));
        min_v = (uint16_t) (_mm_cvtsi128_si32(vmin) ^ 0x8000);
        max_v = (uint16_t) (_mm_cvtsi128_si32(vmax) ^ 0x8000);
    }
#endif
    for (; i < count; i++) {
        uint32_t v = ib[i];
        if (v < min_v)
            min_v = v;
        if (v > max_v)
            max_v = v;
    }
    *out_min = min_v;
    *out_max = max_v;
}

static inline void
r100_unpack_vtx32(int is_st1, int is_rgba, const uint32_t *dw, radeon_vk_vtx32_t *v)
{
    if (!is_rgba) {
        if (is_st1)
            r100_unpack_vtx32_st1_bgra(dw, v);
        else
            r100_unpack_vtx32_st0_bgra(dw, v);
        return;
    }
#ifdef R100_HAVE_SSE2
    __m128i *dst = (__m128i *) v;
    _mm_storeu_si128(dst + 0, _mm_loadu_si128((const __m128i *) &dw[0]));
    if (is_st1)
        _mm_storeu_si128(dst + 1, _mm_loadu_si128((const __m128i *) &dw[4]));
    else
        _mm_storeu_si128(dst + 1, _mm_loadl_epi64((const __m128i *) &dw[4]));
#else
    v->pos[0]  = r100_u32_to_f32(dw[0]);
    v->pos[1]  = r100_u32_to_f32(dw[1]);
    v->pos[2]  = r100_u32_to_f32(dw[2]);
    v->diffuse = dw[3];
    v->tc0[0]  = r100_u32_to_f32(dw[4]);
    v->tc0[1]  = r100_u32_to_f32(dw[5]);
    if (is_st1) {
        v->tc1[0] = r100_u32_to_f32(dw[6]);
        v->tc1[1] = r100_u32_to_f32(dw[7]);
    } else {
        v->tc1[0] = 0.0f;
        v->tc1[1] = 0.0f;
    }
#endif
}

static void
r100_fetch_vb_vtx32(radeon_t *dev, int is_st1, int is_rgba, uint32_t vtx_idx,
                    radeon_vk_vtx32_t *out)
{
    uint32_t dw[8];
    uint32_t need = is_st1 ? 8u : 6u;
    memset(dw, 0, sizeof(dw));
    if (dev->r3d.num_vb_arrays > 0u) {
        uint32_t asize  = dev->r3d.vb_arrays[0].asize;
        uint32_t stride = dev->r3d.vb_arrays[0].stride;
        if (asize > need)
            asize = need;
        if (asize > 0u)
            radeon_mc_read_bytes(dev, dev->r3d.vb_arrays[0].addr + vtx_idx * stride * 4u,
                                 (uint8_t *) dw, asize * 4u);
    }
    r100_unpack_vtx32(is_st1, is_rgba, dw, out);
}

static void
r100_fetch_vb_vtx64(radeon_t *dev, uint32_t vtx_fmt, uint32_t vf_cntl,
                    uint32_t vtx_idx, int use_gen_vb, uint32_t gen_vb_addr,
                    radeon_vk_vtx64_t *out)
{
    uint32_t dw[48];
    uint32_t ndw      = 0;
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    if (use_gen_vb) {
        uint32_t vsz = r100_vtx_dwords(vtx_fmt);
        if (vsz > 48u)
            vsz = 48u;
        uint32_t addr  = gen_vb_addr + vtx_idx * vsz * 4u;
        uint32_t bytes = vsz * 4u;
        if (addr >= fb_start && addr <= fb_end) {
            uint32_t off = (addr - fb_start) & dev->vram_mask;
            if (off + bytes <= dev->vram_size)
                memcpy(dw, &dev->svga.vram[off], bytes);
            else
                radeon_mc_read_bytes(dev, addr, (uint8_t *) dw, bytes);
        } else {
            radeon_mc_read_bytes(dev, addr, (uint8_t *) dw, bytes);
        }
        ndw = vsz;
    } else if (dev->r3d.num_vb_arrays > 0u) {
        for (uint32_t a = 0; a < dev->r3d.num_vb_arrays && ndw < 48u; a++) {
            uint32_t asize  = dev->r3d.vb_arrays[a].asize;
            uint32_t stride = dev->r3d.vb_arrays[a].stride;
            if (asize == 0u)
                continue;
            if (ndw + asize > 48u)
                asize = 48u - ndw;
            uint32_t addr  = dev->r3d.vb_arrays[a].addr + vtx_idx * stride * 4u;
            uint32_t bytes = asize * 4u;
            if (addr >= fb_start && addr <= fb_end) {
                uint32_t off = (addr - fb_start) & dev->vram_mask;
                if (off + bytes <= dev->vram_size)
                    memcpy(&dw[ndw], &dev->svga.vram[off], bytes);
                else
                    radeon_mc_read_bytes(dev, addr, (uint8_t *) &dw[ndw], bytes);
            } else {
                radeon_mc_read_bytes(dev, addr, (uint8_t *) &dw[ndw], bytes);
            }
            ndw += asize;
        }
    }

    r100_unpack_vtx64_fast(vtx_fmt, vf_cntl, dw, ndw, out);
}

static void
r100_fetch_vb_vertex(radeon_t *dev, uint32_t vtx_fmt, uint32_t vf_cntl,
                     uint32_t vtx_idx, int use_gen_vb, uint32_t gen_vb_addr,
                     radeon_vk_vertex_t *out)
{
    uint32_t dw[48];
    uint32_t ndw      = 0;
    uint32_t fb_start = radeon_mc_fb_start(dev);
    uint32_t fb_end   = radeon_mc_fb_end(dev);

    if (use_gen_vb) {
        uint32_t vsz = r100_vtx_dwords(vtx_fmt);
        if (vsz > 48u)
            vsz = 48u;
        uint32_t addr  = gen_vb_addr + vtx_idx * vsz * 4u;
        uint32_t bytes = vsz * 4u;
        if (addr >= fb_start && addr <= fb_end) {
            uint32_t off = (addr - fb_start) & dev->vram_mask;
            if (off + bytes <= dev->vram_size)
                memcpy(dw, &dev->svga.vram[off], bytes);
            else
                radeon_mc_read_bytes(dev, addr, (uint8_t *) dw, bytes);
        } else {
            radeon_mc_read_bytes(dev, addr, (uint8_t *) dw, bytes);
        }
        ndw = vsz;
    } else if (dev->r3d.num_vb_arrays > 0u) {
        for (uint32_t a = 0; a < dev->r3d.num_vb_arrays && ndw < 48u; a++) {
            uint32_t asize  = dev->r3d.vb_arrays[a].asize;
            uint32_t stride = dev->r3d.vb_arrays[a].stride;
            if (asize == 0u)
                continue;
            if (ndw + asize > 48u)
                asize = 48u - ndw;
            uint32_t addr  = dev->r3d.vb_arrays[a].addr + vtx_idx * stride * 4u;
            uint32_t bytes = asize * 4u;
            if (addr >= fb_start && addr <= fb_end) {
                uint32_t off = (addr - fb_start) & dev->vram_mask;
                if (off + bytes <= dev->vram_size)
                    memcpy(&dw[ndw], &dev->svga.vram[off], bytes);
                else
                    radeon_mc_read_bytes(dev, addr, (uint8_t *) &dw[ndw], bytes);
            } else {
                radeon_mc_read_bytes(dev, addr, (uint8_t *) &dw[ndw], bytes);
            }
            ndw += asize;
        }
    }

    r100_unpack_vertex(vtx_fmt, vf_cntl, dw, ndw, out);
}

static void
r100_synth_rect_v3(const radeon_vk_vertex_t *a, const radeon_vk_vertex_t *corner,
                   const radeon_vk_vertex_t *b, radeon_vk_vertex_t *v3)
{
    /* v3 = a + b - corner across all linear attributes */
    const float *fa = (const float *) a;
    const float *fc = (const float *) corner;
    const float *fb = (const float *) b;
    float       *fo = (float *) v3;
    size_t       n  = sizeof(radeon_vk_vertex_t) / sizeof(float);
    for (size_t i = 0; i < n; i++)
        fo[i] = fa[i] + fb[i] - fc[i];
}

static void
r100_3d_draw(radeon_t *dev, uint32_t op, uint32_t vtx_fmt, uint32_t vf_cntl,
             const uint32_t *inline_dw, uint32_t inline_cnt,
             int use_gen_vb, uint32_t gen_vb_addr)
{
    if (dev->r3d.se_vtx_fmt != vtx_fmt) {
        uint32_t ubo_mask = RADEON_SE_VTX_FMT_BLND_MASK | RADEON_SE_VTX_FMT_N0
                          | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_FPCOLOR;
        if ((dev->r3d.se_vtx_fmt & ubo_mask) != (vtx_fmt & ubo_mask))
            dev->r3d.ubo_gen++;
        dev->r3d.se_vtx_fmt = vtx_fmt;
    }
    dev->r3d.se_vf_cntl = vf_cntl;

    uint32_t prim_type = vf_cntl & RADEON_VF_PRIM_TYPE_MASK;
    uint32_t prim_walk = (vf_cntl >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
    uint32_t nverts    = (vf_cntl >> RADEON_VF_NUM_VERTICES_SHIFT) & 0xffffu;
    int      idx32     = !!(vf_cntl & RADEON_VF_INDEX_SIZE_32);
    int      tcl_en    = !(dev->se_cntl_status & RADEON_TCL_BYPASS)
        && !!(vf_cntl & RADEON_VF_TCL_OUTPUT_CTL_ENA)
        && !!(dev->r3d.tcl_output_vtx_sel & 1u);

    if (prim_type == 0u || nverts == 0u || !dev->r3d.vk)
        return;

    /* Clamp sanity to avoid runaway allocation on corrupt packet */
    if (nverts > 65535u)
        nverts = 65535u;

    /* Reuse persistent scratch arrays for unpacked vertices & assembled indices */
    /* Reuse persistent scratch arrays for unpacked vertices & 16-bit assembled indices */
    if (prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST && nverts > 49149u)
        nverts = 49149u;
    uint32_t max_verts = (prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST)
        ? (nverts + (nverts / 3u) + 1u)
        : nverts;
    uint32_t max_inds  = max_verts * 3u + 6u;

    /* Use compact 64-byte Vulkan vertex layout for common non-skinned, 2D-TC, PKCOLOR draws */
    int use_compact = (prim_type != RADEON_VF_PRIM_TYPE_RECTANGLE_LIST)
        && !(vtx_fmt & (RADEON_SE_VTX_FMT_FPCOLOR | RADEON_SE_VTX_FMT_FPALPHA
                        | RADEON_SE_VTX_FMT_FPSPEC | RADEON_SE_VTX_FMT_FPFOG
                        | RADEON_SE_VTX_FMT_Q0 | RADEON_SE_VTX_FMT_Q1 | RADEON_SE_VTX_FMT_Q2
                        | RADEON_SE_VTX_FMT_BLND_MASK))
        && (!tcl_en || !(dev->r3d.tcl_texture_proc_ctl & 0x70u));

    if (max_verts > dev->r3d.scratch_verts_cap) {
        void *nv = realloc(dev->r3d.scratch_verts, max_verts * sizeof(radeon_vk_vertex_t));
        if (!nv)
            return;
        dev->r3d.scratch_verts     = nv;
        dev->r3d.scratch_verts_cap = max_verts;
    }
    radeon_vk_vertex_t *verts   = (radeon_vk_vertex_t *) dev->r3d.scratch_verts;
    radeon_vk_vtx64_t  *verts64 = (radeon_vk_vtx64_t *) dev->r3d.scratch_verts;
    radeon_vk_vtx32_t  *verts32 = (radeon_vk_vtx32_t *) dev->r3d.scratch_verts;
    int                 vtx_mode = use_compact ? 1 : 0;
    int                 v32_st0  = (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0));
    int                 v32_st1  = (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1));
    int                 v40_st2  = (vtx_fmt == (RADEON_SE_VTX_FMT_Z | RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_ST0 | RADEON_SE_VTX_FMT_ST1 | RADEON_SE_VTX_FMT_ST2));
    int                 can_v32  = use_compact && (v32_st0 || v32_st1);
    int                 is_rgba  = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);
    int                 can_v40  = use_compact && v40_st2 && dev->r3d.vk_bgra_vtx && !is_rgba;
    int                 using_wc_vb = 0;
    /* Zero-copy direct-to-Vulkan-VB unpacking for vtx64 draws: unpack straight
       into mapped WC/ReBAR GPU vertex memory to eliminate the second rvk_copy_wc. */
    if (use_compact && !can_v32 && !can_v40 && (!radeon_do_log || dev->r3d.draw_count > 64u)) {
        void *wc_vb = radeon_vk_try_reserve_vb(dev, max_verts, (uint32_t) sizeof(radeon_vk_vtx64_t), max_inds);
        if (wc_vb != NULL) {
            verts64     = (radeon_vk_vtx64_t *) wc_vb;
            using_wc_vb = 1;
        }
    }
    if (max_inds > dev->r3d.scratch_inds_cap) {
        uint16_t *ni = realloc(dev->r3d.scratch_inds, max_inds * sizeof(uint16_t));
        if (!ni)
            return;
        dev->r3d.scratch_inds     = ni;
        dev->r3d.scratch_inds_cap = max_inds;
    }

    uint16_t *inds = dev->r3d.scratch_inds;

    uint32_t        unpacked     = 0;
    uint32_t        pre_inds     = 0;
    int             pre_indexed  = 0;
    const void     *direct_vptr  = NULL;
    const uint16_t *direct_iptr  = NULL;
    int32_t         direct_vbias = 0;

    uint64_t t_upk0 = radeon_do_log ? plat_get_ns() : 0u;
    if (prim_walk == RADEON_VF_PRIM_WALK_RING) {
        /* Inline vertex stream in packet (or streamed from INDX_BUFFER) */
        uint32_t vsz = r100_vtx_dwords(vtx_fmt);
        if (vsz > 0u) {
            uint32_t avail = inline_cnt / vsz;
            if (nverts > avail)
                nverts = avail;
            if (dev->r3d.vk_bgra_vtx && can_v32 && !is_rgba
                && ((v32_st0 && vsz == 6u) || (v32_st1 && vsz == 8u)) && nverts > 0u) {
                vtx_mode    = v32_st0 ? 3 : 4;
                direct_vptr = inline_dw;
            } else if (can_v40 && vsz == 10u && nverts > 0u) {
                vtx_mode    = 5;
                direct_vptr = inline_dw;
            } else if (can_v32 && vsz >= (v32_st1 ? 8u : 6u)) {
                vtx_mode = 2;
                for (uint32_t i = 0; i < nverts; i++)
                    r100_unpack_vtx32(v32_st1, is_rgba, &inline_dw[i * vsz], &verts32[i]);
            } else if (use_compact) {
                int kind = r100_vtx64_classify(vtx_fmt, vsz);
                for (uint32_t i = 0; i < nverts; i++)
                    r100_unpack_vtx64_kind(kind, is_rgba, vtx_fmt, vf_cntl, &inline_dw[i * vsz], vsz, &verts64[i]);
            } else {
                for (uint32_t i = 0; i < nverts; i++)
                    r100_unpack_vertex_fast(vtx_fmt, vf_cntl, &inline_dw[i * vsz], vsz, &verts[i]);
            }
            unpacked = nverts;
        }
    } else if (prim_walk == RADEON_VF_PRIM_WALK_LIST) {
        /* Sequential vertices from VBPNTR (or gen_vb) */
        uint32_t fb_start = radeon_mc_fb_start(dev);
        uint32_t fb_end   = radeon_mc_fb_end(dev);
        if (!use_gen_vb && dev->r3d.num_vb_arrays == 1u
            && dev->r3d.vb_arrays[0].asize > 0u
            && dev->r3d.vb_arrays[0].addr >= fb_start
            && dev->r3d.vb_arrays[0].addr <= fb_end) {
            uint32_t vbase  = (dev->r3d.vb_arrays[0].addr - fb_start) & dev->vram_mask;
            uint32_t asize  = dev->r3d.vb_arrays[0].asize;
            uint32_t sbytes = dev->r3d.vb_arrays[0].stride * 4u;
            uint32_t abytes = asize * 4u;
            if (dev->r3d.vk_bgra_vtx && can_v32 && !is_rgba
                && ((v32_st0 && asize == 6u && sbytes == 24u) || (v32_st1 && asize == 8u && sbytes == 32u))
                && (uint64_t) vbase + (uint64_t) nverts * (uint64_t) sbytes <= (uint64_t) dev->vram_size) {
                vtx_mode    = v32_st0 ? 3 : 4;
                direct_vptr = &dev->svga.vram[vbase];
            } else if (can_v40 && asize == 10u && sbytes == 40u
                && (uint64_t) vbase + (uint64_t) nverts * 40u <= (uint64_t) dev->vram_size) {
                vtx_mode    = 5;
                direct_vptr = &dev->svga.vram[vbase];
            } else if (can_v32 && asize >= (v32_st1 ? 8u : 6u)) {
                vtx_mode = 2;
                for (uint32_t i = 0; i < nverts; i++) {
                    uint32_t off = (vbase + i * sbytes) & dev->vram_mask;
                    if (off + abytes <= dev->vram_size)
                        r100_unpack_vtx32(v32_st1, is_rgba, (const uint32_t *) &dev->svga.vram[off], &verts32[i]);
                    else
                        r100_fetch_vb_vtx32(dev, v32_st1, is_rgba, i, &verts32[i]);
                }
            } else if (use_compact) {
                int kind = r100_vtx64_classify(vtx_fmt, asize);
                for (uint32_t i = 0; i < nverts; i++) {
                    uint32_t off = (vbase + i * sbytes) & dev->vram_mask;
                    if (off + abytes <= dev->vram_size)
                        r100_unpack_vtx64_kind(kind, is_rgba, vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts64[i]);
                    else
                        r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, i, 0, 0, &verts64[i]);
                }
            } else {
                for (uint32_t i = 0; i < nverts; i++) {
                    uint32_t off = (vbase + i * sbytes) & dev->vram_mask;
                    if (off + abytes <= dev->vram_size)
                        r100_unpack_vertex_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts[i]);
                    else
                        r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, i, 0, 0, &verts[i]);
                }
            }
        } else if (use_compact) {
            for (uint32_t i = 0; i < nverts; i++)
                r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, i, use_gen_vb, gen_vb_addr, &verts64[i]);
        } else {
            for (uint32_t i = 0; i < nverts; i++)
                r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, i, use_gen_vb, gen_vb_addr, &verts[i]);
        }
        unpacked = nverts;
    } else if (prim_walk == RADEON_VF_PRIM_WALK_IND) {
        /* Indexed vertices: inline indices if inline_cnt > 0, else INDX_BUFFER */
        const uint32_t *ib_src = inline_dw;
        uint32_t        ib_dw  = inline_cnt;
        uint32_t        skip   = 0u;
        uint32_t fb_start = radeon_mc_fb_start(dev);
        uint32_t fb_end   = radeon_mc_fb_end(dev);
        if (ib_dw == 0u && dev->r3d.indx_buf_addr) {
            skip = idx32 ? 0u : dev->r3d.indx_buf_skip;
            uint32_t need_dw = idx32 ? nverts : ((nverts + skip + 1u) >> 1);
            if (dev->r3d.indx_buf_size > 0u && need_dw > dev->r3d.indx_buf_size)
                need_dw = dev->r3d.indx_buf_size;
            uint32_t ib_mc = dev->r3d.indx_buf_addr;
            if (ib_mc >= fb_start && ib_mc <= fb_end) {
                uint32_t ib_off = (ib_mc - fb_start) & dev->vram_mask;
                if (ib_off + need_dw * 4u <= dev->vram_size) {
                    ib_src = (const uint32_t *) &dev->svga.vram[ib_off];
                    ib_dw  = need_dw;
                }
            }
            if (ib_dw == 0u) {
                if (need_dw > dev->r3d.scratch_ib_cap) {
                    uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, need_dw * sizeof(uint32_t));
                    if (!nb)
                        return;
                    dev->r3d.scratch_ib_dw  = nb;
                    dev->r3d.scratch_ib_cap = need_dw;
                }
                radeon_mc_read_bytes(dev, ib_mc, (uint8_t *) dev->r3d.scratch_ib_dw, need_dw * 4u);
                ib_src = dev->r3d.scratch_ib_dw;
                ib_dw  = need_dw;
            }
        }
        int      fast_vram1  = !use_gen_vb && dev->r3d.num_vb_arrays == 1u
            && dev->r3d.vb_arrays[0].asize > 0u
            && dev->r3d.vb_arrays[0].addr >= fb_start
            && dev->r3d.vb_arrays[0].addr <= fb_end;
        uint32_t vbase  = fast_vram1 ? ((dev->r3d.vb_arrays[0].addr - fb_start) & dev->vram_mask) : 0u;
        uint32_t asize  = fast_vram1 ? dev->r3d.vb_arrays[0].asize : 0u;
        uint32_t sbytes = fast_vram1 ? (dev->r3d.vb_arrays[0].stride * 4u) : 0u;
        uint32_t abytes = asize * 4u;

        int can_dedup = (ib_dw > 0u && nverts >= 3u)
            && (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST
                || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG
                || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP
                || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FAN
                || prim_type == RADEON_VF_PRIM_TYPE_POLYGON
                || prim_type == RADEON_VF_PRIM_TYPE_LINE_LIST
                || prim_type == RADEON_VF_PRIM_TYPE_LINE_LIST_3
                || prim_type == RADEON_VF_PRIM_TYPE_LINE_STRIP
                || prim_type == RADEON_VF_PRIM_TYPE_POINT_LIST
                || prim_type == RADEON_VF_PRIM_TYPE_POINT_LIST_3);

        if (can_dedup) {
            uint32_t eff_n = (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST
                              || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG)
                ? (nverts - (nverts % 3u))
                : nverts;
            if (eff_n == 0u)
                return;

            if (!idx32) {
                const uint16_t *ib16  = (const uint16_t *) ib_src;
                uint32_t        max16 = ib_dw * 2u;
                uint32_t        avail = (skip < max16) ? (max16 - skip) : 0u;
                const uint16_t *ibp   = ib16 + skip;
                uint32_t        n_in  = (eff_n <= avail) ? eff_n : avail;

                /* Zero-unpack direct VRAM -> Vulkan VB/IB fast path for native BGRA 24B/32B/40B meshes:
                   skips vertex unpacking, BGRA->RGBA swap, remap[65536] table, and scratch double-copy! */
                int want_v24  = dev->r3d.vk_bgra_vtx && can_v32 && !v32_st1 && !is_rgba
                    && fast_vram1 && asize == 6u && sbytes == 24u && n_in >= eff_n;
                int want_v32b = dev->r3d.vk_bgra_vtx && can_v32 && !is_rgba
                    && fast_vram1 && ((v32_st1 && asize == 8u) || (!v32_st1 && asize >= 6u))
                    && sbytes == 32u && n_in >= eff_n;
                int want_v40  = can_v40 && fast_vram1 && asize == 10u && sbytes == 40u && n_in >= eff_n;
                if (want_v24 || want_v32b || want_v40) {
                    uint32_t min_vi, max_vi;
                    r100_ib16_minmax(ibp, eff_n, &min_vi, &max_vi);
                    uint32_t span    = max_vi - min_vi + 1u;
                    uint64_t end_off = (uint64_t) vbase + (uint64_t) (max_vi + 1u) * (uint64_t) sbytes;
                    if (span <= 32768u && end_off <= (uint64_t) dev->vram_size
                        && (span <= eff_n * 8u || span <= 1024u)) {
                        vtx_mode     = want_v24 ? 3 : (want_v40 ? 5 : 4);
                        direct_vptr  = &dev->svga.vram[vbase + min_vi * sbytes];
                        direct_iptr  = ibp;
                        direct_vbias = (int32_t) min_vi;
                        unpacked     = span;
                        if (radeon_do_log) {
                            static int logged_direct = 0;
                            if (!logged_direct) {
                                logged_direct = 1;
                                radeon_log("RADEON 3D: zero-unpack direct BGRA vtx%u active (span=%u eff_n=%u min=%u)\n",
                                           want_v24 ? 24u : (want_v40 ? 40u : 32u), span, eff_n, min_vi);
                            }
                        }
                    }
                }

                if (direct_vptr == NULL) {
                    /* Single-pass 64K packed (gen<<16 | val) dedup for 16-bit indices: 1 load per index! */
                    static uint32_t remap[65536];
                    static uint32_t cur_gen = 0u;
                    cur_gen++;
                    if (cur_gen >= 0x10000u) {
                        memset(remap, 0, sizeof(remap));
                        cur_gen = 1u;
                    }
                    uint32_t gen_hi = cur_gen << 16;
                    if (can_v32 && fast_vram1 && asize >= (v32_st1 ? 8u : 6u)) {
                    const uint8_t *vram      = dev->svga.vram;
                    uint32_t       vram_mask = dev->vram_mask;
                    uint32_t       vram_size = dev->vram_size;
                    if (!v32_st1 && !is_rgba && dev->r3d.vk_bgra_vtx) {
                        /* Zero-swap 24-byte native BGRA dedup: avoids BGRA->RGBA swap, padding, and pipeline switches. */
                        vtx_mode         = 3;
                        uint8_t *verts24 = (uint8_t *) dev->r3d.scratch_verts;
                        for (uint32_t i = 0; i < eff_n; i++) {
                            uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                            uint32_t e  = remap[vi];
                            if ((e & 0xffff0000u) != gen_hi) {
                                uint32_t rv  = unpacked;
                                remap[vi]    = gen_hi | rv;
                                uint32_t off = (vbase + vi * sbytes) & vram_mask;
                                uint8_t *dst = verts24 + rv * 24u;
                                if (off + 24u <= vram_size) {
#ifdef R100_HAVE_SSE2
                                    _mm_storeu_si128((__m128i *) dst, _mm_loadu_si128((const __m128i *) &vram[off]));
                                    memcpy(dst + 16, &vram[off + 16], 8);
#else
                                    memcpy(dst, &vram[off], 24);
#endif
                                } else {
                                    radeon_mc_read_bytes(dev, dev->r3d.vb_arrays[0].addr + vi * sbytes, dst, 24u);
                                }
                                unpacked = rv + 1u;
                                inds[i]  = (uint16_t) rv;
                            } else {
                                inds[i] = (uint16_t) e;
                            }
                        }
                    } else if (v32_st1 && !is_rgba && dev->r3d.vk_bgra_vtx) {
                        /* Zero-swap 32-byte native BGRA dedup */
                        vtx_mode = 4;
                        for (uint32_t i = 0; i < eff_n; i++) {
                            uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                            uint32_t e  = remap[vi];
                            if ((e & 0xffff0000u) != gen_hi) {
                                uint32_t rv  = unpacked;
                                remap[vi]    = gen_hi | rv;
                                uint32_t off = (vbase + vi * sbytes) & vram_mask;
                                uint8_t *dst = (uint8_t *) &verts32[rv];
                                if (off + 32u <= vram_size) {
#ifdef R100_HAVE_SSE2
                                    _mm_storeu_si128((__m128i *) (dst + 0), _mm_loadu_si128((const __m128i *) &vram[off]));
                                    _mm_storeu_si128((__m128i *) (dst + 16), _mm_loadu_si128((const __m128i *) &vram[off + 16]));
#else
                                    memcpy(dst, &vram[off], 32);
#endif
                                } else {
                                    radeon_mc_read_bytes(dev, dev->r3d.vb_arrays[0].addr + vi * sbytes, dst, 32u);
                                }
                                unpacked = rv + 1u;
                                inds[i]  = (uint16_t) rv;
                            } else {
                                inds[i] = (uint16_t) e;
                            }
                        }
                    } else if (!v32_st1 && !is_rgba) {
                        vtx_mode = 2;
                        for (uint32_t i = 0; i < eff_n; i++) {
                            uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                            uint32_t e  = remap[vi];
                            if ((e & 0xffff0000u) != gen_hi) {
                                uint32_t rv  = unpacked;
                                remap[vi]    = gen_hi | rv;
                                uint32_t off = (vbase + vi * sbytes) & vram_mask;
                                if (off + abytes <= vram_size)
                                    r100_unpack_vtx32_st0_bgra((const uint32_t *) &vram[off], &verts32[rv]);
                                else
                                    r100_fetch_vb_vtx32(dev, 0, 0, vi, &verts32[rv]);
                                unpacked = rv + 1u;
                                inds[i]  = (uint16_t) rv;
                            } else {
                                inds[i] = (uint16_t) e;
                            }
                        }
                    } else if (v32_st1 && !is_rgba) {
                        vtx_mode = 2;
                        for (uint32_t i = 0; i < eff_n; i++) {
                            uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                            uint32_t e  = remap[vi];
                            if ((e & 0xffff0000u) != gen_hi) {
                                uint32_t rv  = unpacked;
                                remap[vi]    = gen_hi | rv;
                                uint32_t off = (vbase + vi * sbytes) & vram_mask;
                                if (off + abytes <= vram_size)
                                    r100_unpack_vtx32_st1_bgra((const uint32_t *) &vram[off], &verts32[rv]);
                                else
                                    r100_fetch_vb_vtx32(dev, 1, 0, vi, &verts32[rv]);
                                unpacked = rv + 1u;
                                inds[i]  = (uint16_t) rv;
                            } else {
                                inds[i] = (uint16_t) e;
                            }
                        }
                    } else {
                        vtx_mode = 2;
                        for (uint32_t i = 0; i < eff_n; i++) {
                            uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                            uint32_t e  = remap[vi];
                            if ((e & 0xffff0000u) != gen_hi) {
                                uint32_t rv  = unpacked;
                                remap[vi]    = gen_hi | rv;
                                uint32_t off = (vbase + vi * sbytes) & vram_mask;
                                if (off + abytes <= vram_size)
                                    r100_unpack_vtx32(v32_st1, 1, (const uint32_t *) &vram[off], &verts32[rv]);
                                else
                                    r100_fetch_vb_vtx32(dev, v32_st1, 1, vi, &verts32[rv]);
                                unpacked = rv + 1u;
                                inds[i]  = (uint16_t) rv;
                            } else {
                                inds[i] = (uint16_t) e;
                            }
                        }
                    }
                } else if (can_v40 && fast_vram1 && asize >= 10u) {
                    /* Zero-swap 40-byte native BGRA dedup fallback for sparse ST0+ST1+ST2 meshes */
                    const uint8_t *vram      = dev->svga.vram;
                    uint32_t       vram_mask = dev->vram_mask;
                    uint32_t       vram_size = dev->vram_size;
                    vtx_mode                 = 5;
                    uint8_t *verts40         = (uint8_t *) dev->r3d.scratch_verts;
                    for (uint32_t i = 0; i < eff_n; i++) {
                        uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                        uint32_t e  = remap[vi];
                        if ((e & 0xffff0000u) != gen_hi) {
                            uint32_t rv  = unpacked;
                            remap[vi]    = gen_hi | rv;
                            uint32_t off = (vbase + vi * sbytes) & vram_mask;
                            uint8_t *dst = verts40 + rv * 40u;
                            if (off + 40u <= vram_size) {
#ifdef R100_HAVE_SSE2
                                _mm_storeu_si128((__m128i *) (dst + 0), _mm_loadu_si128((const __m128i *) &vram[off]));
                                _mm_storeu_si128((__m128i *) (dst + 16), _mm_loadu_si128((const __m128i *) &vram[off + 16]));
                                memcpy(dst + 32, &vram[off + 32], 8);
#else
                                memcpy(dst, &vram[off], 40);
#endif
                            } else {
                                radeon_mc_read_bytes(dev, dev->r3d.vb_arrays[0].addr + vi * sbytes, dst, 40u);
                            }
                            unpacked = rv + 1u;
                            inds[i]  = (uint16_t) rv;
                        } else {
                            inds[i] = (uint16_t) e;
                        }
                    }
                } else if (use_compact && fast_vram1) {
                    const uint8_t *vram      = dev->svga.vram;
                    uint32_t       vram_mask = dev->vram_mask;
                    uint32_t       vram_size = dev->vram_size;
                    int            kind      = r100_vtx64_classify(vtx_fmt, asize);
                    for (uint32_t i = 0; i < eff_n; i++) {
                        uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                        uint32_t e  = remap[vi];
                        if ((e & 0xffff0000u) != gen_hi) {
                            uint32_t rv  = unpacked;
                            remap[vi]    = gen_hi | rv;
                            uint32_t off = (vbase + vi * sbytes) & vram_mask;
                            if (off + abytes <= vram_size)
                                r100_unpack_vtx64_kind(kind, is_rgba, vtx_fmt, vf_cntl, (const uint32_t *) &vram[off], asize, &verts64[rv]);
                            else
                                r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts64[rv]);
                            unpacked = rv + 1u;
                            inds[i]  = (uint16_t) rv;
                        } else {
                            inds[i] = (uint16_t) e;
                        }
                    }
                } else {
                    for (uint32_t i = 0; i < eff_n; i++) {
                        uint32_t vi = (i < n_in) ? (uint32_t) ibp[i] : 0u;
                        uint32_t e  = remap[vi];
                        if ((e & 0xffff0000u) != gen_hi) {
                            uint32_t rv = unpacked;
                            remap[vi]   = gen_hi | rv;
                            if (use_compact) {
                                r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts64[rv]);
                            } else if (fast_vram1) {
                                uint32_t off = (vbase + vi * sbytes) & dev->vram_mask;
                                if (off + abytes <= dev->vram_size)
                                    r100_unpack_vertex_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts[rv]);
                                else
                                    r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts[rv]);
                            } else {
                                r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts[rv]);
                            }
                            unpacked = rv + 1u;
                            inds[i]  = (uint16_t) rv;
                        } else {
                            inds[i] = (uint16_t) e;
                        }
                    }
                }
                } /* end if (direct_vptr == NULL) */
            } else {
                /* 32-bit indices: 512-entry direct-mapped vertex dedup cache */
                uint32_t tag[512];
                uint16_t slot_v[512];
                memset(tag, 0xff, sizeof(tag));
                for (uint32_t i = 0; i < eff_n; i++) {
                    uint32_t vi = (i < ib_dw) ? ib_src[i] : 0u;
                    uint32_t s  = vi & 511u;
                    if (tag[s] != vi) {
                        tag[s]    = vi;
                        slot_v[s] = (uint16_t) unpacked;
                        if (use_compact) {
                            if (fast_vram1) {
                                uint32_t off = (vbase + vi * sbytes) & dev->vram_mask;
                                if (off + abytes <= dev->vram_size)
                                    r100_unpack_vtx64_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts64[unpacked]);
                                else
                                    r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts64[unpacked]);
                            } else {
                                r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts64[unpacked]);
                            }
                        } else if (fast_vram1) {
                            uint32_t off = (vbase + vi * sbytes) & dev->vram_mask;
                            if (off + abytes <= dev->vram_size)
                                r100_unpack_vertex_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts[unpacked]);
                            else
                                r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts[unpacked]);
                        } else {
                            r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts[unpacked]);
                        }
                        unpacked++;
                    }
                    inds[i] = slot_v[s];
                }
            }
            pre_indexed = 1;
            pre_inds    = eff_n;
        } else {
            for (uint32_t i = 0; i < nverts; i++) {
                uint32_t vi = 0;
                if (ib_dw > 0u) {
                    if (idx32) {
                        vi = (i < ib_dw) ? ib_src[i] : 0u;
                    } else {
                        uint32_t idx16 = i + skip;
                        uint32_t dw_i  = idx16 >> 1;
                        uint32_t word  = (dw_i < ib_dw) ? ib_src[dw_i] : 0u;
                        vi             = (idx16 & 1u) ? (word >> 16) : (word & 0xffffu);
                    }
                }
                if (use_compact) {
                    if (fast_vram1) {
                        uint32_t off = (vbase + vi * sbytes) & dev->vram_mask;
                        if (off + abytes <= dev->vram_size)
                            r100_unpack_vtx64_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts64[i]);
                        else
                            r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts64[i]);
                    } else {
                        r100_fetch_vb_vtx64(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts64[i]);
                    }
                } else if (fast_vram1) {
                    uint32_t off = (vbase + vi * sbytes) & dev->vram_mask;
                    if (off + abytes <= dev->vram_size)
                        r100_unpack_vertex_fast(vtx_fmt, vf_cntl, (const uint32_t *) &dev->svga.vram[off], asize, &verts[i]);
                    else
                        r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, 0, 0, &verts[i]);
                } else {
                    r100_fetch_vb_vertex(dev, vtx_fmt, vf_cntl, vi, use_gen_vb, gen_vb_addr, &verts[i]);
                }
            }
            unpacked = nverts;
        }
    }

    if (unpacked == 0u)
        return;

    /* Assemble indices / primitives */
    uint32_t num_inds  = pre_indexed ? pre_inds : 0u;
    uint32_t out_verts = unpacked;
    uint32_t vk_prim   = prim_type;

    if (pre_indexed) {
        if (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG)
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
        else if (prim_type == RADEON_VF_PRIM_TYPE_POLYGON)
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_FAN;
        if ((vk_prim == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST || vk_prim == RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP
             || vk_prim == RADEON_VF_PRIM_TYPE_TRIANGLE_FAN) && num_inds < 3u)
            return;
    } else switch (prim_type) {
        case RADEON_VF_PRIM_TYPE_POINT_LIST:
        case RADEON_VF_PRIM_TYPE_POINT_LIST_3:
        case RADEON_VF_PRIM_TYPE_LINE_LIST:
        case RADEON_VF_PRIM_TYPE_LINE_LIST_3:
        case RADEON_VF_PRIM_TYPE_LINE_STRIP:
            /* Non-indexed direct draw */
            num_inds = 0;
            break;

        case RADEON_VF_PRIM_TYPE_LINE_LOOP:
            vk_prim = RADEON_VF_PRIM_TYPE_LINE_LIST;
            for (uint32_t i = 0; i < unpacked; i++) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) ((i + 1u) % unpacked);
            }
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_LIST:
        case RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG:
            vk_prim   = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            out_verts = unpacked - (unpacked % 3u);
            num_inds  = 0;
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_FAN:
        case RADEON_VF_PRIM_TYPE_POLYGON:
            vk_prim  = RADEON_VF_PRIM_TYPE_TRIANGLE_FAN;
            num_inds = 0;
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP:
            vk_prim  = RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP;
            num_inds = 0;
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_QUAD_LIST:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            for (uint32_t i = 0; i + 3u < unpacked; i += 4u) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 1u);
                inds[num_inds++] = (uint16_t) (i + 2u);
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 2u);
                inds[num_inds++] = (uint16_t) (i + 3u);
            }
            break;

        case RADEON_VF_PRIM_TYPE_QUAD_STRIP:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            for (uint32_t i = 0; i + 3u < unpacked; i += 2u) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 1u);
                inds[num_inds++] = (uint16_t) (i + 3u);
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 3u);
                inds[num_inds++] = (uint16_t) (i + 2u);
            }
            break;

        case RADEON_VF_PRIM_TYPE_RECTANGLE_LIST:
            for (uint32_t i = 0; i + 2u < unpacked; i += 3u) {
                const radeon_vk_vertex_t *v0 = &verts[i + 0u];
                const radeon_vk_vertex_t *v1 = &verts[i + 1u];
                const radeon_vk_vertex_t *v2 = &verts[i + 2u];
                uint32_t                  i3 = out_verts++;

                /* Detect which vertex is the 90-degree corner of the rectangle */
                int v0_v1_axis = (fabsf(v0->pos[0] - v1->pos[0]) < 1e-3f || fabsf(v0->pos[1] - v1->pos[1]) < 1e-3f);
                int v1_v2_axis = (fabsf(v1->pos[0] - v2->pos[0]) < 1e-3f || fabsf(v1->pos[1] - v2->pos[1]) < 1e-3f);
                int v0_v2_axis = (fabsf(v0->pos[0] - v2->pos[0]) < 1e-3f || fabsf(v0->pos[1] - v2->pos[1]) < 1e-3f);

                if (v0_v1_axis && v1_v2_axis) {
                    /* v1 is corner, v0..v2 is diagonal */
                    r100_synth_rect_v3(v0, v1, v2, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) i3;
                } else if (v0_v1_axis && v0_v2_axis) {
                    /* v0 is corner, v1..v2 is diagonal */
                    r100_synth_rect_v3(v1, v0, v2, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) i3;
                } else {
                    /* v2 is corner (or general parallelogram): v0..v1 diagonal */
                    r100_synth_rect_v3(v0, v2, v1, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) i3;
                }
            }
            break;

        default:
            return;
    }

    dev->r3d.draw_count++;
    if (radeon_do_log) {
        if (!using_wc_vb) {
        const uint8_t *dvp    = (vtx_mode >= 3) ? (const uint8_t *) (direct_vptr ? direct_vptr : dev->r3d.scratch_verts) : NULL;
        const float   *v0_pos = dvp ? (const float *) dvp
            : ((vtx_mode == 2) ? verts32[0].pos : ((vtx_mode == 1) ? verts64[0].pos : verts[0].pos));
        float          v0_w   = (vtx_mode >= 2) ? 1.0f : ((vtx_mode == 1) ? verts64[0].pos[3] : verts[0].pos[3]);
        const float   *v0_tc0 = dvp ? (const float *) (dvp + 16)
            : ((vtx_mode == 2) ? verts32[0].tc0 : ((vtx_mode == 1) ? verts64[0].tc0 : verts[0].tc0));
        uint32_t       dstr   = (vtx_mode == 3) ? 24u : ((vtx_mode == 5) ? 40u : 32u);
        const float   *vl_pos = dvp ? (const float *) (dvp + (out_verts - 1u) * dstr)
            : ((vtx_mode == 2) ? verts32[out_verts - 1u].pos : ((vtx_mode == 1) ? verts64[out_verts - 1u].pos : verts[out_verts - 1u].pos));

        if (dev->r3d.draw_count <= 24u) {
            radeon_log("RADEON 3D DRAW #%llu: op=0x%02x fmt=0x%08x vfc=0x%08x prim=%u walk=%u nv=%u ni=%u tcl=%d "
                       "pp=0x%08x rb=0x%08x se=0x%08x cf=0x%08x cb0=0x%08x t0=0x%08x(%08x) "
                       "v0=(%.2f,%.2f,%.2f,%.2f) uv0=(%.2f,%.2f)\n",
                       (unsigned long long) dev->r3d.draw_count, op, vtx_fmt, vf_cntl,
                       prim_type, prim_walk, out_verts, num_inds, tcl_en,
                       dev->r3d.pp_cntl, dev->r3d.rb3d_cntl, dev->r3d.se_cntl, dev->r3d.se_coord_fmt,
                       dev->r3d.tex[0].cblend, dev->r3d.tex[0].format, dev->r3d.tex[0].offset,
                       v0_pos[0], v0_pos[1], v0_pos[2], v0_w,
                       v0_tc0[0], v0_tc0[1]);
        }

        if (tcl_en) {
            static uint32_t tcl_logs = 0;
            if (tcl_logs < 4u) {
                tcl_logs++;
                radeon_log("RADEON TCL[%u]: lm=0x%08x l01=0x%08x sel=0x%08x ms0=0x%08x ms1=0x%08x "
                           "ga=(%.2f,%.2f,%.2f) l0d=(%.2f,%.2f,%.2f) md=(%.2f,%.2f,%.2f)\n",
                           tcl_logs, dev->r3d.tcl_light_model_ctl, dev->r3d.tcl_per_light_ctl[0],
                           dev->r3d.tcl_output_vtx_sel, dev->r3d.tcl_matrix_select[0],
                           dev->r3d.tcl_matrix_select[1],
                           dev->r3d.tcl_vec[122][0], dev->r3d.tcl_vec[122][1], dev->r3d.tcl_vec[122][2],
                           dev->r3d.tcl_vec[72][0], dev->r3d.tcl_vec[72][1], dev->r3d.tcl_vec[72][2],
                           dev->r3d.tcl_mat_diffuse[0], dev->r3d.tcl_mat_diffuse[1], dev->r3d.tcl_mat_diffuse[2]);
            }
        }

        if (dev->r3d.rb3d_cntl & RADEON_Z_ENABLE) {
            static uint32_t zdraw_logs = 0;
            if (zdraw_logs < 6u) {
                zdraw_logs++;
                uint32_t mp0 = (dev->r3d.tcl_matrix_select[1] & 15u) * 4u;
                radeon_log("RADEON 3D ZDRAW[%u]: op=0x%02x pp=0x%08x misc=0x%08x rb=0x%08x zs=0x%08x bl=0x%08x "
                           "col=0x%08x(p=%u) zb=0x%08x(p=%u) ab0=0x%08x "
                           "mp0_r0=(%.2f,%.2f,%.2f,%.2f) vp=(%.1f,%.1f + %.1f,%.1f) "
                           "v0=(%.1f,%.1f,%.1f) v3=(%.1f,%.1f,%.1f)\n",
                           zdraw_logs, op, dev->r3d.pp_cntl, dev->r3d.pp_misc, dev->r3d.rb3d_cntl,
                           dev->r3d.rb3d_zstencilcntl, dev->r3d.rb3d_blendcntl,
                           dev->r3d.rb3d_coloroffset, dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK,
                           dev->r3d.rb3d_depthoffset, dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK,
                           dev->r3d.tex[0].ablend,
                           dev->r3d.tcl_vec[mp0][0], dev->r3d.tcl_vec[mp0][1],
                           dev->r3d.tcl_vec[mp0][2], dev->r3d.tcl_vec[mp0][3],
                           r100_u32_to_f32(dev->r3d.se_vport_xscale), r100_u32_to_f32(dev->r3d.se_vport_yscale),
                           r100_u32_to_f32(dev->r3d.se_vport_xoffset), r100_u32_to_f32(dev->r3d.se_vport_yoffset),
                           v0_pos[0], v0_pos[1], v0_pos[2],
                           vl_pos[0], vl_pos[1], vl_pos[2]);
            }
        }

        if (prim_walk == RADEON_VF_PRIM_WALK_IND && inline_cnt == 0u) {
            static uint32_t ind_draw_logs = 0;
            if (ind_draw_logs < 12u) {
                ind_draw_logs++;
                uint32_t mp0 = (dev->r3d.tcl_matrix_select[1] & 15u) * 4u;
                radeon_log("RADEON 3D IB_DRAW[%u]: op=0x%02x fmt=0x%08x vfc=0x%08x prim=%u nv=%u tcl=%d "
                           "vb0=0x%08x ib=0x%08x(sk=%u) pp=0x%08x rb=0x%08x zs=0x%08x se=0x%08x "
                           "mp0_r0=(%.2f,%.2f,%.2f,%.2f) v0=(%.2f,%.2f,%.2f) uv0=(%.2f,%.2f)\n",
                           ind_draw_logs, op, vtx_fmt, vf_cntl, prim_type, out_verts, tcl_en,
                           dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].addr : 0u,
                           dev->r3d.indx_buf_addr, dev->r3d.indx_buf_skip,
                           dev->r3d.pp_cntl, dev->r3d.rb3d_cntl, dev->r3d.rb3d_zstencilcntl, dev->r3d.se_cntl,
                           dev->r3d.tcl_vec[mp0][0], dev->r3d.tcl_vec[mp0][1],
                           dev->r3d.tcl_vec[mp0][2], dev->r3d.tcl_vec[mp0][3],
                           v0_pos[0], v0_pos[1], v0_pos[2],
                           v0_tc0[0], v0_tc0[1]);
            }
        }

        if (tcl_en && out_verts >= 6u
            && (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST
                || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP
                || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FAN)) {
            static uint32_t mesh_logs = 0;
            if (mesh_logs < 16u) {
                mesh_logs++;
                uint32_t mp0 = (dev->r3d.tcl_matrix_select[1] & 15u) * 4u;
                float    vx  = v0_pos[0];
                float    vy  = v0_pos[1];
                float    vz  = v0_pos[2];
                float    vw  = (dev->r3d.tcl_ucp_vert_blend_ctl & (1u << 31)) ? 1.0f : v0_w;
                float    cx  = dev->r3d.tcl_vec[mp0 + 0u][0] * vx + dev->r3d.tcl_vec[mp0 + 0u][1] * vy
                             + dev->r3d.tcl_vec[mp0 + 0u][2] * vz + dev->r3d.tcl_vec[mp0 + 0u][3] * vw;
                float    cy  = dev->r3d.tcl_vec[mp0 + 1u][0] * vx + dev->r3d.tcl_vec[mp0 + 1u][1] * vy
                             + dev->r3d.tcl_vec[mp0 + 1u][2] * vz + dev->r3d.tcl_vec[mp0 + 1u][3] * vw;
                float    cz  = dev->r3d.tcl_vec[mp0 + 2u][0] * vx + dev->r3d.tcl_vec[mp0 + 2u][1] * vy
                             + dev->r3d.tcl_vec[mp0 + 2u][2] * vz + dev->r3d.tcl_vec[mp0 + 2u][3] * vw;
                float    cw  = dev->r3d.tcl_vec[mp0 + 3u][0] * vx + dev->r3d.tcl_vec[mp0 + 3u][1] * vy
                             + dev->r3d.tcl_vec[mp0 + 3u][2] * vz + dev->r3d.tcl_vec[mp0 + 3u][3] * vw;
                float    iw  = (fabsf(cw) > 1e-6f) ? (1.0f / cw) : 0.0f;
                radeon_log("RADEON 3D MESH[%u]: op=0x%02x fmt=0x%08x vfc=0x%08x prim=%u walk=%u nv=%u ni=%u "
                           "vb0=0x%08x(%u,%u) pp=0x%08x misc=0x%08x rb=0x%08x zs=0x%08x bl=0x%08x se=0x%08x "
                           "ucp=0x%08x sel=0x%08x lm=0x%08x v0=(%.2f,%.2f,%.2f,%.2f) clip=(%.2f,%.2f,%.2f,%.2f) ndc=(%.2f,%.2f,%.2f)\n",
                           mesh_logs, op, vtx_fmt, vf_cntl, prim_type, prim_walk, out_verts, num_inds,
                           dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].addr : 0u,
                           dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].asize : 0u,
                           dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].stride : 0u,
                           dev->r3d.pp_cntl, dev->r3d.pp_misc, dev->r3d.rb3d_cntl,
                           dev->r3d.rb3d_zstencilcntl, dev->r3d.rb3d_blendcntl, dev->r3d.se_cntl,
                           dev->r3d.tcl_ucp_vert_blend_ctl, dev->r3d.tcl_output_vtx_sel,
                           dev->r3d.tcl_light_model_ctl,
                           vx, vy, vz, vw, cx, cy, cz, cw, cx * iw, cy * iw, cz * iw);
            }
        }

        if (!use_gen_vb
            && (prim_walk == RADEON_VF_PRIM_WALK_LIST || prim_walk == RADEON_VF_PRIM_WALK_IND)
            && dev->r3d.num_vb_arrays > 0u && dev->r3d.vb_arrays[0].addr < 0x10000000u) {
            static uint32_t low_vb_logs = 0;
            if (low_vb_logs < 8u) {
                low_vb_logs++;
                radeon_log("RADEON 3D LOW_VB[%u]: op=0x%02x walk=%u nv=%u vb0=0x%08x(asz=%u,str=%u) fmt=0x%08x v0=(%.2f,%.2f,%.2f)\n",
                           low_vb_logs, op, prim_walk, out_verts,
                           dev->r3d.vb_arrays[0].addr, dev->r3d.vb_arrays[0].asize,
                           dev->r3d.vb_arrays[0].stride, vtx_fmt,
                           v0_pos[0], v0_pos[1], v0_pos[2]);
            }
        }
        } /* end if (!using_wc_vb) */

        dev->r3d.perf_unpack_us += (plat_get_ns() - t_upk0) / 1000u;
    }

    if (num_inds > 0u || out_verts > 0u) {
        const void     *vptr = direct_vptr ? direct_vptr
            : ((vtx_mode == 1) ? (const void *) verts64 : dev->r3d.scratch_verts);
        const uint16_t *iptr = (num_inds > 0u) ? (direct_iptr ? direct_iptr : inds) : NULL;
        radeon_vk_draw(dev, vk_prim, tcl_en, vtx_mode,
                       vptr, out_verts, iptr, num_inds, direct_vbias);
    }
}

/* ------------------------------------------------------------------ */
/* R200 (Radeon 8500) Vertex Stream Unpacking & Primitive Assembly.   */
/* ------------------------------------------------------------------ */
static uint32_t
r200_vtx_dwords(uint32_t fmt0, uint32_t fmt1)
{
    uint32_t n = 2u; /* XY */
    if (fmt0 & R200_VTX_Z0)            n += 1u;
    if (fmt0 & R200_VTX_W0)            n += 1u;
    n += (fmt0 >> R200_VTX_WEIGHT_COUNT_SHIFT) & 7u;
    if (fmt0 & R200_VTX_PV_MATRIX_SEL) n += 1u;
    if (fmt0 & R200_VTX_N0)            n += 3u;
    if (fmt0 & R200_VTX_POINT_SIZE)    n += 1u;
    if (fmt0 & R200_VTX_DISCRETE_FOG)  n += 1u;
    if (fmt0 & R200_VTX_SHININESS_0)   n += 1u;
    if (fmt0 & R200_VTX_SHININESS_1)   n += 1u;
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t c = (fmt0 >> (R200_VTX_COLOR_0_SHIFT + 2u * i)) & 3u;
        if (c == 1u)      n += 1u;
        else if (c == 2u) n += 3u;
        else if (c == 3u) n += 4u;
    }
    for (uint32_t i = 0; i < 6u; i++) {
        uint32_t tc = (fmt1 >> (i * 3u)) & 7u;
        if (tc <= 4u)
            n += tc;
    }
    if (fmt0 & R200_VTX_XY1)           n += 2u;
    if (fmt0 & R200_VTX_Z1)            n += 1u;
    if (fmt0 & R200_VTX_W1)            n += 1u;
    if (fmt0 & R200_VTX_N1)            n += 3u;
    return n;
}

static uint32_t
r200_prog_stream_dwords(const radeon_t *dev)
{
    uint32_t n = 0u;
    for (uint32_t e = 0; e < 16u; e++) {
        uint32_t word = dev->r200.vap_prog_stream_cntl[e >> 1];
        uint32_t ent  = (e & 1u) ? (word >> 16) : (word & 0xffffu);
        uint32_t dt   = ent & 0x0fu;
        uint32_t skip = (ent >> 4) & 0x0fu;
        switch (dt) {
            case 0u: n += 1u; break; /* FLOAT_1 */
            case 1u: n += 2u; break; /* FLOAT_2 */
            case 2u: n += 3u; break; /* FLOAT_3 */
            case 3u: n += 4u; break; /* FLOAT_4 */
            case 4u: n += 1u; break; /* BYTE (4x u8/s8) */
            case 5u: n += 1u; break; /* D3DCOLOR */
            case 6u: n += 1u; break; /* SHORT_2 */
            case 7u: n += 2u; break; /* SHORT_4 */
            case 8u: n += 3u; break; /* VECTOR_3_TTT */
            case 9u: n += 3u; break; /* VECTOR_3_EET */
            default: n += 1u; break;
        }
        n += skip;
        if (ent & (1u << 13)) /* LAST_VEC */
            break;
    }
    return n;
}

static float
r200_psc_swiz(const float v[4], uint32_t sel)
{
    switch (sel & 7u) {
        case 0u: return v[0];
        case 1u: return v[1];
        case 2u: return v[2];
        case 3u: return v[3];
        case 4u: return 0.0f;
        default: return 1.0f;
    }
}

static const radeon_r200_vertex_t r200_def_vtx = {
    .attr = {
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  0: POS0 */
        { 0.0f, 0.0f, 1.0f, 1.0f }, /*  1: NORM0 */
        { 1.0f, 1.0f, 1.0f, 1.0f }, /*  2: COLOR0 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  3: COLOR1 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  4: COLOR2 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  5: COLOR3 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  6: TEX0 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  7: TEX1 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  8: TEX2 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /*  9: TEX3 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /* 10: TEX4 */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /* 11: TEX5 */
        { 1.0f, 0.0f, 0.0f, 0.0f }, /* 12: WEIGHTS */
        { 0.0f, 0.0f, 0.0f, 1.0f }, /* 13: POS1 */
        { 1.0f, 0.0f, 0.0f, 0.0f }, /* 14: PTSZ / SHIN / PVMS */
        { 1.0f, 0.0f, 0.0f, 1.0f }, /* 15: DISCRETE_FOG */
    }
};

static void
r200_unpack_vertex(const radeon_t *dev, uint32_t fmt0, uint32_t fmt1, uint32_t vf_cntl,
                   const uint32_t *dw, uint32_t n_dw, radeon_r200_vertex_t *out_v)
{
    /* Ultra-fast paths for the two dominant Catalyst 6.2 OpenGL PSC layouts:
       (a) POS3f + RGBA8n + TC0_2f (psc0=0x82044002, psc1=0x00006601, ext=0)
       (b) POS3f + RGBA8n + TC0_2f + TC1_2f (psc0=0x82044002, psc1=0x67010601, ext=0) */
    if ((vf_cntl & R200_VF_PROG_STREAM_ENA)
        && dev->r200.vap_prog_stream_cntl[0] == 0x82044002u
        && dev->r200.vap_prog_stream_cntl_ext[0] == 0u
        && dev->r200.vap_prog_stream_cntl_ext[1] == 0u) {
        uint32_t psc1 = dev->r200.vap_prog_stream_cntl[1];
        if (((psc1 & 0xbfffu) == 0x2601u) && n_dw >= 6u) {
            *out_v = r200_def_vtx;
            out_v->attr[0][0] = r100_u32_to_f32(dw[0]);
            out_v->attr[0][1] = r100_u32_to_f32(dw[1]);
            out_v->attr[0][2] = r100_u32_to_f32(dw[2]);
            uint32_t c        = dw[3];
            out_v->attr[2][0] = r100_u8_to_f32[c & 0xffu];
            out_v->attr[2][1] = r100_u8_to_f32[(c >> 8) & 0xffu];
            out_v->attr[2][2] = r100_u8_to_f32[(c >> 16) & 0xffu];
            out_v->attr[2][3] = r100_u8_to_f32[(c >> 24) & 0xffu];
            out_v->attr[6][0] = r100_u32_to_f32(dw[4]);
            out_v->attr[6][1] = r100_u32_to_f32(dw[5]);
            return;
        }
        if (((psc1 & 0xbfffbfffu) == 0x27010601u) && n_dw >= 8u) {
            *out_v = r200_def_vtx;
            out_v->attr[0][0] = r100_u32_to_f32(dw[0]);
            out_v->attr[0][1] = r100_u32_to_f32(dw[1]);
            out_v->attr[0][2] = r100_u32_to_f32(dw[2]);
            uint32_t c        = dw[3];
            out_v->attr[2][0] = r100_u8_to_f32[c & 0xffu];
            out_v->attr[2][1] = r100_u8_to_f32[(c >> 8) & 0xffu];
            out_v->attr[2][2] = r100_u8_to_f32[(c >> 16) & 0xffu];
            out_v->attr[2][3] = r100_u8_to_f32[(c >> 24) & 0xffu];
            out_v->attr[6][0] = r100_u32_to_f32(dw[4]);
            out_v->attr[6][1] = r100_u32_to_f32(dw[5]);
            out_v->attr[7][0] = r100_u32_to_f32(dw[6]);
            out_v->attr[7][1] = r100_u32_to_f32(dw[7]);
            return;
        }
    }

    radeon_r200_vertex_t tmp     = r200_def_vtx;
    uint32_t             p       = 0u;
    int                  is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);
    int                  pvs_en  = !!((dev->r200.se_vap_cntl & (R200_VAP_TCL_ENABLE | R200_VAP_PROG_VTX_SHADER_ENABLE))
                                      == (R200_VAP_TCL_ENABLE | R200_VAP_PROG_VTX_SHADER_ENABLE));

#define R2_NEXT_U() ((p < n_dw) ? dw[p++] : 0u)
#define R2_NEXT_F() r100_u32_to_f32(R2_NEXT_U())

    if ((vf_cntl & R200_VF_PROG_STREAM_ENA) && dev->r200.vap_prog_stream_cntl[0] != 0u) {
        for (uint32_t e = 0; e < 16u; e++) {
            uint32_t word   = dev->r200.vap_prog_stream_cntl[e >> 1];
            uint32_t ent    = (e & 1u) ? (word >> 16) : (word & 0xffffu);
            uint32_t dt     = ent & 0x0fu;
            uint32_t skip   = (ent >> 4) & 0x0fu;
            uint32_t dst    = (ent >> 8) & 0x1fu;
            int      is_sgn = !!(ent & (1u << 14));
            int      is_nrm = !!(ent & (1u << 15));
            float    v[4]   = { 0.0f, 0.0f, 0.0f, 1.0f };

            switch (dt) {
                case 0u: /* FLOAT_1 */
                    v[0] = R2_NEXT_F();
                    break;
                case 1u: /* FLOAT_2 */
                    v[0] = R2_NEXT_F();
                    v[1] = R2_NEXT_F();
                    break;
                case 2u: /* FLOAT_3 */
                    v[0] = R2_NEXT_F();
                    v[1] = R2_NEXT_F();
                    v[2] = R2_NEXT_F();
                    break;
                case 3u: /* FLOAT_4 */
                    v[0] = R2_NEXT_F();
                    v[1] = R2_NEXT_F();
                    v[2] = R2_NEXT_F();
                    v[3] = R2_NEXT_F();
                    break;
                case 4u: { /* BYTE (4x byte, little-endian RGBA order) */
                    uint32_t u = R2_NEXT_U();
                    if (!is_sgn && is_nrm) {
                        v[0] = r100_u8_to_f32[u & 0xffu];
                        v[1] = r100_u8_to_f32[(u >> 8) & 0xffu];
                        v[2] = r100_u8_to_f32[(u >> 16) & 0xffu];
                        v[3] = r100_u8_to_f32[(u >> 24) & 0xffu];
                    } else {
                        for (uint32_t c = 0; c < 4u; c++) {
                            uint8_t b = (uint8_t) ((u >> (c * 8u)) & 0xffu);
                            if (is_sgn) {
                                float s = (float) (int8_t) b;
                                v[c]    = is_nrm ? fmaxf(s * (1.0f / 127.0f), -1.0f) : s;
                            } else {
                                v[c] = (float) b;
                            }
                        }
                    }
                    break;
                }
                case 5u: { /* D3DCOLOR (BGRA u8 normalized to RGBA) */
                    uint32_t u = R2_NEXT_U();
                    v[0]       = r100_u8_to_f32[(u >> 16) & 0xffu];
                    v[1]       = r100_u8_to_f32[(u >> 8) & 0xffu];
                    v[2]       = r100_u8_to_f32[u & 0xffu];
                    v[3]       = r100_u8_to_f32[(u >> 24) & 0xffu];
                    break;
                }
                case 6u: { /* SHORT_2 */
                    uint32_t u = R2_NEXT_U();
                    for (uint32_t c = 0; c < 2u; c++) {
                        uint16_t s16 = (uint16_t) ((u >> (c * 16u)) & 0xffffu);
                        if (is_sgn) {
                            float s = (float) (int16_t) s16;
                            v[c]    = is_nrm ? fmaxf(s * (1.0f / 32767.0f), -1.0f) : s;
                        } else {
                            float s = (float) s16;
                            v[c]    = is_nrm ? (s * (1.0f / 65535.0f)) : s;
                        }
                    }
                    break;
                }
                case 7u: { /* SHORT_4 */
                    uint32_t u0 = R2_NEXT_U();
                    uint32_t u1 = R2_NEXT_U();
                    for (uint32_t c = 0; c < 4u; c++) {
                        uint32_t u   = (c < 2u) ? u0 : u1;
                        uint16_t s16 = (uint16_t) ((u >> ((c & 1u) * 16u)) & 0xffffu);
                        if (is_sgn) {
                            float s = (float) (int16_t) s16;
                            v[c]    = is_nrm ? fmaxf(s * (1.0f / 32767.0f), -1.0f) : s;
                        } else {
                            float s = (float) s16;
                            v[c]    = is_nrm ? (s * (1.0f / 65535.0f)) : s;
                        }
                    }
                    break;
                }
                case 8u: /* VECTOR_3_TTT */
                    v[0] = R2_NEXT_F();
                    v[1] = R2_NEXT_F();
                    v[2] = R2_NEXT_F();
                    v[3] = 0.0f;
                    break;
                case 9u: /* VECTOR_3_EET */
                    v[0] = R2_NEXT_F();
                    v[1] = R2_NEXT_F();
                    v[2] = R2_NEXT_F();
                    v[3] = 1.0f;
                    break;
                default:
                    v[0] = R2_NEXT_F();
                    break;
            }
            p += skip;

            if (dst < 16u) {
                uint32_t eword = dev->r200.vap_prog_stream_cntl_ext[e >> 1];
                uint32_t ext   = (e & 1u) ? (eword >> 16) : (eword & 0xffffu);
                uint32_t wena  = (ext >> 12) & 0x0fu;
                if (wena != 0u) {
                    if (wena & 1u) tmp.attr[dst][0] = r200_psc_swiz(v, (ext >> 0) & 7u);
                    if (wena & 2u) tmp.attr[dst][1] = r200_psc_swiz(v, (ext >> 3) & 7u);
                    if (wena & 4u) tmp.attr[dst][2] = r200_psc_swiz(v, (ext >> 6) & 7u);
                    if (wena & 8u) tmp.attr[dst][3] = r200_psc_swiz(v, (ext >> 9) & 7u);
                } else {
                    tmp.attr[dst][0] = v[0];
                    tmp.attr[dst][1] = v[1];
                    tmp.attr[dst][2] = v[2];
                    tmp.attr[dst][3] = v[3];
                }
            }

            if (ent & (1u << 13)) /* LAST_VEC */
                break;
        }
        *out_v = tmp;
        return;
    }

    /* Attribute slot mapping (defaults: pos=0, norm=1, col0..3=2..5, tex0..5=6..11, wgt=12, pos1=13, ptsz=14, fog=15) */
    uint32_t s_pos  = pvs_en ? (dev->r200.tcl_input_vtx_vec_addr[0] & 0x0fu) : 0u;
    uint32_t s_col0 = pvs_en ? (dev->r200.tcl_input_vtx_vec_addr[1] & 0x0fu) : 2u;
    uint32_t s_col1 = pvs_en ? ((dev->r200.tcl_input_vtx_vec_addr[1] >> 8) & 0x0fu) : 3u;
    uint32_t s_tex[6];
    if (pvs_en) {
        s_tex[0] = (dev->r200.tcl_input_vtx_vec_addr[2] >> 0) & 0x0fu;
        s_tex[1] = (dev->r200.tcl_input_vtx_vec_addr[2] >> 8) & 0x0fu;
        s_tex[2] = (dev->r200.tcl_input_vtx_vec_addr[2] >> 16) & 0x0fu;
        s_tex[3] = (dev->r200.tcl_input_vtx_vec_addr[2] >> 24) & 0x0fu;
        s_tex[4] = (dev->r200.tcl_input_vtx_vec_addr[3] >> 0) & 0x0fu;
        s_tex[5] = (dev->r200.tcl_input_vtx_vec_addr[3] >> 8) & 0x0fu;
    } else {
        for (uint32_t i = 0; i < 6u; i++)
            s_tex[i] = 6u + i;
    }

    /* Position 0: X, Y [, Z0] [, W0] */
    tmp.attr[s_pos][0] = R2_NEXT_F();
    tmp.attr[s_pos][1] = R2_NEXT_F();
    if (fmt0 & R200_VTX_Z0)
        tmp.attr[s_pos][2] = R2_NEXT_F();
    if (fmt0 & R200_VTX_W0)
        tmp.attr[s_pos][3] = R2_NEXT_F();

    /* Blend weights */
    uint32_t wcnt = (fmt0 >> R200_VTX_WEIGHT_COUNT_SHIFT) & 7u;
    for (uint32_t i = 0; i < wcnt; i++) {
        float w = R2_NEXT_F();
        if (i < 4u)
            tmp.attr[12][i] = w;
    }

    /* Per-vertex matrix select (raw uint32 bits stored in attr[14].w) */
    if (fmt0 & R200_VTX_PV_MATRIX_SEL)
        tmp.attr[14][3] = r100_u32_to_f32(R2_NEXT_U());

    /* Normal 0 */
    if (fmt0 & R200_VTX_N0) {
        tmp.attr[1][0] = R2_NEXT_F();
        tmp.attr[1][1] = R2_NEXT_F();
        tmp.attr[1][2] = R2_NEXT_F();
    }

    /* Point size, discrete fog, shininess 0/1 */
    if (fmt0 & R200_VTX_POINT_SIZE)
        tmp.attr[14][0] = R2_NEXT_F();
    if (fmt0 & R200_VTX_DISCRETE_FOG)
        tmp.attr[15][0] = R2_NEXT_F();
    if (fmt0 & R200_VTX_SHININESS_0)
        tmp.attr[14][1] = R2_NEXT_F();
    if (fmt0 & R200_VTX_SHININESS_1)
        tmp.attr[14][2] = R2_NEXT_F();

    /* Colors 0..7 */
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t cmode = (fmt0 >> (R200_VTX_COLOR_0_SHIFT + 2u * i)) & 3u;
        if (cmode == 0u)
            continue;
        uint32_t slot = (i == 0u) ? s_col0 : ((i == 1u) ? s_col1 : ((i < 4u) ? (2u + i) : 15u));
        float    c[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        if (cmode == 1u) {
            r100_unpack_pkcolor(R2_NEXT_U(), is_rgba, c);
        } else if (cmode == 2u) {
            c[0] = R2_NEXT_F();
            c[1] = R2_NEXT_F();
            c[2] = R2_NEXT_F();
            c[3] = 1.0f;
        } else {
            c[0] = R2_NEXT_F();
            c[1] = R2_NEXT_F();
            c[2] = R2_NEXT_F();
            c[3] = R2_NEXT_F();
        }
        if (i < 4u) {
            tmp.attr[slot][0] = c[0];
            tmp.attr[slot][1] = c[1];
            tmp.attr[slot][2] = c[2];
            tmp.attr[slot][3] = c[3];
        }
    }

    /* Texture coordinates 0..5 */
    for (uint32_t i = 0; i < 6u; i++) {
        uint32_t tc = (fmt1 >> (i * 3u)) & 7u;
        if (tc == 0u || tc > 4u)
            continue;
        uint32_t slot = s_tex[i];
        tmp.attr[slot][0] = (tc >= 1u) ? R2_NEXT_F() : 0.0f;
        tmp.attr[slot][1] = (tc >= 2u) ? R2_NEXT_F() : 0.0f;
        tmp.attr[slot][2] = (tc >= 3u) ? R2_NEXT_F() : 0.0f;
        tmp.attr[slot][3] = (tc >= 4u) ? R2_NEXT_F() : 1.0f;
    }

    /* Secondary position & normal */
    if (fmt0 & R200_VTX_XY1) {
        tmp.attr[13][0] = R2_NEXT_F();
        tmp.attr[13][1] = R2_NEXT_F();
    }
    if (fmt0 & R200_VTX_Z1)
        tmp.attr[13][2] = R2_NEXT_F();
    if (fmt0 & R200_VTX_W1)
        tmp.attr[13][3] = R2_NEXT_F();
    if (fmt0 & R200_VTX_N1) {
        (void) R2_NEXT_U();
        (void) R2_NEXT_U();
        (void) R2_NEXT_U();
    }

#undef R2_NEXT_F
#undef R2_NEXT_U
    *out_v = tmp;
}

static void
r200_synth_rect_v3(const radeon_r200_vertex_t *va, const radeon_r200_vertex_t *vb,
                   const radeon_r200_vertex_t *vc, radeon_r200_vertex_t *vd)
{
    *vd = *va;
    for (int i = 0; i < 16; i++) {
        if (i == 0 || (i >= 6 && i <= 11)) {
            vd->attr[i][0] = va->attr[i][0] + vc->attr[i][0] - vb->attr[i][0];
            vd->attr[i][1] = va->attr[i][1] + vc->attr[i][1] - vb->attr[i][1];
            vd->attr[i][2] = va->attr[i][2] + vc->attr[i][2] - vb->attr[i][2];
        }
    }
}

static void
r200_3d_submit_verts(radeon_t *dev, uint32_t op, uint32_t vf_cntl,
                     radeon_r200_vertex_t *verts, uint32_t unpacked)
{
    if (!dev->r3d.vk || unpacked == 0u)
        return;

    uint32_t prim_type = vf_cntl & RADEON_VF_PRIM_TYPE_MASK;
    uint32_t prim_walk = (vf_cntl >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
    int      tcl_en    = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
    uint32_t max_inds  = unpacked * 3u + 16u;

    if (max_inds > dev->r3d.scratch_inds_cap) {
        uint16_t *ni = realloc(dev->r3d.scratch_inds, max_inds * sizeof(uint16_t));
        if (!ni)
            return;
        dev->r3d.scratch_inds     = ni;
        dev->r3d.scratch_inds_cap = max_inds;
    }

    uint16_t *inds      = dev->r3d.scratch_inds;
    uint32_t  vk_prim   = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
    uint32_t  num_inds  = 0u;
    uint32_t  out_verts = unpacked;

    switch (prim_type) {
        case RADEON_VF_PRIM_TYPE_POINT_LIST:
        case RADEON_VF_PRIM_TYPE_POINT_LIST_3:
        case R200_VF_PRIM_POINT_SPRITES:
            vk_prim  = RADEON_VF_PRIM_TYPE_POINT_LIST;
            num_inds = 0u;
            break;

        case RADEON_VF_PRIM_TYPE_LINE_LIST:
        case RADEON_VF_PRIM_TYPE_LINE_LIST_3:
            vk_prim   = RADEON_VF_PRIM_TYPE_LINE_LIST;
            out_verts = unpacked - (unpacked & 1u);
            if (out_verts < 2u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_LINE_STRIP:
            vk_prim = RADEON_VF_PRIM_TYPE_LINE_STRIP;
            if (out_verts < 2u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_LINE_LOOP:
            vk_prim = RADEON_VF_PRIM_TYPE_LINE_LIST;
            for (uint32_t i = 0; i < unpacked; i++) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) ((i + 1u) % unpacked);
            }
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_LIST:
        case RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG:
            vk_prim   = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            out_verts = unpacked - (unpacked % 3u);
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_FAN:
        case RADEON_VF_PRIM_TYPE_POLYGON:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_FAN;
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP;
            if (out_verts < 3u)
                return;
            break;

        case RADEON_VF_PRIM_TYPE_QUAD_LIST:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            for (uint32_t i = 0; i + 3u < unpacked; i += 4u) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 1u);
                inds[num_inds++] = (uint16_t) (i + 2u);
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 2u);
                inds[num_inds++] = (uint16_t) (i + 3u);
            }
            break;

        case RADEON_VF_PRIM_TYPE_QUAD_STRIP:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            for (uint32_t i = 0; i + 3u < unpacked; i += 2u) {
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 1u);
                inds[num_inds++] = (uint16_t) (i + 3u);
                inds[num_inds++] = (uint16_t) i;
                inds[num_inds++] = (uint16_t) (i + 3u);
                inds[num_inds++] = (uint16_t) (i + 2u);
            }
            break;

        case RADEON_VF_PRIM_TYPE_RECTANGLE_LIST:
            vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            for (uint32_t i = 0; i + 2u < unpacked; i += 3u) {
                const radeon_r200_vertex_t *v0 = &verts[i + 0u];
                const radeon_r200_vertex_t *v1 = &verts[i + 1u];
                const radeon_r200_vertex_t *v2 = &verts[i + 2u];
                uint32_t                    i3 = out_verts++;

                int v0_v1_axis = (fabsf(v0->attr[0][0] - v1->attr[0][0]) < 1e-3f || fabsf(v0->attr[0][1] - v1->attr[0][1]) < 1e-3f);
                int v1_v2_axis = (fabsf(v1->attr[0][0] - v2->attr[0][0]) < 1e-3f || fabsf(v1->attr[0][1] - v2->attr[0][1]) < 1e-3f);
                int v0_v2_axis = (fabsf(v0->attr[0][0] - v2->attr[0][0]) < 1e-3f || fabsf(v0->attr[0][1] - v2->attr[0][1]) < 1e-3f);

                if (v0_v1_axis && v1_v2_axis) {
                    r200_synth_rect_v3(v0, v1, v2, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) i3;
                } else if (v0_v1_axis && v0_v2_axis) {
                    r200_synth_rect_v3(v1, v0, v2, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) i3;
                } else {
                    r200_synth_rect_v3(v0, v2, v1, &verts[i3]);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 2u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) (i + 0u);
                    inds[num_inds++] = (uint16_t) (i + 1u);
                    inds[num_inds++] = (uint16_t) i3;
                }
            }
            break;

        default:
            return;
    }

    /* Fast-path intercept for D3D8 & OpenGL 3D_DRAW_IMMD full-RT Z/stencil clear quads
       at the start of a pass: converts into native Vulkan vkCmdClearDepthStencilImage so
       swapping double-buffered color RTs sharing a Z-buffer skips 12 MB VRAM depth uploads. */
    if (!tcl_en && out_verts == 4u
        && (prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST
            || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP
            || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FAN
            || prim_type == RADEON_VF_PRIM_TYPE_QUAD_LIST)
        && (dev->r200.se_vte_cntl & (R200_VTX_XY_FMT | R200_VTX_Z_FMT)) == (R200_VTX_XY_FMT | R200_VTX_Z_FMT)
        && (dev->r3d.rb3d_cntl & RADEON_Z_ENABLE)
        && (dev->r3d.rb3d_zstencilcntl & RADEON_Z_WRITE_ENABLE)
        && ((dev->r3d.rb3d_zstencilcntl >> RADEON_Z_TEST_SHIFT) & 7u) == 7u
        && radeon_vk_prepare_depth_fast_clear(dev)) {
        int      s_en       = !!(dev->r3d.rb3d_cntl & RADEON_STENCIL_ENABLE);
        uint32_t s_func     = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_TEST_SHIFT) & 7u;
        uint32_t s_zpass    = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_ZPASS_SHIFT) & 7u;
        uint32_t s_wmask    = (dev->r3d.rb3d_stencilrefmask >> 24) & 0xffu;
        int      col_masked = (dev->r3d.rb3d_planemask == 0u);
        if (!col_masked && (dev->r3d.rb3d_cntl & RADEON_ALPHA_BLEND_ENABLE)) {
            uint32_t cb  = dev->r200.rb3d_cblendcntl;
            uint32_t bop = (cb >> RADEON_COMB_FCN_SHIFT) & 7u;
            uint32_t sf  = (cb >> RADEON_SRC_BLEND_SHIFT) & 63u;
            uint32_t df  = (cb >> RADEON_DST_BLEND_SHIFT) & 63u;
            if ((bop == 0u || bop == 1u) && (sf == 0u || sf == 1u || sf == 32u) && (df == 2u || df == 33u))
                col_masked = 1;
        }
        if (col_masked && (!s_en || (s_func == 7u && s_zpass == 2u && s_wmask == 0xffu))) {
            uint32_t rt_w = 0u, rt_h = 0u;
            radeon_3d_rt_dims(dev, &rt_w, &rt_h);
            int sc_ok = !(dev->r3d.pp_cntl & RADEON_SCISSOR_ENABLE);
            if (!sc_ok) {
                uint32_t sx0 = dev->r3d.re_top_left & 0x7ffu;
                uint32_t sy0 = (dev->r3d.re_top_left >> 16) & 0x7ffu;
                uint32_t sx1 = dev->r3d.re_width_height & 0x7ffu;
                uint32_t sy1 = (dev->r3d.re_width_height >> 16) & 0x7ffu;
                sc_ok        = (sx0 == 0u && sy0 == 0u
                                && (sx1 + 1u >= rt_w || (rt_w == 2048u && sx1 + 1u >= 2044u))
                                && (sy1 + 1u >= rt_h || (rt_h == 2048u && sy1 + 1u >= 2044u)));
            }
            if (sc_ok && rt_w >= 64u && rt_h >= 64u) {
                uint32_t vte  = dev->r200.se_vte_cntl;
                float    vxs  = r100_u32_to_f32(dev->r3d.se_vport_xscale);
                float    vxo  = r100_u32_to_f32(dev->r3d.se_vport_xoffset);
                float    vys  = r100_u32_to_f32(dev->r3d.se_vport_yscale);
                float    vyo  = r100_u32_to_f32(dev->r3d.se_vport_yoffset);
                float    vzs  = r100_u32_to_f32(dev->r3d.se_vport_zscale);
                float    vzo  = r100_u32_to_f32(dev->r3d.se_vport_zoffset);
                float    px[4], py[4], pz[4];
                for (uint32_t k = 0; k < 4u; k++) {
                    float sx = verts[k].attr[0][0];
                    float sy = verts[k].attr[0][1];
                    float sz = verts[k].attr[0][2];
                    if (vte & 1u) sx *= vxs;
                    if (vte & 2u) sx += vxo;
                    if (vte & 4u) sy *= vys;
                    if (vte & 8u) sy += vyo;
                    if (vte & 16u) sz *= vzs;
                    if (vte & 32u) sz += vzo;
                    px[k] = sx;
                    py[k] = sy;
                    pz[k] = sz;
                }
                float min_x = px[0], max_x = px[0], min_y = py[0], max_y = py[0];
                float z0   = pz[0];
                int   z_eq = (z0 >= 0.0f && z0 <= 1.0f);
                for (uint32_t k = 1; k < 4u; k++) {
                    if (px[k] < min_x) min_x = px[k];
                    if (px[k] > max_x) max_x = px[k];
                    if (py[k] < min_y) min_y = py[k];
                    if (py[k] > max_y) max_y = py[k];
                    if (fabsf(pz[k] - z0) > 1e-5f) z_eq = 0;
                }
                float req_x = (rt_w == 2048u) ? 2043.5f : ((float) rt_w - 0.5f);
                float req_y = (rt_h == 2048u) ? 2043.5f : ((float) rt_h - 0.5f);
                int   c00 = 0, c10 = 0, c01 = 0, c11 = 0;
                for (uint32_t k = 0; k < 4u; k++) {
                    int lo_x = (px[k] <= min_x + 0.5f);
                    int hi_x = (px[k] >= max_x - 0.5f);
                    int lo_y = (py[k] <= min_y + 0.5f);
                    int hi_y = (py[k] >= max_y - 0.5f);
                    if (lo_x && lo_y) c00 = 1;
                    if (hi_x && lo_y) c10 = 1;
                    if (lo_x && hi_y) c01 = 1;
                    if (hi_x && hi_y) c11 = 1;
                }
                if (z_eq && c00 && c10 && c01 && c11
                    && min_x <= 0.5f && min_y <= 0.5f
                    && max_x >= req_x && max_y >= req_y) {
                    uint32_t zb_off = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
                    uint32_t s_val  = s_en ? (dev->r3d.rb3d_stencilrefmask & 0xffu) : 0u;
                    dev->r3d.zb_fast_clear         = 3;
                    dev->r3d.zb_fast_clear_off     = zb_off;
                    dev->r3d.zb_fast_clear_z       = z0;
                    dev->r3d.zb_fast_clear_stencil = s_val;
                    dev->r3d.zb_dirty_from_vram    = 0;
                    radeon_vk_arm_depth_fast_clear(dev, zb_off, 3, 0u, z0, s_val);
                    dev->r3d.draw_count++;
                    return;
                }
            }
        }
    }

    dev->r3d.draw_count++;
    if (radeon_do_log && dev->r3d.draw_count <= 32u) {
        uint32_t mp0 = 0x80u + (dev->r200.tcl_matrix_sel[2] & 0x7fu) * 4u;
        if (mp0 >= R200_VS_VEC_COUNT)
            mp0 = 0x88u;
        radeon_log("R200 3D DRAW #%llu: op=0x%02x fmt=(0x%08x,0x%08x) vfc=0x%08x prim=%u walk=%u nv=%u ni=%u "
                   "col=0x%08x(p=%u) se=0x%08x vap=0x%08x vte=0x%08x pp=0x%08x ppx=0x%08x rb=0x%08x t0=(0x%08x,0x%08x) cb0=0x%08x ms2=0x%08x "
                   "mvp0=(%.2f,%.2f,%.2f,%.2f) v0=(%.2f,%.2f,%.2f,%.2f) c0=(%.2f,%.2f,%.2f,%.2f) uv0=(%.2f,%.2f)\n",
                   (unsigned long long) dev->r3d.draw_count, op,
                   dev->r200.se_vtx_fmt_0, dev->r200.se_vtx_fmt_1, vf_cntl,
                   prim_type, prim_walk, out_verts, num_inds,
                   dev->r3d.rb3d_coloroffset, dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK,
                   dev->r3d.se_cntl,
                   dev->r200.se_vap_cntl, dev->r200.se_vte_cntl,
                   dev->r3d.pp_cntl, dev->r200.pp_cntl_x, dev->r3d.rb3d_cntl,
                   dev->r200.tex[0].offset, dev->r200.tex[0].format,
                   dev->r200.stage[0].cblend, dev->r200.tcl_matrix_sel[2],
                   r100_u32_to_f32(dev->r200.tcl_vec[mp0][0]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][1]),
                   r100_u32_to_f32(dev->r200.tcl_vec[mp0][2]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][3]),
                   verts[0].attr[0][0], verts[0].attr[0][1], verts[0].attr[0][2], verts[0].attr[0][3],
                   verts[0].attr[2][0], verts[0].attr[2][1], verts[0].attr[2][2], verts[0].attr[2][3],
                   verts[0].attr[6][0], verts[0].attr[6][1]);
    }

    /* Catalyst 6.2 R200 dual-pipe color clear: splits a solid color clear horizontally
       across both render pipes at double fillrate -- the color pipe writes rows [y0, y1)
       to RB3D_COLOROFFSET while the Z pipe simultaneously writes the same clear color to
       RB3D_DEPTHOFFSET = col_off + dy * row_bytes (Z_ENABLE=1, Z_TEST=ALWAYS,
       Z_WRITE_ENABLE=0, bit 31 set, matching pitch & bpp, non-zero RB3D_PLANEMASK).
       Expand the quad vertically by +dy and mask off Z_ENABLE so Vulkan clears the full
       target without binding the color midpoint as a depth buffer. */
    uint32_t saved_rb3d_cntl = dev->r3d.rb3d_cntl;
    int      dual_pipe_clear = 0;
    if (!tcl_en && op == RADEON_PKT3_3D_DRAW_IMMD
        && prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST && out_verts == 4u
        && (dev->r3d.rb3d_cntl & (RADEON_Z_ENABLE | RADEON_STENCIL_ENABLE | RADEON_ALPHA_BLEND_ENABLE)) == RADEON_Z_ENABLE
        && dev->r3d.rb3d_planemask != 0u
        && (dev->r3d.se_cntl & RADEON_DIFFUSE_SHADE_MASK) == RADEON_DIFFUSE_SHADE_SOLID
        && !(dev->r200.se_vte_cntl & (R200_VPORT_Y_SCALE_ENA | R200_VPORT_Y_OFFSET_ENA))
        && !(dev->r3d.rb3d_zstencilcntl & RADEON_Z_WRITE_ENABLE)
        && (dev->r3d.rb3d_zstencilcntl & 0x80000000u)
        && ((dev->r3d.rb3d_zstencilcntl >> RADEON_Z_TEST_SHIFT) & 7u) == 7u) {
        uint32_t col_off = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
        uint32_t zb_off  = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
        uint32_t col_p   = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
        uint32_t zb_p    = dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK;
        uint32_t col_fmt = (dev->r3d.rb3d_cntl >> RADEON_RB3D_COLOR_FORMAT_SHIFT) & 0x0fu;
        uint32_t col_cpp = (col_fmt == RADEON_COLOR_FORMAT_RGB332 || col_fmt == RADEON_COLOR_FORMAT_Y8) ? 1u
            : ((col_fmt == RADEON_COLOR_FORMAT_RGB565 || col_fmt == RADEON_COLOR_FORMAT_ARGB1555
                || col_fmt == RADEON_COLOR_FORMAT_ARGB4444) ? 2u : 4u);
        uint32_t zb_fmt  = dev->r3d.rb3d_zstencilcntl & RADEON_DEPTH_FORMAT_MASK;
        uint32_t zb_cpp  = (zb_fmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) ? 2u : 4u;
        uint32_t row_b   = col_p * col_cpp;
        if (col_p > 0u && col_p == zb_p && col_cpp == zb_cpp && row_b > 0u
            && zb_off > col_off && ((zb_off - col_off) % row_b) == 0u
            && fabsf(verts[0].attr[0][3] - 1.0f) < 1e-4f) {
            uint32_t rt_w = 0u, rt_h = 0u;
            radeon_3d_rt_dims(dev, &rt_w, &rt_h);
            uint32_t dy    = (zb_off - col_off) / row_b;
            float    min_y = verts[0].attr[0][1];
            float    max_y = verts[0].attr[0][1];
            for (uint32_t k = 1u; k < 4u; k++) {
                if (verts[k].attr[0][1] < min_y) min_y = verts[k].attr[0][1];
                if (verts[k].attr[0][1] > max_y) max_y = verts[k].attr[0][1];
            }
            if (dy > 0u && dy <= rt_h && max_y > min_y
                && (float) dy <= (max_y - min_y) + 1.5f
                && max_y + (float) dy <= (float) rt_h + 1.5f) {
                for (uint32_t k = 0u; k < 4u; k++) {
                    if (verts[k].attr[0][1] >= max_y - 0.5f)
                        verts[k].attr[0][1] += (float) dy;
                }
                dev->r3d.rb3d_cntl &= ~RADEON_Z_ENABLE;
                dual_pipe_clear     = 1;
            }
        }
    }

    if (num_inds > 0u || out_verts > 0u) {
        radeon_vk_draw(dev, vk_prim, tcl_en, 6 /* R200 256B vertex */,
                       verts, out_verts, (num_inds > 0u) ? inds : NULL, num_inds, 0);
    }
    if (dual_pipe_clear)
        dev->r3d.rb3d_cntl = saved_rb3d_cntl;
}

static void
r200_imm_emit(radeon_t *dev)
{
    uint32_t need = dev->r200_imm.count + 2u;
    if (need > dev->r200_imm.cap) {
        uint32_t              ncap = (dev->r200_imm.cap == 0u) ? 64u : (dev->r200_imm.cap * 2u);
        while (ncap < need)
            ncap *= 2u;
        radeon_r200_vertex_t *nv = realloc(dev->r200_imm.verts, ncap * sizeof(radeon_r200_vertex_t));
        if (!nv)
            return;
        dev->r200_imm.verts = nv;
        dev->r200_imm.cap   = ncap;
    }
    uint32_t vf_cntl = dev->r200_imm.vf_cntl ? dev->r200_imm.vf_cntl : dev->r3d.se_vf_cntl;
    int      is_rgba = !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA);
    for (uint32_t ci = 0u; ci < 4u; ci++) {
        if (dev->r200_imm.pk_clr_valid[ci])
            r100_unpack_pkcolor(dev->r200_imm.pk_clr[ci], is_rgba, dev->r200_imm.attr[2u + ci]);
    }
    memcpy(dev->r200_imm.verts[dev->r200_imm.count].attr,
           dev->r200_imm.attr, sizeof(dev->r200_imm.attr));
    dev->r200_imm.count++;
}

static void
r200_imm_flush(radeon_t *dev)
{
    uint32_t cnt = dev->r200_imm.count;
    if (cnt == 0u)
        return;
    dev->r200_imm.count = 0u;
    uint32_t vf_cntl = dev->r200_imm.vf_cntl ? dev->r200_imm.vf_cntl : dev->r3d.se_vf_cntl;
    if ((vf_cntl & RADEON_VF_PRIM_TYPE_MASK) == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST) {
        uint32_t need = cnt + cnt / 3u + 2u;
        if (need > dev->r200_imm.cap) {
            radeon_r200_vertex_t *nv = realloc(dev->r200_imm.verts, need * sizeof(radeon_r200_vertex_t));
            if (!nv)
                return;
            dev->r200_imm.verts = nv;
            dev->r200_imm.cap   = need;
        }
    }
    r200_3d_submit_verts(dev, 0xffu, vf_cntl, dev->r200_imm.verts, cnt);
}

static void
r200_imm_write(radeon_t *dev, uint32_t addr, uint32_t val)
{
    float f = r100_u32_to_f32(val);
    if (addr >= 0x23a0u && addr <= 0x23fcu) {
        uint32_t off = addr - 0x23a0u;
        uint32_t u   = off >> 4;
        uint32_t c   = (off >> 2) & 3u;
        dev->r200_imm.attr[6u + u][c] = f;
        return;
    }
    if (addr >= 0x2320u && addr <= 0x235cu) {
        uint32_t off = addr - 0x2320u;
        uint32_t idx = off >> 4;
        uint32_t c   = (off >> 2) & 3u;
        if (dev->r200_imm.pk_clr_valid[idx]) {
            uint32_t vf_cntl = dev->r200_imm.vf_cntl ? dev->r200_imm.vf_cntl : dev->r3d.se_vf_cntl;
            r100_unpack_pkcolor(dev->r200_imm.pk_clr[idx], !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA),
                                dev->r200_imm.attr[2u + idx]);
            dev->r200_imm.pk_clr_valid[idx] = 0u;
        }
        dev->r200_imm.attr[2u + idx][c] = f;
        return;
    }
    if (addr >= 0x2440u && addr <= 0x245cu) {
        uint32_t off = addr - 0x2440u;
        uint32_t idx = off >> 4;
        uint32_t c   = (off >> 2) & 3u;
        if (dev->r200_imm.pk_clr_valid[idx]) {
            uint32_t vf_cntl = dev->r200_imm.vf_cntl ? dev->r200_imm.vf_cntl : dev->r3d.se_vf_cntl;
            r100_unpack_pkcolor(dev->r200_imm.pk_clr[idx], !!(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA),
                                dev->r200_imm.attr[2u + idx]);
            dev->r200_imm.pk_clr_valid[idx] = 0u;
        }
        dev->r200_imm.attr[2u + idx][c] = f;
        return;
    }
    if (addr >= 0x2460u && addr <= 0x246cu) {
        uint32_t idx = (addr - 0x2460u) >> 2;
        /* Defer packed color byte-order unpack until r200_imm_emit() so a glColor3ub()
           written before the first glBegin() (SE_VF_CNTL) uses the primitive's active
           RADEON_VF_COLOR_ORDER_RGBA bit rather than stale pre-draw SE_VF_CNTL state. */
        dev->r200_imm.pk_clr[idx]       = val;
        dev->r200_imm.pk_clr_valid[idx] = 1u;
        return;
    }
    switch (addr) {
        case 0x2300u: dev->r200_imm.attr[0][0] = f; return;
        case 0x2304u: dev->r200_imm.attr[0][1] = f; return;
        case 0x2308u: dev->r200_imm.attr[0][2] = f; return;
        case 0x230cu:
            dev->r200_imm.attr[0][3] = f;
            r200_imm_emit(dev);
            return;
        case 0x2310u: dev->r200_imm.attr[1][0] = f; return;
        case 0x2314u: dev->r200_imm.attr[1][1] = f; return;
        case 0x2318u: dev->r200_imm.attr[1][2] = f; return;
        case 0x231cu: dev->r200_imm.attr[14][3] = f; return; /* PVMS raw bits */
        case 0x2400u: dev->r200_imm.attr[14][0] = f; return; /* PNT_SPRT_SZ */
        case 0x2404u: dev->r200_imm.attr[15][0] = f; return; /* DISC_FOG */
        case 0x2408u: dev->r200_imm.attr[14][1] = f; return; /* SHININESS_0 */
        case 0x240cu: dev->r200_imm.attr[14][2] = f; return; /* SHININESS_1 */
        case 0x2410u: dev->r200_imm.attr[12][0] = f; return;
        case 0x2414u: dev->r200_imm.attr[12][1] = f; return;
        case 0x2418u: dev->r200_imm.attr[12][2] = f; return;
        case 0x241cu: dev->r200_imm.attr[12][3] = f; return;
        case 0x2420u: dev->r200_imm.attr[13][0] = f; return;
        case 0x2424u: dev->r200_imm.attr[13][1] = f; return;
        case 0x2428u: dev->r200_imm.attr[13][2] = f; return;
        case 0x242cu: dev->r200_imm.attr[13][3] = f; return;
        case 0x2480u: dev->r200_imm.attr[0][0] = f; return; /* POS_0_X_2 */
        case 0x2484u:
            dev->r200_imm.attr[0][1] = f;
            dev->r200_imm.attr[0][2] = 0.0f;
            dev->r200_imm.attr[0][3] = 1.0f;
            r200_imm_emit(dev);
            return;
        case 0x248cu:
            dev->r200_imm.pk_clr[0]       = val;
            dev->r200_imm.pk_clr_valid[0] = 1u;
            return;
        case 0x2490u: dev->r200_imm.attr[0][0] = f; return; /* POS_0_X_3 */
        case 0x2494u: dev->r200_imm.attr[0][1] = f; return; /* POS_0_Y_3 */
        case 0x2498u:
            dev->r200_imm.attr[0][2] = f;
            dev->r200_imm.attr[0][3] = 1.0f;
            r200_imm_emit(dev);
            return;
        case 0x249cu: /* END_OF_PKT */
            r200_imm_flush(dev);
            return;
        default:
            return;
    }
}

typedef struct r200_vb_cache_t {
    uint32_t       page_mc[16];
    const uint8_t *page_ptr[16];
    uint8_t        valid[16];
} r200_vb_cache_t;

static inline uint32_t
r200_fetch_vb_vertex_fast(radeon_t *dev, r200_vb_cache_t *vc, uint32_t vidx,
                          uint32_t *out_dw, uint32_t max_dw)
{
    uint32_t out = 0u;
    uint32_t na  = dev->r3d.num_vb_arrays;
    for (uint32_t a = 0; a < na; a++) {
        uint32_t asz = dev->r3d.vb_arrays[a].asize;
        if (out + asz > max_dw)
            asz = max_dw - out;
        if (asz == 0u)
            break;
        uint32_t str   = dev->r3d.vb_arrays[a].stride;
        uint32_t addr  = dev->r3d.vb_arrays[a].addr + vidx * str * 4u;
        uint32_t bytes = asz * 4u;
        uint32_t off   = addr & 0x0fffu;
        if (off + bytes <= 0x1000u) {
            uint32_t pg = addr & ~0x0fffu;
            if (!vc->valid[a] || vc->page_mc[a] != pg) {
                vc->page_mc[a]  = pg;
                vc->page_ptr[a] = radeon_mc_page_ptr(dev, pg);
                vc->valid[a]    = 1u;
            }
            if (vc->page_ptr[a]) {
                memcpy(&out_dw[out], vc->page_ptr[a] + off, bytes);
                out += asz;
                continue;
            }
        }
        radeon_mc_read_bytes(dev, addr, (uint8_t *) &out_dw[out], bytes);
        out += asz;
    }
    return out;
}

static inline uint32_t
r200_fetch_gen_vb_fast(radeon_t *dev, r200_vb_cache_t *vc, uint32_t gen_vb_addr,
                       uint32_t vtx_dw, uint32_t vidx, uint32_t *out_dw)
{
    uint32_t got   = (vtx_dw <= 64u) ? vtx_dw : 64u;
    uint32_t addr  = gen_vb_addr + vidx * vtx_dw * 4u;
    uint32_t bytes = got * 4u;
    uint32_t off   = addr & 0x0fffu;
    if (off + bytes <= 0x1000u) {
        uint32_t pg = addr & ~0x0fffu;
        if (!vc->valid[0] || vc->page_mc[0] != pg) {
            vc->page_mc[0]  = pg;
            vc->page_ptr[0] = radeon_mc_page_ptr(dev, pg);
            vc->valid[0]    = 1u;
        }
        if (vc->page_ptr[0]) {
            memcpy(out_dw, vc->page_ptr[0] + off, bytes);
            return got;
        }
    }
    radeon_mc_read_bytes(dev, addr, (uint8_t *) out_dw, bytes);
    return got;
}

static inline uint32_t
r200_get_vtx_dw(const radeon_t *dev, uint32_t fmt0, uint32_t fmt1, uint32_t vf_cntl)
{
    return ((vf_cntl & R200_VF_PROG_STREAM_ENA) && dev->r200.vap_prog_stream_cntl[0] != 0u)
        ? r200_prog_stream_dwords(dev)
        : r200_vtx_dwords(fmt0, fmt1);
}

static inline void *
r200_ensure_scratch_verts(radeon_t *dev, uint32_t need_bytes)
{
    if (need_bytes > dev->r3d.scratch_verts_cap) {
        void *nv = realloc(dev->r3d.scratch_verts, need_bytes);
        if (!nv)
            return NULL;
        dev->r3d.scratch_verts     = nv;
        dev->r3d.scratch_verts_cap = need_bytes;
    }
    return dev->r3d.scratch_verts;
}

/* Dedicated out-of-line multi-array vertex gather for Catalyst 6.2 OpenGL VBPNTR
   (3+1+2 or 3+1+2+2 separate pos3/color/uv0[/uv1] arrays, e.g. Quake 3 / Jedi Academy).
   Kept out of r200_3d_draw() so GCC keeps hot loop state in registers without stack
   spills, and packs attributes in 64-bit scalar registers before linear WC stores to
   avoid partial-store -> 16B-load forwarding stalls. */
static inline void
r200_store_vtx_q4(uint8_t *dst, uint64_t q0, uint64_t q1, uint64_t q2, uint64_t q3, int out_dw)
{
    memcpy(dst + 0, &q0, 8);
    memcpy(dst + 8, &q1, 8);
    memcpy(dst + 16, &q2, 8);
    if (out_dw == 8)
        memcpy(dst + 24, &q3, 8);
}

static inline const uint8_t *
r200_mc_contig_ptr(radeon_t *dev, uint32_t mc_addr, uint64_t span)
{
    if (__builtin_expect(span == 0u || span > 0x1000000ull || (uint64_t) mc_addr + span > 0x100000000ull, 0))
        return NULL;
    if (radeon_mc_is_vram(dev, mc_addr)) {
        uint32_t vb = radeon_mc_to_vram(dev, mc_addr);
        if ((uint64_t) vb + span <= (uint64_t) dev->vram_size)
            return &dev->svga.vram[vb];
        return NULL;
    }
    uint32_t       p_lo = mc_addr & ~0x0fffu;
    const uint8_t *base = radeon_mc_page_ptr(dev, p_lo);
    if (__builtin_expect(base == NULL, 0))
        return NULL;
    uint32_t last = mc_addr + (uint32_t) span - 1u;
    if (__builtin_expect((mc_addr ^ last) < 4096u, 1))
        return base + (mc_addr & 0x0fffu);
    uint32_t p_hi = last & ~0x0fffu;
    for (uint32_t pg = p_lo + 4096u; pg <= p_hi; pg += 4096u) {
        if (__builtin_expect(radeon_mc_page_ptr(dev, pg) != base + (pg - p_lo), 0))
            return NULL;
    }
    return base + (mc_addr & 0x0fffu);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static uint32_t
r200_fetch_fast_312x(radeon_t *dev, const uint16_t *ibp, uint32_t eff_n,
                     uint16_t *inds, uint32_t *r2_remap, uint32_t gen_hi,
                     uint8_t *v_dst_base, uint32_t out_dw, int has_a3)
{
    const uint32_t b0       = dev->r3d.vb_arrays[0].addr;
    const uint32_t s0       = dev->r3d.vb_arrays[0].stride * 4u;
    const uint32_t b1       = dev->r3d.vb_arrays[1].addr;
    const uint32_t s1       = dev->r3d.vb_arrays[1].stride * 4u;
    const uint32_t b2       = dev->r3d.vb_arrays[2].addr;
    const uint32_t s2       = dev->r3d.vb_arrays[2].stride * 4u;
    const uint32_t b3       = has_a3 ? dev->r3d.vb_arrays[3].addr : 0u;
    const uint32_t s3       = has_a3 ? (dev->r3d.vb_arrays[3].stride * 4u) : 0u;
    uint32_t       unpacked = 0u;

    /* Unified direct host-pointer fast path for both VRAM and single-page /
       physically contiguous AGP GART arrays (100% of Catalyst 6.2 OpenGL draws). */
    uint32_t min_vi, max_vi;
    r100_ib16_minmax(ibp, eff_n, &min_vi, &max_vi);
    const uint8_t *p0 = r200_mc_contig_ptr(dev, b0, (uint64_t) max_vi * s0 + 12u);
    const uint8_t *p1 = p0 ? r200_mc_contig_ptr(dev, b1, (uint64_t) max_vi * s1 + 4u) : NULL;
    const uint8_t *p2 = p1 ? r200_mc_contig_ptr(dev, b2, (uint64_t) max_vi * s2 + 8u) : NULL;
    const uint8_t *p3 = (p2 && has_a3) ? r200_mc_contig_ptr(dev, b3, (uint64_t) max_vi * s3 + 8u) : NULL;

    if (__builtin_expect(p2 != NULL && (!has_a3 || p3 != NULL), 1)) {
        if (out_dw == 8u && !has_a3 && s0 == 12u && s1 == 4u && s2 == 8u) {
            for (uint32_t i = 0; i < eff_n; i++) {
                uint32_t vi = (uint32_t) ibp[i];
                uint32_t e  = r2_remap[vi];
                if ((e & 0xffff0000u) != gen_hi) {
                    uint32_t       rv = unpacked++;
                    uint64_t       q0, q2;
                    uint32_t       zf, cf;
                    const uint8_t *sp0 = p0 + vi * 12u;
                    r2_remap[vi]       = gen_hi | rv;
                    memcpy(&q0, sp0, 8);
                    memcpy(&zf, sp0 + 8, 4);
                    memcpy(&cf, p1 + vi * 4u, 4);
                    memcpy(&q2, p2 + vi * 8u, 8);
                    uint8_t *d8 = v_dst_base + (rv << 5);
                    uint64_t q1 = (uint64_t) zf | ((uint64_t) cf << 32);
                    uint64_t q3 = 0u;
                    memcpy(d8 + 0, &q0, 8);
                    memcpy(d8 + 8, &q1, 8);
                    memcpy(d8 + 16, &q2, 8);
                    memcpy(d8 + 24, &q3, 8);
                    inds[i] = (uint16_t) rv;
                } else {
                    inds[i] = (uint16_t) e;
                }
            }
            return unpacked;
        }
        if (out_dw == 8u && has_a3 && s0 == 12u && s1 == 4u && s2 == 8u && s3 == 8u) {
            for (uint32_t i = 0; i < eff_n; i++) {
                uint32_t vi = (uint32_t) ibp[i];
                uint32_t e  = r2_remap[vi];
                if ((e & 0xffff0000u) != gen_hi) {
                    uint32_t       rv = unpacked++;
                    uint64_t       q0, q2, q3;
                    uint32_t       zf, cf;
                    const uint8_t *sp0 = p0 + vi * 12u;
                    r2_remap[vi]       = gen_hi | rv;
                    memcpy(&q0, sp0, 8);
                    memcpy(&zf, sp0 + 8, 4);
                    memcpy(&cf, p1 + vi * 4u, 4);
                    memcpy(&q2, p2 + vi * 8u, 8);
                    memcpy(&q3, p3 + vi * 8u, 8);
                    uint8_t *d8 = v_dst_base + (rv << 5);
                    uint64_t q1 = (uint64_t) zf | ((uint64_t) cf << 32);
                    memcpy(d8 + 0, &q0, 8);
                    memcpy(d8 + 8, &q1, 8);
                    memcpy(d8 + 16, &q2, 8);
                    memcpy(d8 + 24, &q3, 8);
                    inds[i] = (uint16_t) rv;
                } else {
                    inds[i] = (uint16_t) e;
                }
            }
            return unpacked;
        }
        const uint32_t sb = out_dw * 4u;
        for (uint32_t i = 0; i < eff_n; i++) {
            uint32_t vi = (uint32_t) ibp[i];
            uint32_t e  = r2_remap[vi];
            if ((e & 0xffff0000u) != gen_hi) {
                uint32_t rv = unpacked++;
                uint64_t q0, q2, q3 = 0u;
                uint32_t zf, cf;
                r2_remap[vi] = gen_hi | rv;
                memcpy(&q0, p0 + vi * s0, 8);
                memcpy(&zf, p0 + vi * s0 + 8, 4);
                memcpy(&cf, p1 + vi * s1, 4);
                memcpy(&q2, p2 + vi * s2, 8);
                if (has_a3)
                    memcpy(&q3, p3 + vi * s3, 8);
                r200_store_vtx_q4(v_dst_base + rv * sb, q0, (uint64_t) zf | ((uint64_t) cf << 32), q2, q3, (int) out_dw);
                inds[i] = (uint16_t) rv;
            } else {
                inds[i] = (uint16_t) e;
            }
        }
        return unpacked;
    }

    uint32_t       pg0 = 0xffffffffu, pg1 = 0xffffffffu, pg2 = 0xffffffffu, pg3 = 0xffffffffu;
    const uint8_t *pt0 = NULL, *pt1 = NULL, *pt2 = NULL, *pt3 = NULL;
    int            a123_aligned = ((b1 & 3u) == 0u && (s1 & 3u) == 0u
                                   && (b2 & 7u) == 0u && (s2 & 7u) == 0u
                                   && (!has_a3 || ((b3 & 7u) == 0u && (s3 & 7u) == 0u)));

    if (a123_aligned && out_dw == 8u && !has_a3) {
        /* Hot Catalyst 6.2 OpenGL 3-array path (pos3 + color + uv0 -> 32B vtx, stride 12/4/8):
           a1 (4B) and a2 (8B) are naturally aligned and never straddle a 4 KB page boundary. */
        for (uint32_t i = 0; i < eff_n; i++) {
            uint32_t vi = (uint32_t) ibp[i];
            uint32_t e  = r2_remap[vi];
            if ((e & 0xffff0000u) != gen_hi) {
                uint32_t rv = unpacked++;
                uint64_t q0, q2;
                uint32_t zf, cf;
                r2_remap[vi] = gen_hi | rv;

                uint32_t a0 = b0 + vi * s0;
                uint32_t o0 = a0 & 0x0fffu;
                if (__builtin_expect(o0 <= 0x1000u - 12u, 1)) {
                    uint32_t p0 = a0 & ~0x0fffu;
                    if (__builtin_expect(p0 != pg0, 0)) {
                        pg0 = p0;
                        pt0 = radeon_mc_page_ptr(dev, p0);
                    }
                    if (__builtin_expect(pt0 != NULL, 1)) {
                        memcpy(&q0, pt0 + o0, 8);
                        memcpy(&zf, pt0 + o0 + 8, 4);
                    } else {
                        uint32_t tmp3[3];
                        radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                        q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                        zf = tmp3[2];
                    }
                } else {
                    uint32_t tmp3[3];
                    radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                    q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                    zf = tmp3[2];
                }

                uint32_t a1 = b1 + vi * s1;
                uint32_t p1 = a1 & ~0x0fffu;
                if (__builtin_expect(p1 != pg1, 0)) {
                    pg1 = p1;
                    pt1 = radeon_mc_page_ptr(dev, p1);
                }
                if (__builtin_expect(pt1 != NULL, 1))
                    memcpy(&cf, pt1 + (a1 & 0x0fffu), 4);
                else
                    radeon_mc_read_bytes(dev, a1, (uint8_t *) &cf, 4);

                uint32_t a2 = b2 + vi * s2;
                uint32_t p2 = a2 & ~0x0fffu;
                if (__builtin_expect(p2 != pg2, 0)) {
                    pg2 = p2;
                    pt2 = radeon_mc_page_ptr(dev, p2);
                }
                if (__builtin_expect(pt2 != NULL, 1))
                    memcpy(&q2, pt2 + (a2 & 0x0fffu), 8);
                else
                    radeon_mc_read_bytes(dev, a2, (uint8_t *) &q2, 8);

                uint8_t *d8 = v_dst_base + (rv << 5);
                uint64_t q1 = (uint64_t) zf | ((uint64_t) cf << 32);
                uint64_t q3 = 0u;
                memcpy(d8 + 0, &q0, 8);
                memcpy(d8 + 8, &q1, 8);
                memcpy(d8 + 16, &q2, 8);
                memcpy(d8 + 24, &q3, 8);
                inds[i] = (uint16_t) rv;
            } else {
                inds[i] = (uint16_t) e;
            }
        }
        return unpacked;
    }

    if (a123_aligned && out_dw == 8u && has_a3) {
        /* Hot Catalyst 6.2 OpenGL 4-array lightmap path (pos3 + color + uv0 + uv1 -> 32B vtx):
           a1 (4B), a2 (8B), a3 (8B) are naturally aligned and never straddle a 4 KB page. */
        for (uint32_t i = 0; i < eff_n; i++) {
            uint32_t vi = (uint32_t) ibp[i];
            uint32_t e  = r2_remap[vi];
            if ((e & 0xffff0000u) != gen_hi) {
                uint32_t rv = unpacked++;
                uint64_t q0, q2, q3;
                uint32_t zf, cf;
                r2_remap[vi] = gen_hi | rv;

                uint32_t a0 = b0 + vi * s0;
                uint32_t o0 = a0 & 0x0fffu;
                if (__builtin_expect(o0 <= 0x1000u - 12u, 1)) {
                    uint32_t p0 = a0 & ~0x0fffu;
                    if (__builtin_expect(p0 != pg0, 0)) {
                        pg0 = p0;
                        pt0 = radeon_mc_page_ptr(dev, p0);
                    }
                    if (__builtin_expect(pt0 != NULL, 1)) {
                        memcpy(&q0, pt0 + o0, 8);
                        memcpy(&zf, pt0 + o0 + 8, 4);
                    } else {
                        uint32_t tmp3[3];
                        radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                        q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                        zf = tmp3[2];
                    }
                } else {
                    uint32_t tmp3[3];
                    radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                    q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                    zf = tmp3[2];
                }

                uint32_t a1 = b1 + vi * s1;
                uint32_t p1 = a1 & ~0x0fffu;
                if (__builtin_expect(p1 != pg1, 0)) {
                    pg1 = p1;
                    pt1 = radeon_mc_page_ptr(dev, p1);
                }
                if (__builtin_expect(pt1 != NULL, 1))
                    memcpy(&cf, pt1 + (a1 & 0x0fffu), 4);
                else
                    radeon_mc_read_bytes(dev, a1, (uint8_t *) &cf, 4);

                uint32_t a2 = b2 + vi * s2;
                uint32_t p2 = a2 & ~0x0fffu;
                if (__builtin_expect(p2 != pg2, 0)) {
                    pg2 = p2;
                    pt2 = radeon_mc_page_ptr(dev, p2);
                }
                if (__builtin_expect(pt2 != NULL, 1))
                    memcpy(&q2, pt2 + (a2 & 0x0fffu), 8);
                else
                    radeon_mc_read_bytes(dev, a2, (uint8_t *) &q2, 8);

                uint32_t a3 = b3 + vi * s3;
                uint32_t p3 = a3 & ~0x0fffu;
                if (__builtin_expect(p3 != pg3, 0)) {
                    pg3 = p3;
                    pt3 = radeon_mc_page_ptr(dev, p3);
                }
                if (__builtin_expect(pt3 != NULL, 1))
                    memcpy(&q3, pt3 + (a3 & 0x0fffu), 8);
                else
                    radeon_mc_read_bytes(dev, a3, (uint8_t *) &q3, 8);

                uint8_t *d8 = v_dst_base + (rv << 5);
                uint64_t q1 = (uint64_t) zf | ((uint64_t) cf << 32);
                memcpy(d8 + 0, &q0, 8);
                memcpy(d8 + 8, &q1, 8);
                memcpy(d8 + 16, &q2, 8);
                memcpy(d8 + 24, &q3, 8);
                inds[i] = (uint16_t) rv;
            } else {
                inds[i] = (uint16_t) e;
            }
        }
        return unpacked;
    }

    const uint32_t sb = out_dw * 4u;
    for (uint32_t i = 0; i < eff_n; i++) {
        uint32_t vi = (uint32_t) ibp[i];
        uint32_t e  = r2_remap[vi];
        if ((e & 0xffff0000u) != gen_hi) {
            uint32_t rv = unpacked++;
            uint64_t q0, q2, q3 = 0u;
            uint32_t zf, cf;
            r2_remap[vi] = gen_hi | rv;

            uint32_t a0 = b0 + vi * s0;
            uint32_t o0 = a0 & 0x0fffu;
            if (__builtin_expect(o0 <= 0x1000u - 12u, 1)) {
                uint32_t pg = a0 & ~0x0fffu;
                if (__builtin_expect(pg != pg0, 0)) {
                    pg0 = pg;
                    pt0 = radeon_mc_page_ptr(dev, pg);
                }
                if (__builtin_expect(pt0 != NULL, 1)) {
                    memcpy(&q0, pt0 + o0, 8);
                    memcpy(&zf, pt0 + o0 + 8, 4);
                } else {
                    uint32_t tmp3[3];
                    radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                    q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                    zf = tmp3[2];
                }
            } else {
                uint32_t tmp3[3];
                radeon_mc_read_bytes(dev, a0, (uint8_t *) tmp3, 12);
                q0 = (uint64_t) tmp3[0] | ((uint64_t) tmp3[1] << 32);
                zf = tmp3[2];
            }

            uint32_t a1 = b1 + vi * s1;
            uint32_t o1 = a1 & 0x0fffu;
            if (__builtin_expect(o1 <= 0x1000u - 4u, 1)) {
                uint32_t pg = a1 & ~0x0fffu;
                if (__builtin_expect(pg != pg1, 0)) {
                    pg1 = pg;
                    pt1 = radeon_mc_page_ptr(dev, pg);
                }
                if (__builtin_expect(pt1 != NULL, 1))
                    memcpy(&cf, pt1 + o1, 4);
                else
                    radeon_mc_read_bytes(dev, a1, (uint8_t *) &cf, 4);
            } else {
                radeon_mc_read_bytes(dev, a1, (uint8_t *) &cf, 4);
            }

            uint32_t a2 = b2 + vi * s2;
            uint32_t o2 = a2 & 0x0fffu;
            if (__builtin_expect(o2 <= 0x1000u - 8u, 1)) {
                uint32_t pg = a2 & ~0x0fffu;
                if (__builtin_expect(pg != pg2, 0)) {
                    pg2 = pg;
                    pt2 = radeon_mc_page_ptr(dev, pg);
                }
                if (__builtin_expect(pt2 != NULL, 1))
                    memcpy(&q2, pt2 + o2, 8);
                else
                    radeon_mc_read_bytes(dev, a2, (uint8_t *) &q2, 8);
            } else {
                radeon_mc_read_bytes(dev, a2, (uint8_t *) &q2, 8);
            }

            if (has_a3) {
                uint32_t a3 = b3 + vi * s3;
                uint32_t o3 = a3 & 0x0fffu;
                if (__builtin_expect(o3 <= 0x1000u - 8u, 1)) {
                    uint32_t pg = a3 & ~0x0fffu;
                    if (__builtin_expect(pg != pg3, 0)) {
                        pg3 = pg;
                        pt3 = radeon_mc_page_ptr(dev, pg);
                    }
                    if (__builtin_expect(pt3 != NULL, 1))
                        memcpy(&q3, pt3 + o3, 8);
                    else
                        radeon_mc_read_bytes(dev, a3, (uint8_t *) &q3, 8);
                } else {
                    radeon_mc_read_bytes(dev, a3, (uint8_t *) &q3, 8);
                }
            }
            r200_store_vtx_q4(v_dst_base + rv * sb, q0, (uint64_t) zf | ((uint64_t) cf << 32), q2, q3, (int) out_dw);
            inds[i] = (uint16_t) rv;
        } else {
            inds[i] = (uint16_t) e;
        }
    }
    return unpacked;
}

static void
r200_3d_draw(radeon_t *dev, uint32_t op, uint32_t fmt0, uint32_t fmt1, uint32_t vf_cntl,
             const uint32_t *inline_dw, uint32_t inline_cnt, int use_gen_vb, uint32_t gen_vb_addr)
{
    if (!dev->r3d.vk)
        return;

    if (dev->r200_imm.count > 0u)
        r200_imm_flush(dev);

    uint32_t prim_type = vf_cntl & RADEON_VF_PRIM_TYPE_MASK;
    uint32_t prim_walk = (vf_cntl >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
    uint32_t n_verts   = (vf_cntl >> RADEON_VF_NUM_VERTICES_SHIFT) & 0xffffu;
    int      idx_32    = !!(vf_cntl & RADEON_VF_INDEX_SIZE_32);

    if (prim_type == 0u || n_verts == 0u)
        return;

    if (dev->r200.se_vtx_fmt_0 != fmt0 || dev->r200.se_vtx_fmt_1 != fmt1) {
        dev->r200.se_vtx_fmt_0 = fmt0;
        dev->r200.se_vtx_fmt_1 = fmt1;
        dev->r3d.ubo_gen++;
    }
    dev->r3d.se_vf_cntl = vf_cntl;

    uint32_t        unpacked = 0u;
    uint32_t        tmp_dw[64];
    r200_vb_cache_t vc;

    if (prim_walk == RADEON_VF_PRIM_WALK_RING) {
        uint32_t vtx_dw = r200_get_vtx_dw(dev, fmt0, fmt1, vf_cntl);
        /* In TCL-bypass Setup Engine mode (VAP_TCL_ENABLE == 0), Catalyst 6.2 emits
           3D_DRAW_IMMD (0x29) Z-clear quads with fmt0=0x00000000 and 4-float XYZW
           post-TCL vertices (SE_TCL_OUTPUT_VTX_FMT_0 semantics). */
        if (!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE)
            && !(vf_cntl & R200_VF_PROG_STREAM_ENA)
            && (fmt0 & (R200_VTX_Z0 | R200_VTX_W0)) == 0u
            && inline_cnt >= n_verts * (vtx_dw + 2u)) {
            fmt0   |= R200_VTX_Z0 | R200_VTX_W0;
            vtx_dw += 2u;
        }
        if (!inline_dw || vtx_dw == 0u)
            return;
        uint32_t avail = inline_cnt / vtx_dw;
        if (n_verts > avail)
            n_verts = avail;
        uint32_t              max_verts = n_verts + ((prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST) ? (n_verts / 3u + 1u) : 0u);
        radeon_r200_vertex_t *verts     = (radeon_r200_vertex_t *) r200_ensure_scratch_verts(dev, max_verts * (uint32_t) sizeof(radeon_r200_vertex_t));
        if (!verts)
            return;
        for (uint32_t i = 0; i < n_verts; i++)
            r200_unpack_vertex(dev, fmt0, fmt1, vf_cntl, inline_dw + i * vtx_dw, vtx_dw, &verts[i]);
        r200_3d_submit_verts(dev, op, vf_cntl, verts, n_verts);
        return;
    } else if (prim_walk == RADEON_VF_PRIM_WALK_LIST) {
        /* Fast 24-byte compact FF TCL path for fmt=(0x00000801, 0x00000002) (palm fronds, HUD quads, billboards). */
        if (!(vf_cntl & R200_VF_PROG_STREAM_ENA)
            && !(dev->r200.se_vap_cntl & R200_VAP_PROG_VTX_SHADER_ENABLE)
            && !(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA)
            && dev->r3d.vk_bgra_vtx
            && fmt0 == 0x00000801u && fmt1 == 0x00000002u
            && prim_type != RADEON_VF_PRIM_TYPE_RECTANGLE_LIST
            && prim_type != RADEON_VF_PRIM_TYPE_LINE_LOOP
            && prim_type != RADEON_VF_PRIM_TYPE_QUAD_STRIP) {
            uint32_t vk_prim  = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            uint32_t out_n    = n_verts;
            uint32_t num_inds = 0u;
            int      ok_prim  = 1;
            switch (prim_type) {
                case RADEON_VF_PRIM_TYPE_POINT_LIST:
                case RADEON_VF_PRIM_TYPE_POINT_LIST_3:
                case R200_VF_PRIM_POINT_SPRITES:
                    vk_prim = RADEON_VF_PRIM_TYPE_POINT_LIST;
                    break;
                case RADEON_VF_PRIM_TYPE_LINE_LIST:
                case RADEON_VF_PRIM_TYPE_LINE_LIST_3:
                    vk_prim = RADEON_VF_PRIM_TYPE_LINE_LIST;
                    out_n  -= (out_n & 1u);
                    ok_prim = (out_n >= 2u);
                    break;
                case RADEON_VF_PRIM_TYPE_LINE_STRIP:
                    vk_prim = RADEON_VF_PRIM_TYPE_LINE_STRIP;
                    ok_prim = (out_n >= 2u);
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_LIST:
                case RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
                    out_n  -= (out_n % 3u);
                    ok_prim = (out_n >= 3u);
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_FAN:
                case RADEON_VF_PRIM_TYPE_POLYGON:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_FAN;
                    ok_prim = (out_n >= 3u);
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP;
                    ok_prim = (out_n >= 3u);
                    break;
                case RADEON_VF_PRIM_TYPE_QUAD_LIST:
                    vk_prim  = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
                    num_inds = (out_n / 4u) * 6u;
                    ok_prim  = (num_inds >= 6u);
                    break;
                default:
                    ok_prim = 0;
                    break;
            }
            if (ok_prim) {
                uint16_t *inds = NULL;
                if (num_inds > 0u) {
                    if (num_inds > dev->r3d.scratch_inds_cap) {
                        uint16_t *ni = realloc(dev->r3d.scratch_inds, num_inds * sizeof(uint16_t));
                        if (!ni)
                            return;
                        dev->r3d.scratch_inds     = ni;
                        dev->r3d.scratch_inds_cap = num_inds;
                    }
                    inds = dev->r3d.scratch_inds;
                    uint32_t k = 0u;
                    for (uint32_t i = 0; i + 3u < out_n; i += 4u) {
                        inds[k++] = (uint16_t) i;
                        inds[k++] = (uint16_t) (i + 1u);
                        inds[k++] = (uint16_t) (i + 2u);
                        inds[k++] = (uint16_t) i;
                        inds[k++] = (uint16_t) (i + 2u);
                        inds[k++] = (uint16_t) (i + 3u);
                    }
                }
                const void *vptr   = NULL;
                int         fast1  = (!use_gen_vb && dev->r3d.num_vb_arrays == 1u
                                      && dev->r3d.vb_arrays[0].asize == 6u);
                if (fast1 && dev->r3d.vb_arrays[0].stride == 6u
                    && radeon_mc_is_vram(dev, dev->r3d.vb_arrays[0].addr)) {
                    uint32_t vbase = radeon_mc_to_vram(dev, dev->r3d.vb_arrays[0].addr);
                    if ((uint64_t) vbase + (uint64_t) out_n * 24u <= (uint64_t) dev->vram_size)
                        vptr = &dev->svga.vram[vbase];
                }
                if (!vptr) {
                    uint8_t *dst_buf = (uint8_t *) radeon_vk_try_reserve_vb(dev, out_n, 24u, num_inds);
                    if (!dst_buf) {
                        dst_buf = (uint8_t *) r200_ensure_scratch_verts(dev, out_n * 24u);
                        if (!dst_buf)
                            return;
                    }
                    if (fast1 && dev->r3d.vb_arrays[0].stride == 6u) {
                        r200_copy_mc_to_wc(dev, dev->r3d.vb_arrays[0].addr, dst_buf, out_n * 24u);
                    } else if (fast1) {
                        uint32_t       base = dev->r3d.vb_arrays[0].addr;
                        uint32_t       strb = dev->r3d.vb_arrays[0].stride * 4u;
                        uint32_t       p_mc = 0xffffffffu;
                        const uint8_t *p_pt = NULL;
                        for (uint32_t i = 0; i < out_n; i++) {
                            uint32_t addr = base + i * strb;
                            uint32_t off  = addr & 0x0fffu;
                            if (off + 24u <= 0x1000u) {
                                uint32_t pg = addr & ~0x0fffu;
                                if (pg != p_mc) {
                                    p_mc = pg;
                                    p_pt = radeon_mc_page_ptr(dev, pg);
                                }
                                if (p_pt) {
                                    memcpy(dst_buf + i * 24u, p_pt + off, 24u);
                                    continue;
                                }
                            }
                            radeon_mc_read_bytes(dev, addr, dst_buf + i * 24u, 24u);
                        }
                    } else {
                        uint32_t vtx_dw = use_gen_vb ? r200_get_vtx_dw(dev, fmt0, fmt1, vf_cntl) : 0u;
                        memset(vc.valid, 0, sizeof(vc.valid));
                        for (uint32_t i = 0; i < out_n; i++) {
                            uint32_t got = use_gen_vb
                                ? r200_fetch_gen_vb_fast(dev, &vc, gen_vb_addr, vtx_dw, i, (uint32_t *) (dst_buf + i * 24u))
                                : r200_fetch_vb_vertex_fast(dev, &vc, i, (uint32_t *) (dst_buf + i * 24u), 6u);
                            (void) got;
                        }
                    }
                    vptr = dst_buf;
                }
                dev->r3d.draw_count++;
                int tcl_en = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
                radeon_vk_draw(dev, vk_prim, tcl_en, 12, vptr, out_n, inds, num_inds, 0);
                return;
            }
        }
        uint32_t              vtx_dw    = use_gen_vb ? r200_get_vtx_dw(dev, fmt0, fmt1, vf_cntl) : 0u;
        uint32_t              max_verts = n_verts + ((prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST) ? (n_verts / 3u + 1u) : 0u);
        radeon_r200_vertex_t *verts     = (radeon_r200_vertex_t *) r200_ensure_scratch_verts(dev, max_verts * (uint32_t) sizeof(radeon_r200_vertex_t));
        if (!verts)
            return;
        memset(vc.valid, 0, sizeof(vc.valid));
        for (uint32_t i = 0; i < n_verts; i++) {
            uint32_t got = use_gen_vb
                ? r200_fetch_gen_vb_fast(dev, &vc, gen_vb_addr, vtx_dw, i, tmp_dw)
                : r200_fetch_vb_vertex_fast(dev, &vc, i, tmp_dw, 64u);
            r200_unpack_vertex(dev, fmt0, fmt1, vf_cntl, tmp_dw, got, &verts[i]);
        }
        r200_3d_submit_verts(dev, op, vf_cntl, verts, n_verts);
        return;
    } else if (prim_walk == RADEON_VF_PRIM_WALK_IND) {
        uint32_t ib_addr = dev->r3d.indx_buf_addr;
        uint32_t ib_skip = dev->r3d.indx_buf_skip;

        /* Fast bulk-read + 16-bit single-pass vertex deduplication for native Vulkan indexed primitives. */
        int native_idx_prim = (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST
                               || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG
                               || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP
                               || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FAN
                               || prim_type == RADEON_VF_PRIM_TYPE_POLYGON
                               || prim_type == RADEON_VF_PRIM_TYPE_LINE_LIST
                               || prim_type == RADEON_VF_PRIM_TYPE_LINE_LIST_3
                               || prim_type == RADEON_VF_PRIM_TYPE_LINE_STRIP
                               || prim_type == RADEON_VF_PRIM_TYPE_POINT_LIST
                               || prim_type == RADEON_VF_PRIM_TYPE_POINT_LIST_3
                               || prim_type == R200_VF_PRIM_POINT_SPRITES);

        if (!idx_32 && native_idx_prim) {
            const uint16_t *ib16 = NULL;
            uint32_t        eff_n = n_verts;
#if defined(__GNUC__) || defined(__clang__)
            /* Hide the L2 cache miss on 64 KB ib_minmax_cache[] behind IB resolve, prim switch, and r2_vtx_mode decode. */
            if ((!inline_dw || inline_cnt == 0u) && ib_addr && eff_n > 0u) {
                uint32_t pre_mc   = ib_addr + ib_skip * 2u;
                uint32_t pre_n    = (prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_LIST || prim_type == RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG)
                    ? (eff_n - (eff_n % 3u))
                    : eff_n;
                uint32_t pre_cidx = (((pre_mc >> 2) * 2654435761u) ^ (pre_n * 2246822519u)) & 4095u;
                __builtin_prefetch(&dev->r3d.ib_minmax_cache[pre_cidx], 0, 1);
            }
#endif
            if (inline_dw && inline_cnt > 0u) {
                ib16 = (const uint16_t *) inline_dw;
                if (eff_n > inline_cnt * 2u)
                    eff_n = inline_cnt * 2u;
                ib_skip = 0u;
            } else {
                uint32_t need_dw    = (eff_n + ib_skip + 1u) >> 1;
                uint32_t need_bytes = need_dw * 4u;
                if (radeon_mc_is_vram(dev, ib_addr)) {
                    uint32_t ib_off = radeon_mc_to_vram(dev, ib_addr);
                    if ((uint64_t) ib_off + (uint64_t) need_bytes <= (uint64_t) dev->vram_size)
                        ib16 = (const uint16_t *) &dev->svga.vram[ib_off];
                } else if ((ib_addr & 0x0fffu) + need_bytes <= 0x1000u) {
                    const uint8_t *pg = radeon_mc_page_ptr(dev, ib_addr & ~0x0fffu);
                    if (pg)
                        ib16 = (const uint16_t *) (pg + (ib_addr & 0x0fffu));
                }
                if (!ib16) {
                    if (need_dw > dev->r3d.scratch_ib_cap) {
                        uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, need_bytes);
                        if (!nb)
                            return;
                        dev->r3d.scratch_ib_dw  = nb;
                        dev->r3d.scratch_ib_cap = need_dw;
                    }
                    radeon_mc_read_bytes(dev, ib_addr, (uint8_t *) dev->r3d.scratch_ib_dw, need_bytes);
                    ib16 = (const uint16_t *) dev->r3d.scratch_ib_dw;
                }
            }

            uint32_t vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
            switch (prim_type) {
                case RADEON_VF_PRIM_TYPE_POINT_LIST:
                case RADEON_VF_PRIM_TYPE_POINT_LIST_3:
                case R200_VF_PRIM_POINT_SPRITES:
                    vk_prim = RADEON_VF_PRIM_TYPE_POINT_LIST;
                    break;
                case RADEON_VF_PRIM_TYPE_LINE_LIST:
                case RADEON_VF_PRIM_TYPE_LINE_LIST_3:
                    vk_prim = RADEON_VF_PRIM_TYPE_LINE_LIST;
                    eff_n  -= (eff_n & 1u);
                    if (eff_n < 2u) return;
                    break;
                case RADEON_VF_PRIM_TYPE_LINE_STRIP:
                    vk_prim = RADEON_VF_PRIM_TYPE_LINE_STRIP;
                    if (eff_n < 2u) return;
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_LIST:
                case RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_LIST;
                    eff_n  -= (eff_n % 3u);
                    if (eff_n < 3u) return;
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_FAN:
                case RADEON_VF_PRIM_TYPE_POLYGON:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_FAN;
                    if (eff_n < 3u) return;
                    break;
                case RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP:
                    vk_prim = RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP;
                    if (eff_n < 3u) return;
                    break;
                default:
                    break;
            }

            const uint16_t *ibp = ib16 + ib_skip;

            /* Fast compact R200 vertex paths (16/24/32/40/48B vs 256B full vertex, with zero-copy
               direct vram_buf binding when the guest VB resides in VRAM!):
               - Mode 1  (compact=7,  32B): OGL FF/TCL POS3f + RGBA8 + TC0
               - Mode 2  (compact=7,  32B): OGL FF/TCL POS3f + RGBA8 + TC0 + TC1
               - Mode 3  (compact=9,  24B): D3D8 PVS   POS3f + BGRA8 + TC0
               - Mode 4  (compact=8,  32B): D3D8 PVS   POS3f + BGRA8 + TC0 + TC1
               - Mode 5  (compact=10, 16B): D3D8 PVS   POS3f + BGRA8
               - Mode 6  (compact=11, 40B): D3D8 PVS   POS3f + pad + NORM3f + BGRA8 + TC0
               - Mode 7  (compact=12, 24B): FF TCL     POS3f + BGRA8 + TC0 (non-PSC)
               - Mode 8  (compact=13, 40B): D3D8 PVS   POS3f + BGRA8 + TC0 + TC1 + TC2
               - Mode 9  (compact=14, 48B): D3D8 PVS   POS3f + BGRA8 + TC0 + TC1 + TC2 + TC3
               - Mode 10 (compact=15, 40B): D3D8 PVS   POS3f + skip16 + BGRA8 + TC0
               - Mode 11 (compact=16, 36B): D3D9 PVS   POS3f + NORM3f + skip4 + TC0 */
            uint32_t vtx_dw      = use_gen_vb ? r200_get_vtx_dw(dev, fmt0, fmt1, vf_cntl) : 0u;
            int      r2_vtx_mode = 0;
            if ((vf_cntl & R200_VF_PROG_STREAM_ENA)
                && dev->r200.vap_prog_stream_cntl_ext[0] == 0u
                && dev->r200.vap_prog_stream_cntl_ext[1] == 0u
                && (!use_gen_vb || vtx_dw <= 12u)) {
                uint32_t psc0 = dev->r200.vap_prog_stream_cntl[0];
                uint32_t psc1 = dev->r200.vap_prog_stream_cntl[1];
                if (psc0 == 0x82044002u) {
                    if ((psc1 & 0xbfffu) == 0x2601u)
                        r2_vtx_mode = 1;
                    else if ((psc1 & 0xbfffbfffu) == 0x27010601u)
                        r2_vtx_mode = 2;
                } else if (dev->r200.se_vap_cntl & R200_VAP_PROG_VTX_SHADER_ENABLE) {
                    if (psc0 == 0x81054002u) {
                        if ((psc1 & 0x3fffu) == 0x2201u) {
                            r2_vtx_mode = 3;
                        } else if ((psc1 & 0x3fff3fffu) == 0x23010201u) {
                            r2_vtx_mode = 4;
                        } else if ((psc1 & 0x3fff3fffu) == 0x03010201u
                                   && dev->r200.vap_prog_stream_cntl_ext[2] == 0u) {
                            uint32_t psc2 = dev->r200.vap_prog_stream_cntl[2];
                            if ((psc2 & 0x3fffu) == 0x2401u)
                                r2_vtx_mode = 8;
                            else if ((psc2 & 0x3fff3fffu) == 0x25010401u)
                                r2_vtx_mode = 9;
                        }
                    } else if (psc0 == 0xa1054002u) {
                        r2_vtx_mode = 5;
                    } else if ((psc0 & 0x3fff3fffu) == 0x02020012u
                               && (psc1 & 0x3fff3fffu) == 0x24010305u) {
                        r2_vtx_mode = 6;
                    } else if ((psc0 & 0x3fff3fffu) == 0x03050042u
                               && (psc1 & 0x3fffu) == 0x2401u) {
                        r2_vtx_mode = 10;
                    } else if ((psc0 & 0x3fff3fffu) == 0x01120002u
                               && (psc1 & 0x3fffu) == 0x2201u) {
                        r2_vtx_mode = 11;
                    }
                }
            } else if (!(vf_cntl & R200_VF_PROG_STREAM_ENA)
                       && !(dev->r200.se_vap_cntl & R200_VAP_PROG_VTX_SHADER_ENABLE)
                       && !(vf_cntl & RADEON_VF_COLOR_ORDER_RGBA)
                       && dev->r3d.vk_bgra_vtx
                       && fmt0 == 0x00000801u && fmt1 == 0x00000002u) {
                r2_vtx_mode = 7;
            }

            if (r2_vtx_mode != 0) {
                static const uint8_t  mode_compact[12] = { 0, 7, 7, 9, 8, 10, 11, 12, 13, 14, 15, 16 };
                static const uint8_t  mode_max_dw[12]  = { 0, 6, 8, 6, 8, 4, 10, 6, 10, 12, 10, 9 };
                static const uint8_t  mode_out_dw[12]  = { 0, 8, 8, 6, 8, 4, 10, 6, 10, 12, 10, 9 };
                int      c_vtx      = (int) mode_compact[r2_vtx_mode];
                uint32_t max_dw     = (uint32_t) mode_max_dw[r2_vtx_mode];
                uint32_t out_dw     = (uint32_t) mode_out_dw[r2_vtx_mode];
                uint32_t out_sbytes = out_dw * 4u;
                uint32_t arr0_bytes = max_dw * 4u;
                int      swap_bgra  = (r2_vtx_mode >= 3 && r2_vtx_mode != 11 && !dev->r3d.vk_bgra_vtx);
                int      fast_1arr  = (!use_gen_vb && dev->r3d.num_vb_arrays == 1u
                                       && dev->r3d.vb_arrays[0].asize == max_dw);
                uint32_t arr0_base  = fast_1arr ? dev->r3d.vb_arrays[0].addr : 0u;
                uint32_t arr0_strb  = fast_1arr ? (dev->r3d.vb_arrays[0].stride * 4u) : 0u;

                /* Zero-unpack direct VRAM -> Vulkan vram_buf fast path (and direct
                   page-chunk AGP -> Vulkan WC VB fast path): skips r2_remap[65536],
                   per-vertex fetch, scratch copy, and index remapping completely! */
                if (fast_1arr && !swap_bgra && r2_vtx_mode != 1 && arr0_strb == out_sbytes) {
                    if (radeon_mc_is_vram(dev, arr0_base)) {
                        uint32_t min_vi, max_vi;
                        int      ib_cached = 0;
                        if (inline_cnt == 0u && ib_addr && eff_n > 0u && radeon_mc_is_vram(dev, ib_addr)) {
                            uint32_t ib_mc   = ib_addr + ib_skip * 2u;
                            uint32_t ib_voff = radeon_mc_to_vram(dev, ib_mc);
                            uint32_t ib_end  = ib_voff + eff_n * 2u - 1u;
                            if (ib_end < dev->vram_size) {
                                uint32_t b0 = (ib_voff >> 16) & RADEON_VRAM_BLOCK_MASK;
                                uint32_t b1 = (ib_end >> 16) & RADEON_VRAM_BLOCK_MASK;
                                if (b1 - b0 <= 1u) {
                                    uint32_t bgen = dev->r3d.vram_block_gen[b0]
                                        + ((b1 != b0) ? dev->r3d.vram_block_gen[b1] : 0u);
                                    uint32_t cidx = (((ib_mc >> 2) * 2654435761u) ^ (eff_n * 2246822519u)) & 4095u;
                                    if (dev->r3d.ib_minmax_cache[cidx].ib_mc == ib_mc
                                        && dev->r3d.ib_minmax_cache[cidx].eff_n == eff_n
                                        && dev->r3d.ib_minmax_cache[cidx].bgen == bgen) {
                                        min_vi    = dev->r3d.ib_minmax_cache[cidx].min_vi;
                                        max_vi    = dev->r3d.ib_minmax_cache[cidx].max_vi;
                                        ib_cached = 1;
                                    } else {
                                        r100_ib16_minmax(ibp, eff_n, &min_vi, &max_vi);
                                        dev->r3d.ib_minmax_cache[cidx].ib_mc  = ib_mc;
                                        dev->r3d.ib_minmax_cache[cidx].eff_n  = eff_n;
                                        dev->r3d.ib_minmax_cache[cidx].bgen   = bgen;
                                        dev->r3d.ib_minmax_cache[cidx].min_vi = (uint16_t) min_vi;
                                        dev->r3d.ib_minmax_cache[cidx].max_vi = (uint16_t) max_vi;
                                        ib_cached                             = 1;
                                    }
                                }
                            }
                        }
                        if (!ib_cached)
                            r100_ib16_minmax(ibp, eff_n, &min_vi, &max_vi);
                        uint32_t span    = max_vi - min_vi + 1u;
                        uint32_t vbase   = radeon_mc_to_vram(dev, arr0_base);
                        uint64_t end_off = (uint64_t) vbase + (uint64_t) (max_vi + 1u) * (uint64_t) out_sbytes;
                        if (span <= 32768u && end_off <= (uint64_t) dev->vram_size
                            && (span <= eff_n * 8u || span <= 1024u)) {
                            dev->r3d.draw_count++;
                            int tcl_en = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
                            radeon_vk_draw(dev, vk_prim, tcl_en, c_vtx,
                                           &dev->svga.vram[vbase + min_vi * out_sbytes], span,
                                           ibp, eff_n, (int32_t) min_vi);
                            return;
                        }
                    } else if (eff_n > 0u) {
                        uint32_t min_vi, max_vi;
                        r100_ib16_minmax(ibp, eff_n, &min_vi, &max_vi);
                        uint32_t span = max_vi - min_vi + 1u;
                        if (span <= 8192u && (span <= eff_n * 2u || span <= 256u)) {
                            uint8_t *agp_dst = (uint8_t *) radeon_vk_try_reserve_vb(dev, span, out_sbytes, eff_n);
                            if (agp_dst) {
                                r200_copy_mc_to_wc(dev, arr0_base + min_vi * out_sbytes,
                                                   agp_dst, span * out_sbytes);
                                dev->r3d.draw_count++;
                                int tcl_en = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
                                radeon_vk_draw(dev, vk_prim, tcl_en, c_vtx,
                                               agp_dst, span, ibp, eff_n, (int32_t) min_vi);
                                return;
                            }
                        }
                    }
                }

                if (eff_n > dev->r3d.scratch_inds_cap) {
                    uint16_t *ni = realloc(dev->r3d.scratch_inds, eff_n * sizeof(uint16_t));
                    if (!ni)
                        return;
                    dev->r3d.scratch_inds     = ni;
                    dev->r3d.scratch_inds_cap = eff_n;
                }
                uint16_t *inds = dev->r3d.scratch_inds;

                static uint32_t r2_remap[65536];
                static uint32_t r2_gen = 0u;
                r2_gen++;
                if (r2_gen >= 0x10000u) {
                    memset(r2_remap, 0, sizeof(r2_remap));
                    r2_gen = 1u;
                }
                uint32_t gen_hi = r2_gen << 16;

                uint8_t *v_dst_base  = NULL;
                int      using_wc_vb = 0;
                if (!swap_bgra && (fast_1arr || r2_vtx_mode == 1 || r2_vtx_mode == 2)) {
                    v_dst_base = (uint8_t *) radeon_vk_try_reserve_vb(dev, eff_n, out_sbytes, eff_n);
                    if (v_dst_base)
                        using_wc_vb = 1;
                }
                if (!v_dst_base) {
                    v_dst_base = (uint8_t *) r200_ensure_scratch_verts(dev, eff_n * out_sbytes);
                    if (!v_dst_base)
                        return;
                }

                uint32_t       p_mc  = 0xffffffffu;
                const uint8_t *p_ptr = NULL;
                uint32_t       cdw   = (r2_vtx_mode == 6 || r2_vtx_mode == 10) ? 7u : 3u;

                /* Fast specialized multi-array fetch for OpenGL VBPNTR (3+1+2 or 3+1+2+2
                   separate pos/color/uv0[/uv1] arrays, e.g. Quake 3 / Jedi Academy). */
                int fast_312x = (!use_gen_vb && !fast_1arr && !swap_bgra
                                 && ((dev->r3d.num_vb_arrays == 3u && max_dw == 6u
                                      && (out_dw == 6u || out_dw == 8u)
                                      && dev->r3d.vb_arrays[0].asize == 3u
                                      && dev->r3d.vb_arrays[1].asize == 1u
                                      && dev->r3d.vb_arrays[2].asize == 2u)
                                     || (dev->r3d.num_vb_arrays == 4u && max_dw == 8u && out_dw == 8u
                                         && dev->r3d.vb_arrays[0].asize == 3u
                                         && dev->r3d.vb_arrays[1].asize == 1u
                                         && dev->r3d.vb_arrays[2].asize == 2u
                                         && dev->r3d.vb_arrays[3].asize == 2u)));

                if (fast_312x) {
                    unpacked = r200_fetch_fast_312x(dev, ibp, eff_n, inds, r2_remap, gen_hi,
                                                    v_dst_base, out_dw, dev->r3d.num_vb_arrays == 4u);
                } else {
                if (!fast_1arr)
                    memset(vc.valid, 0, sizeof(vc.valid));
                for (uint32_t i = 0; i < eff_n; i++) {
                    uint32_t vi = (uint32_t) ibp[i];
                    uint32_t e  = r2_remap[vi];
                    if ((e & 0xffff0000u) != gen_hi) {
                        uint32_t  rv  = unpacked++;
                        uint8_t  *d8  = v_dst_base + rv * out_sbytes;
                        uint32_t *dst = (uint32_t *) d8;
                        r2_remap[vi]  = gen_hi | rv;
                        uint32_t got;
                        if (fast_1arr) {
                            uint32_t addr = arr0_base + vi * arr0_strb;
                            uint32_t off  = addr & 0x0fffu;
                            if (off + arr0_bytes <= 0x1000u) {
                                uint32_t pg = addr & ~0x0fffu;
                                if (pg != p_mc) {
                                    p_mc  = pg;
                                    p_ptr = radeon_mc_page_ptr(dev, pg);
                                }
                                if (p_ptr) {
                                    memcpy(d8, p_ptr + off, arr0_bytes);
                                    got = max_dw;
                                } else {
                                    radeon_mc_read_bytes(dev, addr, d8, arr0_bytes);
                                    got = max_dw;
                                }
                            } else {
                                radeon_mc_read_bytes(dev, addr, d8, arr0_bytes);
                                got = max_dw;
                            }
                        } else {
                            got = use_gen_vb
                                ? r200_fetch_gen_vb_fast(dev, &vc, gen_vb_addr, vtx_dw, vi, dst)
                                : r200_fetch_vb_vertex_fast(dev, &vc, vi, dst, max_dw);
                        }
                        if (swap_bgra && got > cdw) {
                            uint32_t c = dst[cdw];
                            dst[cdw]   = (c & 0xff00ff00u) | ((c & 0xffu) << 16) | ((c >> 16) & 0xffu);
                        }
                        if (got < out_dw) {
                            for (uint32_t k = got; k < out_dw; k++)
                                dst[k] = 0u;
                        }
                        inds[i] = (uint16_t) rv;
                    } else {
                        inds[i] = (uint16_t) e;
                    }
                }
                }

                dev->r3d.draw_count++;
                if (radeon_do_log && !using_wc_vb && dev->r3d.draw_count <= 32u) {
                    const float *v0p = (const float *) v_dst_base;
                    uint32_t     mp0 = 0x80u + (dev->r200.tcl_matrix_sel[2] & 0x7fu) * 4u;
                    if (mp0 >= R200_VS_VEC_COUNT)
                        mp0 = 0x88u;
                    radeon_log("R200 3D DRAW #%llu(c%d): op=0x%02x fmt=(0x%08x,0x%08x) vfc=0x%08x prim=%u walk=%u nv=%u ni=%u "
                               "vap=0x%08x vte=0x%08x pp=0x%08x ppx=0x%08x rb=0x%08x t0=(0x%08x,0x%08x) cb0=0x%08x ms2=0x%08x "
                               "mvp0=(%.2f,%.2f,%.2f,%.2f) v0=(%.2f,%.2f,%.2f,1.00)\n",
                               (unsigned long long) dev->r3d.draw_count, c_vtx, op,
                               dev->r200.se_vtx_fmt_0, dev->r200.se_vtx_fmt_1, vf_cntl,
                               prim_type, prim_walk, unpacked, eff_n,
                               dev->r200.se_vap_cntl, dev->r200.se_vte_cntl,
                               dev->r3d.pp_cntl, dev->r200.pp_cntl_x, dev->r3d.rb3d_cntl,
                               dev->r200.tex[0].offset, dev->r200.tex[0].format,
                               dev->r200.stage[0].cblend, dev->r200.tcl_matrix_sel[2],
                               r100_u32_to_f32(dev->r200.tcl_vec[mp0][0]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][1]),
                               r100_u32_to_f32(dev->r200.tcl_vec[mp0][2]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][3]),
                               v0p[0], v0p[1], v0p[2]);
                }
                if (unpacked > 0u && eff_n > 0u) {
                    int tcl_en = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
                    radeon_vk_draw(dev, vk_prim, tcl_en, c_vtx,
                                   v_dst_base, unpacked, inds, eff_n, 0);
                }
                return;
            }

            if (eff_n > dev->r3d.scratch_inds_cap) {
                uint16_t *ni = realloc(dev->r3d.scratch_inds, eff_n * sizeof(uint16_t));
                if (!ni)
                    return;
                dev->r3d.scratch_inds     = ni;
                dev->r3d.scratch_inds_cap = eff_n;
            }
            uint16_t *inds = dev->r3d.scratch_inds;

            static uint32_t r2_remap2[65536];
            static uint32_t r2_gen2 = 0u;
            r2_gen2++;
            if (r2_gen2 >= 0x10000u) {
                memset(r2_remap2, 0, sizeof(r2_remap2));
                r2_gen2 = 1u;
            }
            uint32_t              gen_hi = r2_gen2 << 16;
            radeon_r200_vertex_t *verts  = (radeon_r200_vertex_t *) r200_ensure_scratch_verts(dev, eff_n * (uint32_t) sizeof(radeon_r200_vertex_t));
            if (!verts)
                return;
            memset(vc.valid, 0, sizeof(vc.valid));

            for (uint32_t i = 0; i < eff_n; i++) {
                uint32_t vi = (uint32_t) ibp[i];
                uint32_t e  = r2_remap2[vi];
                if ((e & 0xffff0000u) != gen_hi) {
                    uint32_t rv   = unpacked++;
                    r2_remap2[vi] = gen_hi | rv;
                    uint32_t got  = use_gen_vb
                        ? r200_fetch_gen_vb_fast(dev, &vc, gen_vb_addr, vtx_dw, vi, tmp_dw)
                        : r200_fetch_vb_vertex_fast(dev, &vc, vi, tmp_dw, 64u);
                    r200_unpack_vertex(dev, fmt0, fmt1, vf_cntl, tmp_dw, got, &verts[rv]);
                    inds[i] = (uint16_t) rv;
                } else {
                    inds[i] = (uint16_t) e;
                }
            }

            dev->r3d.draw_count++;
            if (radeon_do_log && dev->r3d.draw_count <= 32u) {
                uint32_t mp0 = 0x80u + (dev->r200.tcl_matrix_sel[2] & 0x7fu) * 4u;
                if (mp0 >= R200_VS_VEC_COUNT)
                    mp0 = 0x88u;
                radeon_log("R200 3D DRAW #%llu: op=0x%02x fmt=(0x%08x,0x%08x) vfc=0x%08x prim=%u walk=%u nv=%u ni=%u "
                           "vap=0x%08x vte=0x%08x pp=0x%08x ppx=0x%08x rb=0x%08x t0=(0x%08x,0x%08x) cb0=0x%08x ms2=0x%08x "
                           "mvp0=(%.2f,%.2f,%.2f,%.2f) v0=(%.2f,%.2f,%.2f,%.2f) uv0=(%.2f,%.2f)\n",
                           (unsigned long long) dev->r3d.draw_count, op,
                           dev->r200.se_vtx_fmt_0, dev->r200.se_vtx_fmt_1, vf_cntl,
                           prim_type, prim_walk, unpacked, eff_n,
                           dev->r200.se_vap_cntl, dev->r200.se_vte_cntl,
                           dev->r3d.pp_cntl, dev->r200.pp_cntl_x, dev->r3d.rb3d_cntl,
                           dev->r200.tex[0].offset, dev->r200.tex[0].format,
                           dev->r200.stage[0].cblend, dev->r200.tcl_matrix_sel[2],
                           r100_u32_to_f32(dev->r200.tcl_vec[mp0][0]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][1]),
                           r100_u32_to_f32(dev->r200.tcl_vec[mp0][2]), r100_u32_to_f32(dev->r200.tcl_vec[mp0][3]),
                           verts[0].attr[0][0], verts[0].attr[0][1], verts[0].attr[0][2], verts[0].attr[0][3],
                           verts[0].attr[6][0], verts[0].attr[6][1]);
            }
            if (unpacked > 0u && eff_n > 0u) {
                int tcl_en = !!(dev->r200.se_vap_cntl & R200_VAP_TCL_ENABLE);
                radeon_vk_draw(dev, vk_prim, tcl_en, 6 /* R200 256B vertex */,
                               verts, unpacked, inds, eff_n, 0);
            }
            return;
        }

        /* General indexed fallback (32-bit indices or quads/line-loop/rect-list). */
        uint32_t              vtx_dw    = use_gen_vb ? r200_get_vtx_dw(dev, fmt0, fmt1, vf_cntl) : 0u;
        uint32_t              max_verts = n_verts + ((prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST) ? (n_verts / 3u + 1u) : 0u);
        radeon_r200_vertex_t *verts     = (radeon_r200_vertex_t *) r200_ensure_scratch_verts(dev, max_verts * (uint32_t) sizeof(radeon_r200_vertex_t));
        if (!verts)
            return;
        memset(vc.valid, 0, sizeof(vc.valid));
        const uint32_t *ib32 = NULL;
        const uint16_t *ib16 = NULL;
        if (!inline_dw || inline_cnt == 0u) {
            uint32_t need_dw = idx_32 ? (n_verts + ib_skip) : ((n_verts + ib_skip + 1u) >> 1);
            if (need_dw > dev->r3d.scratch_ib_cap) {
                uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, need_dw * sizeof(uint32_t));
                if (!nb)
                    return;
                dev->r3d.scratch_ib_dw  = nb;
                dev->r3d.scratch_ib_cap = need_dw;
            }
            radeon_mc_read_bytes(dev, ib_addr, (uint8_t *) dev->r3d.scratch_ib_dw, need_dw * 4u);
            ib32 = dev->r3d.scratch_ib_dw;
            ib16 = (const uint16_t *) dev->r3d.scratch_ib_dw;
        }
        for (uint32_t i = 0; i < n_verts; i++) {
            uint32_t vidx = 0u;
            if (inline_dw && inline_cnt > 0u) {
                if (idx_32) {
                    if (i >= inline_cnt)
                        break;
                    vidx = inline_dw[i];
                } else {
                    uint32_t widx = i >> 1;
                    if (widx >= inline_cnt)
                        break;
                    vidx = (i & 1u) ? (inline_dw[widx] >> 16) : (inline_dw[widx] & 0xffffu);
                }
            } else {
                vidx = idx_32 ? ib32[i + ib_skip] : (uint32_t) ib16[i + ib_skip];
            }
            uint32_t got = use_gen_vb
                ? r200_fetch_gen_vb_fast(dev, &vc, gen_vb_addr, vtx_dw, vidx, tmp_dw)
                : r200_fetch_vb_vertex_fast(dev, &vc, vidx, tmp_dw, 64u);
            r200_unpack_vertex(dev, fmt0, fmt1, vf_cntl, tmp_dw, got, &verts[unpacked++]);
        }
        r200_3d_submit_verts(dev, op, vf_cntl, verts, unpacked);
    }
}

/* ------------------------------------------------------------------ */
/* PM4 Type-3 3D Packet Dispatcher.                                    */
/* ------------------------------------------------------------------ */
int
radeon_3d_pkt3(radeon_t *dev, uint32_t op, const uint32_t *pl, uint32_t count)
{
    dev->r3d.lfb_last_dirty_block = 0xffffffffu;
    switch (op) {
        case RADEON_PKT3_3D_LOAD_VBPNTR: {
            if (count < 1u)
                return 1;
            uint32_t c = pl[0] & 0x1fu;
            if (c > 16u)
                c = 16u;
            dev->r3d.num_vb_arrays = c;
            uint32_t p = 1u;
            uint32_t i = 0u;
            for (; i + 1u < c && p + 2u < count; i += 2u, p += 3u) {
                uint32_t w = pl[p];
                dev->r3d.vb_arrays[i + 0u].asize  = w & 0xffu;
                dev->r3d.vb_arrays[i + 0u].stride = (w >> 8) & 0xffu;
                dev->r3d.vb_arrays[i + 0u].addr   = pl[p + 1u];
                dev->r3d.vb_arrays[i + 1u].asize  = (w >> 16) & 0xffu;
                dev->r3d.vb_arrays[i + 1u].stride = (w >> 24) & 0xffu;
                dev->r3d.vb_arrays[i + 1u].addr   = pl[p + 2u];
            }
            if ((c & 1u) && p + 1u < count) {
                uint32_t w = pl[p];
                dev->r3d.vb_arrays[i].asize  = w & 0xffu;
                dev->r3d.vb_arrays[i].stride = (w >> 8) & 0xffu;
                dev->r3d.vb_arrays[i].addr   = pl[p + 1u];
            }
            if (radeon_do_log && c > 0u) {
                static uint32_t vb_logs = 0;
                if (vb_logs < 12u) {
                    vb_logs++;
                    radeon_log("RADEON 3D VBPNTR: c=%u a0=(addr=0x%08x asz=%u str=%u)\n",
                               c, dev->r3d.vb_arrays[0].addr,
                               dev->r3d.vb_arrays[0].asize, dev->r3d.vb_arrays[0].stride);
                }
            }
            return 1;
        }

        case RADEON_PKT3_INDX_BUFFER:
            if (count >= 3u) {
                uint32_t dst_reg = (pl[0] & 0x1fffu) << 2;
                int      one_reg = !!(pl[0] & 0x80000000u);
                uint32_t skip    = (pl[0] >> 16) & 7u;
                uint32_t addr    = pl[1] & ~3u;
                uint32_t sz      = pl[2] & 0x000fffffu;

                /* General indirect register DMA (e.g. dst_reg = 0x2204 SE_TCL_VECTOR_DATA_REG,
                   0x220c SE_TCL_SCALAR_DATA_REG): stream sz dwords from MC address into the
                   target register with zero-copy page pointer + bulk TCL vector upload. */
                if (dst_reg != 0x2040u && dst_reg != 0u) {
                    if (sz > 0u) {
                        const uint32_t *src        = NULL;
                        uint32_t        need_bytes = sz * 4u;
                        if ((addr & 0x0fffu) + need_bytes <= 0x1000u) {
                            const uint8_t *pg = radeon_mc_page_ptr(dev, addr);
                            if (pg)
                                src = (const uint32_t *) (pg + (addr & 0x0fffu));
                        }
                        if (!src) {
                            if (sz > dev->r3d.scratch_ib_cap) {
                                uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, need_bytes);
                                if (!nb)
                                    return 1;
                                dev->r3d.scratch_ib_dw  = nb;
                                dev->r3d.scratch_ib_cap = sz;
                            }
                            radeon_mc_read_bytes(dev, addr, (uint8_t *) dev->r3d.scratch_ib_dw, need_bytes);
                            src = dev->r3d.scratch_ib_dw;
                        }
                        if (one_reg && dst_reg == RADEON_SE_TCL_VECTOR_DATA_REG && dev->is_r200) {
                            uint32_t idx    = dev->r200.tcl_vec_indx & 0x1ffu;
                            uint32_t stride = (dev->r200.tcl_vec_indx >> 16) & 0xffu;
                            uint32_t comp   = dev->r200.tcl_vec_comp & 3u;
                            if (stride == 1u && comp == 0u && (sz & 3u) == 0u && (idx + (sz >> 2)) <= R200_VS_VEC_COUNT) {
                                uint32_t end_i = idx + (sz >> 2);
                                if (memcmp(&dev->r200.tcl_vec[idx][0], src, need_bytes) != 0) {
                                    memcpy(&dev->r200.tcl_vec[idx][0], src, need_bytes);
                                    dev->r3d.ubo_gen++;
                                    if ((idx < 0xc0u && end_i > 0x80u) || (idx < 0x1c0u && end_i > 0x180u))
                                        dev->r3d.pvs_code_gen++;
                                }
                                dev->r200.tcl_vec_indx = (dev->r200.tcl_vec_indx & ~0x1ffu) | (end_i & 0x1ffu);
                            } else {
                                int changed  = 0;
                                int code_chg = 0;
                                for (uint32_t i = 0; i < sz; i++) {
                                    uint32_t u = src[i];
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
                                dev->r200.tcl_vec_comp = comp;
                                dev->r200.tcl_vec_indx = (dev->r200.tcl_vec_indx & ~0x1ffu) | idx;
                            }
                        } else if (!one_reg && dst_reg >= 0x1c00u && (dst_reg + need_bytes) <= 0x3300u) {
                            radeon_3d_write_burst(dev, dst_reg, src, sz);
                        } else {
                            for (uint32_t i = 0; i < sz; i++) {
                                uint32_t reg = one_reg ? dst_reg : (dst_reg + i * 4u);
                                radeon_3d_write(dev, reg, src[i]);
                            }
                        }
                    }
                    return 1;
                }

                dev->r3d.indx_buf_addr = addr;
                dev->r3d.indx_buf_size = sz;
                dev->r3d.indx_buf_skip = skip;

                if (radeon_do_log) {
                    static uint32_t ib_logs = 0;
                    if (ib_logs < 24u) {
                        ib_logs++;
                        radeon_log("RADEON 3D INDX_BUF[%u]: pl0=0x%08x addr=0x%08x sz=%u skip=%u pend=%d op=0x%02x vfc=0x%08x vb0=0x%08x(asz=%u,str=%u)\n",
                                   ib_logs, pl[0], addr, sz, skip, dev->r3d.pending_indx_draw,
                                   dev->r3d.pending_indx_op, dev->r3d.pending_indx_vf_cntl,
                                   dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].addr : 0u,
                                   dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].asize : 0u,
                                   dev->r3d.num_vb_arrays ? dev->r3d.vb_arrays[0].stride : 0u);
                    }
                }

                if (dev->r3d.pending_indx_draw) {
                    uint32_t pop  = dev->r3d.pending_indx_op;
                    uint32_t pfmt = dev->r3d.pending_indx_vtx_fmt;
                    uint32_t pvfc = dev->r3d.pending_indx_vf_cntl;
                    uint32_t pwalk = (pvfc >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
                    dev->r3d.pending_indx_draw = 0;

                    if (pwalk == RADEON_VF_PRIM_WALK_RING && sz > 0u) {
                        /* INDX_BUFFER streaming inline vertex data into VF: zero-copy when in VRAM */
                        uint32_t        fb_start = radeon_mc_fb_start(dev);
                        uint32_t        fb_end   = radeon_mc_fb_end(dev);
                        const uint32_t *src_dw   = NULL;
                        if (addr >= fb_start && addr <= fb_end) {
                            uint32_t off = (addr - fb_start) & dev->vram_mask;
                            if (off + sz * 4u <= dev->vram_size)
                                src_dw = (const uint32_t *) &dev->svga.vram[off];
                        }
                        if (!src_dw) {
                            if (sz > dev->r3d.scratch_ib_cap) {
                                uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, sz * sizeof(uint32_t));
                                if (!nb)
                                    return 1;
                                dev->r3d.scratch_ib_dw  = nb;
                                dev->r3d.scratch_ib_cap = sz;
                            }
                            radeon_mc_read_bytes(dev, addr, (uint8_t *) dev->r3d.scratch_ib_dw, sz * 4u);
                            src_dw = dev->r3d.scratch_ib_dw;
                        }
                        if (dev->is_r200)
                            r200_3d_draw(dev, pop, pfmt, dev->r200.se_vtx_fmt_1, pvfc, src_dw, sz, 0, 0);
                        else
                            r100_3d_draw(dev, pop, pfmt, pvfc, src_dw, sz, 0, 0);
                    } else {
                        if (dev->is_r200)
                            r200_3d_draw(dev, pop, pfmt, dev->r200.se_vtx_fmt_1, pvfc, NULL, 0u, 0, 0);
                        else
                            r100_3d_draw(dev, pop, pfmt, pvfc, NULL, 0u, 0, 0);
                    }
                }
            }
            return 1;

        case RADEON_PKT3_3D_RNDR_GEN_INDX_PRIM:
            if (count >= 4u) {
                uint32_t vb_addr = pl[0];
                uint32_t vtx_fmt = dev->is_r200 ? dev->r200.se_vtx_fmt_0 : pl[2];
                uint32_t vf_cntl = pl[3];
                if (dev->is_r200)
                    r200_3d_draw(dev, op, vtx_fmt, dev->r200.se_vtx_fmt_1, vf_cntl,
                                 count > 4u ? &pl[4] : NULL, count > 4u ? count - 4u : 0u,
                                 1, vb_addr);
                else
                    r100_3d_draw(dev, op, vtx_fmt, vf_cntl,
                                 count > 4u ? &pl[4] : NULL, count > 4u ? count - 4u : 0u,
                                 1, vb_addr);
            }
            return 1;

        case RADEON_PKT3_3D_RNDR_GEN_PRIM:
        case RADEON_PKT3_3D_DRAW_IMMD:
        case RADEON_PKT3_3D_DRAW_VBUF:
        case RADEON_PKT3_3D_DRAW_INDX:
            if (count >= 2u) {
                /* On R200, SE_VTX_FMT_0/1 are programmed via Type-0 register writes; pl[0]
                   is the legacy R100 SE_VTX_FMT slot (ignored by R200 hardware and may hold
                   0 or stale R100 bits such as 0x800000c9 in Catalyst D3D8 Z-clears). */
                uint32_t vtx_fmt    = dev->is_r200 ? dev->r200.se_vtx_fmt_0 : pl[0];
                uint32_t vf_cntl    = pl[1];
                uint32_t inline_cnt = count - 2u;
                uint32_t walk       = (vf_cntl >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
                if (inline_cnt == 0u && (walk == RADEON_VF_PRIM_WALK_IND || walk == RADEON_VF_PRIM_WALK_RING)) {
                    /* Indices/vertices follow in the immediately subsequent PKT3_INDX_BUFFER. */
                    if (dev->is_r200)
                        dev->r200.se_vtx_fmt_0 = vtx_fmt;
                    else
                        dev->r3d.se_vtx_fmt = vtx_fmt;
                    dev->r3d.se_vf_cntl           = vf_cntl;
                    dev->r3d.pending_indx_draw    = 1;
                    dev->r3d.pending_indx_op      = op;
                    dev->r3d.pending_indx_vtx_fmt = vtx_fmt;
                    dev->r3d.pending_indx_vf_cntl = vf_cntl;
                } else {
                    dev->r3d.pending_indx_draw = 0;
                    if (dev->is_r200)
                        r200_3d_draw(dev, op, vtx_fmt, dev->r200.se_vtx_fmt_1, vf_cntl,
                                     inline_cnt > 0u ? &pl[2] : NULL, inline_cnt, 0, 0);
                    else
                        r100_3d_draw(dev, op, vtx_fmt, vf_cntl,
                                     inline_cnt > 0u ? &pl[2] : NULL, inline_cnt, 0, 0);
                }
            }
            return 1;

        case RADEON_PKT3_3D_DRAW_IMMD_2:
        case RADEON_PKT3_3D_DRAW_VBUF_2:
        case RADEON_PKT3_3D_DRAW_INDX_2:
            if (count >= 1u) {
                uint32_t vf_cntl    = pl[0];
                uint32_t inline_cnt = count - 1u;
                uint32_t walk       = (vf_cntl >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
                uint32_t fmt0       = dev->is_r200 ? dev->r200.se_vtx_fmt_0 : dev->r3d.se_vtx_fmt;
                if (inline_cnt == 0u && (walk == RADEON_VF_PRIM_WALK_IND || walk == RADEON_VF_PRIM_WALK_RING)) {
                    dev->r3d.se_vf_cntl           = vf_cntl;
                    dev->r3d.pending_indx_draw    = 1;
                    dev->r3d.pending_indx_op      = op;
                    dev->r3d.pending_indx_vtx_fmt = fmt0;
                    dev->r3d.pending_indx_vf_cntl = vf_cntl;
                } else {
                    dev->r3d.pending_indx_draw = 0;
                    if (dev->is_r200)
                        r200_3d_draw(dev, op, fmt0, dev->r200.se_vtx_fmt_1, vf_cntl,
                                     inline_cnt > 0u ? &pl[1] : NULL, inline_cnt, 0, 0);
                    else
                        r100_3d_draw(dev, op, fmt0, vf_cntl,
                                     inline_cnt > 0u ? &pl[1] : NULL, inline_cnt, 0, 0);
                }
            }
            return 1;

        case RADEON_PKT3_3D_CLEAR_ZMASK:
            if (count >= 3u && pl[1] > 0u && pl[2] != 0xffffffffu) {
                /* Hyper-Z Fast Z-Clear: OpenGL fills Zmask with 0x00000000 (24-bit Z+S),
                   D3D fills with 0x3fc03fc0; 0xffffffff marks tiles uncompressed/dirty.
                   Flush prior draws using the old depth buffer, then arm GPU depth fast-clear. */
                radeon_3d_flush(dev);
                uint32_t zb_off = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
                dev->r3d.zb_fast_clear      = 2;
                dev->r3d.zb_fast_clear_off  = zb_off;
                dev->r3d.zb_fast_clear_val  = 0x00ffffffu;
                dev->r3d.zb_dirty_from_vram = 0;
                radeon_vk_arm_depth_fast_clear(dev, zb_off, 2, 0x00ffffffu, 1.0f, 0u);
                if (radeon_do_log) {
                    static uint32_t zm_logs = 0;
                    if (zm_logs < 16u) {
                        zm_logs++;
                        radeon_log("RADEON 3D CLEAR_ZMASK[%u]: pl=[0x%08x 0x%08x 0x%08x] zb=0x%08x dfmt=%u\n",
                                   zm_logs, pl[0], pl[1], pl[2], zb_off,
                                   dev->r3d.rb3d_zstencilcntl & RADEON_DEPTH_FORMAT_MASK);
                    }
                }
            }
            return 1;

        case RADEON_PKT3_3D_CLEAR_HIZ:
            return 1;

        default:
            return 0;
    }
}

/* CP DMA engine (0x0720=SRC, 0x0724=DST, 0x0728=CMD): used by Catalyst R200 D3D9
   to stream 2-byte-aligned 16-bit index buffers into SE_PORT_DATA0 (0x2040) after
   PKT3_3D_DRAW_INDX_2 (0x36), followed by a 4-byte sync write to SCRATCH_REG6 (0x15f8). */
void
radeon_3d_cp_dma_exec(radeon_t *dev, uint32_t src, uint32_t dst, uint32_t cmd)
{
    uint32_t nbytes = cmd & 0x001fffffu;
    if (nbytes == 0u)
        return;

    if (dst == 0x2040u) {
        uint32_t sz = (nbytes + 3u) >> 2;
        dev->r3d.indx_buf_addr = src;
        dev->r3d.indx_buf_size = sz;
        dev->r3d.indx_buf_skip = 0u;

        if (dev->r3d.pending_indx_draw) {
            uint32_t pop   = dev->r3d.pending_indx_op;
            uint32_t pfmt  = dev->r3d.pending_indx_vtx_fmt;
            uint32_t pvfc  = dev->r3d.pending_indx_vf_cntl;
            uint32_t pwalk = (pvfc >> RADEON_VF_PRIM_WALK_SHIFT) & 3u;
            dev->r3d.pending_indx_draw = 0;

            if (pwalk == RADEON_VF_PRIM_WALK_RING && sz > 0u) {
                if (sz > dev->r3d.scratch_ib_cap) {
                    uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, sz * sizeof(uint32_t));
                    if (!nb)
                        return;
                    dev->r3d.scratch_ib_dw  = nb;
                    dev->r3d.scratch_ib_cap = sz;
                }
                radeon_mc_read_bytes(dev, src, (uint8_t *) dev->r3d.scratch_ib_dw, nbytes);
                if (dev->is_r200)
                    r200_3d_draw(dev, pop, pfmt, dev->r200.se_vtx_fmt_1, pvfc, dev->r3d.scratch_ib_dw, sz, 0, 0);
                else
                    r100_3d_draw(dev, pop, pfmt, pvfc, dev->r3d.scratch_ib_dw, sz, 0, 0);
            } else {
                if (dev->is_r200)
                    r200_3d_draw(dev, pop, pfmt, dev->r200.se_vtx_fmt_1, pvfc, NULL, 0u, 0, 0);
                else
                    r100_3d_draw(dev, pop, pfmt, pvfc, NULL, 0u, 0, 0);
            }
        }
        return;
    }

    /* MMIO register destination (e.g. 0x15f8 SCRATCH_REG6 sync write) */
    if (dst < 0x4000u) {
        uint32_t ndw = nbytes >> 2;
        if (ndw == 0u)
            return;
        if (dst >= RADEON_SCRATCH_REG0 && dst <= RADEON_SCRATCH_REG7) {
            uint32_t dw = 0u;
            radeon_mc_read_bytes(dev, src + (ndw - 1u) * 4u, (uint8_t *) &dw, 4u);
            radeon_cp_write(dev, dst, dw);
            return;
        }
        if (ndw > dev->r3d.scratch_ib_cap) {
            uint32_t *nb = realloc(dev->r3d.scratch_ib_dw, ndw * sizeof(uint32_t));
            if (!nb)
                return;
            dev->r3d.scratch_ib_dw  = nb;
            dev->r3d.scratch_ib_cap = ndw;
        }
        radeon_mc_read_bytes(dev, src, (uint8_t *) dev->r3d.scratch_ib_dw, ndw * 4u);
        for (uint32_t i = 0; i < ndw; i++)
            radeon_3d_write(dev, dst, dev->r3d.scratch_ib_dw[i]);
        return;
    }

    /* General MC memory-to-memory CP DMA (e.g. VRAM <-> AGP/PCI GART readback/upload). */
    if (radeon_mc_is_vram(dev, src))
        radeon_3d_sync_vram_range(dev, src, src + nbytes);
    else
        radeon_3d_flush_host_rt(dev);
    uint8_t  dma_buf[4096];
    uint32_t rem = nbytes;
    uint32_t sa  = src;
    uint32_t da  = dst;
    while (rem > 0u) {
        uint32_t chunk = (rem > sizeof(dma_buf)) ? (uint32_t) sizeof(dma_buf) : rem;
        radeon_mc_read_bytes(dev, sa, dma_buf, chunk);
        radeon_mc_write_bytes(dev, da, dma_buf, chunk);
        sa  += chunk;
        da  += chunk;
        rem -= chunk;
    }
}
