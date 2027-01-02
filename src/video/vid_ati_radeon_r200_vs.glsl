#version 450

/*
 * ATI Radeon R200 (Radeon 8500) -- Vulkan Vertex Shader.
 *
 * Supports all three R200 Vertex Array Processor (VAP) modes:
 *   1. TCL Bypass / Setup Engine (pre-transformed XYZRHW / 2D-in-3D via SE_VTE_CNTL)
 *   2. Fixed-Function Hardware TCL (4-matrix skinning + PV_MATRIX_SEL, 8 lights,
 *      vertex fog, 6-TU texgen + texture matrices, 6 user clip planes, point sprites)
 *   3. Programmable Vertex Shader 1.1 (PVS microcode VM: 128 instructions, 192 vec4
 *      constants, 12 temporaries, relative addressing via a0, full swizzle/negate/mask)
 */

layout(location =  0) in vec4 in_attr0;  /* POS0 (x, y, z, w) */
layout(location =  1) in vec4 in_attr1;  /* NORM0 (nx, ny, nz, 1) */
layout(location =  2) in vec4 in_attr2;  /* COLOR0 (diffuse) */
layout(location =  3) in vec4 in_attr3;  /* COLOR1 (specular) */
layout(location =  4) in vec4 in_attr4;  /* COLOR2 / generic */
layout(location =  5) in vec4 in_attr5;  /* COLOR3 / generic */
layout(location =  6) in vec4 in_attr6;  /* TEX0 */
layout(location =  7) in vec4 in_attr7;  /* TEX1 */
layout(location =  8) in vec4 in_attr8;  /* TEX2 */
layout(location =  9) in vec4 in_attr9;  /* TEX3 */
layout(location = 10) in vec4 in_attr10; /* TEX4 */
layout(location = 11) in vec4 in_attr11; /* TEX5 */
layout(location = 12) in vec4 in_attr12; /* WEIGHTS (w0, w1, w2, w3) */
layout(location = 13) in vec4 in_attr13; /* POS1 / generic */
layout(location = 14) in vec4 in_attr14; /* x=ptsize, y=shin0, z=shin1, w=pv_mtx_sel_bits */
layout(location = 15) in vec4 in_attr15; /* DISCRETE_FOG (x=fog, y=0, z=0, w=1) */

layout(location = 0) out vec4  v_diffuse;
layout(location = 1) out vec4  v_spec;
layout(location = 2) out vec4  v_tc0;
layout(location = 3) out vec4  v_tc1;
layout(location = 4) out vec4  v_tc2;
layout(location = 5) out vec4  v_tc3;
layout(location = 6) out vec4  v_tc4;
layout(location = 7) out vec4  v_tc5;
layout(location = 8) out float v_fog;

out gl_PerVertex {
    vec4  gl_Position;
    float gl_PointSize;
    float gl_ClipDistance[6];
};

layout(set = 0, binding = 0, std140) uniform R200UBO {
    vec4  rt_size;        /* rt_w, rt_h, 1/rt_w, 1/rt_h */
    vec4  vport_scale;    /* xscale, yscale, zscale, point_size */
    vec4  vport_offset;   /* xoffset, yoffset, zoffset, max_point_size */
    uvec4 vap_vte;        /* x=vap_cntl, y=vte_cntl, z=se_cntl, w=re_cntl */
    uvec4 vtx_fmt;        /* x=vtx_fmt_0, y=vtx_fmt_1, z=output_comp_sel, w=vtx_state_cntl */
    uvec4 pp_regs;        /* x=pp_cntl, y=pp_cntl_x, z=pp_misc, w=pp_fog_color */
    uvec4 pp_regs2;       /* x=re_solid_color, y=pvs_cntl_1, z=pvs_cntl_2, w=ucp_vert_blend_ctl */
    uvec4 mat_sel0;       /* x=ms0, y=ms1, z=ms2, w=ms3 */
    uvec4 mat_sel1;       /* x=ms4, y=point_sprite_cntl, z=lm_ctl_0, w=lm_ctl_1 */
    uvec4 per_light;      /* x=pl0, y=pl1, z=pl2, w=pl3 */
    uvec4 tex_proc;       /* x=tp0, y=tp1, z=tp2, w=tp3 */
    uvec4 in_vtx_addr;    /* x=va0, y=va1, z=va2, w=va3 */
    uvec4 txformat[2];    /* txformat[0..5] */
    uvec4 txformat_x[2];  /* txformat_x[0..5] */
    uvec4 txmulti_ctl[2]; /* txmulti_ctl[0..5] */
    uvec4 txfilter[2];    /* txfilter[0..5] */
    vec4  tex_dims[6];    /* w, h, 1/w, 1/h */
    vec4  tfactor[8];     /* RGBA constants 0..7 */
    uvec4 stage[16];      /* (cblend, cblend2, ablend, ablend2) stages 0..15 */
    uvec4 tcl_vec[448];   /* raw u32[4] vector RAM (0x000..0x1BF) */
    vec4  tcl_scl[80];    /* 320 floats scalar RAM (0x000..0x13F) */
    vec4  fog_params;     /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uvec4 fog_table[16];  /* 256 x uint8_t hardware fog lookup table */
} ubo;

vec4 get_vec(uint addr)
{
    return uintBitsToFloat(ubo.tcl_vec[min(addr, 447u)]);
}

float get_scl(uint idx)
{
    uint c = min(idx, 319u);
    return ubo.tcl_scl[c >> 2u][c & 3u];
}

vec4 mul_mat_base(uint base, vec4 v)
{
    uint b = min(base, 444u);
    return vec4(
        dot(get_vec(b + 0u), v),
        dot(get_vec(b + 1u), v),
        dot(get_vec(b + 2u), v),
        dot(get_vec(b + 3u), v)
    );
}

vec4 mul_r200_mat(uint mat_idx, vec4 v)
{
    uint base = 0x80u + (mat_idx & 0x7fu) * 4u;
    if (base + 3u >= 448u)
        base = 0x80u;
    return mul_mat_base(base, v);
}

vec3 mul_r200_mat3(uint mat_idx, vec3 n)
{
    uint base = 0x80u + (mat_idx & 0x7fu) * 4u;
    if (base + 3u >= 448u)
        base = 0x80u;
    return vec3(
        dot(get_vec(base + 0u).xyz, n),
        dot(get_vec(base + 1u).xyz, n),
        dot(get_vec(base + 2u).xyz, n)
    );
}

vec4 get_attr(uint idx)
{
    switch (idx & 15u) {
        case  0u: return in_attr0;
        case  1u: return in_attr1;
        case  2u: return in_attr2;
        case  3u: return in_attr3;
        case  4u: return in_attr4;
        case  5u: return in_attr5;
        case  6u: return in_attr6;
        case  7u: return in_attr7;
        case  8u: return in_attr8;
        case  9u: return in_attr9;
        case 10u: return in_attr10;
        case 11u: return in_attr11;
        case 12u: return in_attr12;
        case 13u: return in_attr13;
        case 14u: return in_attr14;
        default:  return in_attr15;
    }
}

vec4 get_pvs_param(uint idx)
{
    uint p = idx;
    if (p < 96u)
        return get_vec(p);
    if (p < 192u)
        return get_vec(0x100u + (p - 96u));
    return vec4(0.0);
}

float pvs_swiz_comp(vec4 v, uint sel)
{
    if (sel == 0u) return v.x;
    if (sel == 1u) return v.y;
    if (sel == 2u) return v.z;
    if (sel == 3u) return v.w;
    if (sel == 4u) return 0.0;
    return 1.0;
}

vec4 pvs_read_src(uint src_word, vec4 tmps[12], ivec4 a0, uint param_off)
{
    uint reg_class = src_word & 0x0fu;
    bool rel = ((src_word & 0x10u) != 0u);
    uint idx = (src_word >> 5u) & 0xffu;

    vec4 raw;
    if (reg_class == 0u) {
        raw = tmps[min(idx, 11u)];
    } else if (reg_class == 1u) {
        raw = get_attr(idx);
    } else if (reg_class == 2u) {
        int rel_off = 0;
        if (rel) {
            uint a0_sel = (src_word >> 29u) & 3u;
            rel_off = (a0_sel == 0u) ? a0.x : (a0_sel == 1u) ? a0.y : (a0_sel == 2u) ? a0.z : a0.w;
        }
        int pidx = int(param_off) + int(idx) + rel_off;
        raw = (pidx >= 0 && pidx < 192) ? get_pvs_param(uint(pidx)) : vec4(0.0);
    } else {
        /* VSF_IN_CLASS_NONE (9) still applies swizzle (e.g. VSF_UNITY = ONE,ONE,ONE,ONE) and negate! */
        raw = vec4(0.0);
    }

    vec4 r = vec4(
        pvs_swiz_comp(raw, (src_word >> 13u) & 7u),
        pvs_swiz_comp(raw, (src_word >> 16u) & 7u),
        pvs_swiz_comp(raw, (src_word >> 19u) & 7u),
        pvs_swiz_comp(raw, (src_word >> 22u) & 7u)
    );
    if ((src_word & (1u << 25u)) != 0u) r.x = -r.x;
    if ((src_word & (1u << 26u)) != 0u) r.y = -r.y;
    if ((src_word & (1u << 27u)) != 0u) r.z = -r.z;
    if ((src_word & (1u << 28u)) != 0u) r.w = -r.w;
    return r;
}

vec4 apply_write_mask(vec4 old_v, vec4 new_v, uint mask)
{
    vec4 r = old_v;
    if ((mask & 1u) != 0u) r.x = new_v.x;
    if ((mask & 2u) != 0u) r.y = new_v.y;
    if ((mask & 4u) != 0u) r.z = new_v.z;
    if ((mask & 8u) != 0u) r.w = new_v.w;
    return r;
}

vec4 clip_to_vk_ndc(vec4 clip_pos, uint vte_cntl)
{
    float ndc_x_w = clip_pos.x;
    float ndc_y_w = -clip_pos.y;
    float ndc_z_w = clip_pos.z;

    if ((vte_cntl & (1u | 2u)) != 0u) {
        float sx_w = (((vte_cntl & 1u) != 0u) ? (clip_pos.x * ubo.vport_scale.x) : clip_pos.x)
                   + (((vte_cntl & 2u) != 0u) ? (clip_pos.w * ubo.vport_offset.x) : 0.0);
        ndc_x_w = sx_w * ubo.rt_size.z * 2.0 - clip_pos.w;
    }
    if ((vte_cntl & (4u | 8u)) != 0u) {
        float sy_w = (((vte_cntl & 4u) != 0u) ? (clip_pos.y * ubo.vport_scale.y) : clip_pos.y)
                   + (((vte_cntl & 8u) != 0u) ? (clip_pos.w * ubo.vport_offset.y) : 0.0);
        ndc_y_w = sy_w * ubo.rt_size.w * 2.0 - clip_pos.w;
    }
    if ((vte_cntl & (16u | 32u)) != 0u) {
        ndc_z_w = (((vte_cntl & 16u) != 0u) ? (clip_pos.z * ubo.vport_scale.z) : clip_pos.z)
                + (((vte_cntl & 32u) != 0u) ? (clip_pos.w * ubo.vport_offset.z) : 0.0);
    }
    return vec4(ndc_x_w, ndc_y_w, ndc_z_w, clip_pos.w);
}

uint get_per_light_ctl(uint l)
{
    uint word;
    if (l < 2u)      word = ubo.per_light.x;
    else if (l < 4u) word = ubo.per_light.y;
    else if (l < 6u) word = ubo.per_light.z;
    else             word = ubo.per_light.w;
    return ((l & 1u) != 0u) ? (word >> 16u) : (word & 0xffffu);
}

vec4 get_lm1_source(uint src, vec4 mat0, vec4 mat1)
{
    if (src == 1u)  return mat0;
    if (src == 15u) return mat1;
    if (src == 2u)  return in_attr2;
    if (src == 3u)  return in_attr3;
    if (src == 4u)  return in_attr4;
    if (src == 5u)  return in_attr5;
    return mat0;
}

void write_tc_out(vec4 tc[6])
{
    v_tc0 = tc[0];
    v_tc1 = tc[1];
    v_tc2 = tc[2];
    v_tc3 = tc[3];
    v_tc4 = tc[4];
    v_tc5 = tc[5];
}

void main()
{
    uint vap_cntl  = ubo.vap_vte.x;
    uint vte_cntl  = ubo.vap_vte.y;
    uint vtx_fmt_0 = ubo.vtx_fmt.x;
    uint ucp_blend = ubo.pp_regs2.w;

    float pt_size = ((vtx_fmt_0 & (1u << 7u)) != 0u) ? in_attr14.x : ubo.vport_scale.w;
    gl_PointSize  = clamp(max(pt_size, 1.0), 1.0, max(ubo.vport_offset.w, 64.0));

    /* ------------------------------------------------------------------ */
    /* Mode 1: TCL Bypass / Pre-Transformed Setup Engine Vertices         */
    /* ------------------------------------------------------------------ */
    if ((vap_cntl & 1u) == 0u) {
        float w_clip;
        float rhw;
        if ((vte_cntl & (1u << 10u)) != 0u) {
            /* VTX_W0_FMT = 1: W0 is clip W (not 1/W) */
            w_clip = (abs(in_attr0.w) > 1e-12) ? in_attr0.w : 1.0;
            rhw    = 1.0 / w_clip;
        } else {
            /* VTX_W0_FMT = 0: W0 is 1/W (D3D RHW) */
            rhw    = (abs(in_attr0.w) > 1e-12) ? in_attr0.w : 1.0;
            w_clip = 1.0 / rhw;
        }

        float sx = in_attr0.x;
        float sy = in_attr0.y;
        float sz = in_attr0.z;
        if ((vte_cntl & (1u << 8u)) == 0u) {
            /* VTX_XY_FMT = 0: divide by W */
            sx *= rhw;
            sy *= rhw;
        }
        if ((vte_cntl & (1u << 9u)) == 0u) {
            /* VTX_Z_FMT = 0: divide by W */
            sz *= rhw;
        }

        if ((vte_cntl & 1u) != 0u) sx *= ubo.vport_scale.x;
        if ((vte_cntl & 2u) != 0u) sx += ubo.vport_offset.x;
        if ((vte_cntl & 4u) != 0u) sy *= ubo.vport_scale.y;
        if ((vte_cntl & 8u) != 0u) sy += ubo.vport_offset.y;
        if ((vte_cntl & 16u) != 0u) sz *= ubo.vport_scale.z;
        if ((vte_cntl & 32u) != 0u) sz += ubo.vport_offset.z;

        float ndc_x = sx * ubo.rt_size.z * 2.0 - 1.0;
        float ndc_y = sy * ubo.rt_size.w * 2.0 - 1.0;
        float w_out = (w_clip > 1e-6) ? w_clip : 1.0;

        gl_Position = vec4(ndc_x * w_out, ndc_y * w_out, sz * w_out, w_out);

        v_diffuse = in_attr2;
        v_spec    = in_attr3;
        v_fog     = ((vtx_fmt_0 & (1u << 8u)) != 0u) ? in_attr15.x : in_attr3.a;
        v_tc0     = in_attr6;
        v_tc1     = in_attr7;
        v_tc2     = in_attr8;
        v_tc3     = in_attr9;
        v_tc4     = in_attr10;
        v_tc5     = in_attr11;
        for (int i = 0; i < 6; i++)
            gl_ClipDistance[i] = 1.0;
        return;
    }

    /* ------------------------------------------------------------------ */
    /* Mode 2: Programmable Vertex Shader 1.1 (PVS Microcode VM)          */
    /* ------------------------------------------------------------------ */
    if ((vap_cntl & 4u) != 0u) {
        vec4 tmps[12];
        for (int i = 0; i < 12; i++)
            tmps[i] = vec4(0.0);

        vec4 out_pos  = vec4(0.0, 0.0, 0.0, 1.0);
        vec4 out_col0 = get_attr(ubo.in_vtx_addr.y & 15u);
        vec4 out_col1 = get_attr((ubo.in_vtx_addr.y >> 8u) & 15u);
        vec4 out_tc[6];
        out_tc[0] = get_attr((ubo.in_vtx_addr.z >>  0u) & 15u);
        out_tc[1] = get_attr((ubo.in_vtx_addr.z >>  8u) & 15u);
        out_tc[2] = get_attr((ubo.in_vtx_addr.z >> 16u) & 15u);
        out_tc[3] = get_attr((ubo.in_vtx_addr.z >> 24u) & 15u);
        out_tc[4] = get_attr((ubo.in_vtx_addr.w >>  0u) & 15u);
        out_tc[5] = get_attr((ubo.in_vtx_addr.w >>  8u) & 15u);
        float out_fog = 1.0;
        float out_psz = gl_PointSize;
        ivec4 a0      = ivec4(0);

        uint pvs1       = ubo.pp_regs2.y;
        uint pvs2       = ubo.pp_regs2.z;
        uint prog_start = pvs1 & 0x3ffu;
        uint prog_end   = (pvs1 >> 20u) & 0x3ffu;
        uint param_off  = pvs2 & 0x3ffu;

        uint max_pc = min(prog_end, 127u);
        for (uint pc = prog_start; pc <= max_pc; pc++) {
            uint  vaddr = (pc < 64u) ? (0x80u + pc) : (0x180u + (pc - 64u));
            uvec4 inst  = ubo.tcl_vec[vaddr];
            uint  opw   = inst.x;
            uint  opc   = opw & 0xffu;
            uint  dcls  = (opw >> 8u) & 0x1fu;
            uint  didx  = (opw >> 13u) & 0x1fu;
            uint  dmask = (opw >> 20u) & 0x0fu;

            vec4 s0 = pvs_read_src(inst.y, tmps, a0, param_off);
            vec4 s1 = pvs_read_src(inst.z, tmps, a0, param_off);
            vec4 s2 = pvs_read_src(inst.w, tmps, a0, param_off);

            vec4 res = vec4(0.0);
            switch (opc) {
                case 1u: /* DOT */
                    res = vec4(dot(s0, s1));
                    break;
                case 2u: /* MUL */
                    res = s0 * s1;
                    break;
                case 3u: /* ADD */
                    res = s0 + s1;
                    break;
                case 4u:   /* MAD */
                case 128u: /* MAD_2 */
                    res = s0 * s1 + s2;
                    break;
                case 5u: /* DST */
                    res = vec4(1.0, s0.y * s1.y, s0.z, s1.w);
                    break;
                case 6u: /* FRC */
                    res = fract(s0);
                    break;
                case 7u: /* MAX */
                    res = max(s0, s1);
                    break;
                case 8u: /* MIN */
                    res = min(s0, s1);
                    break;
                case 9u: /* SGE */
                    res = vec4(greaterThanEqual(s0, s1));
                    break;
                case 10u: /* SLT */
                    res = vec4(lessThan(s0, s1));
                    break;
                case 13u: /* VE_FLT2FIX_DX (ARL) */
                    res = floor(s0);
                    break;
                case 14u: /* VE_FLT2FIX_DX_RND */
                    res = floor(s0 + 0.5);
                    break;
                case 65u: /* ME_EXP_BASE2_DX (EXPP): reads s0.w on R200 */ {
                    float fl = floor(s0.w);
                    res = vec4(exp2(fl), s0.w - fl, exp2(s0.w), 1.0);
                    break;
                }
                case 66u: /* ME_LOG_BASE2_DX (LOGP): reads s0.w on R200 */ {
                    float ax = max(abs(s0.w), 1e-30);
                    float lg = log2(ax);
                    float fl = floor(lg);
                    res = vec4(fl, ax * exp2(-fl), lg, 1.0);
                    break;
                }
                case 67u: /* ME_EXP_BASEE_FF (EXP_E): reads s0.w on R200 */
                    res = vec4(exp(s0.w));
                    break;
                case 68u: /* LIT */ {
                    float ndl = max(s0.x, 0.0);
                    float ndh = max(s0.y, 0.0);
                    float p   = clamp(s0.w, -128.0, 128.0);
                    float spc = (s0.x > 0.0) ? ((ndh > 0.0) ? pow(ndh, p) : ((p == 0.0) ? 1.0 : 0.0)) : 0.0;
                    res = vec4(1.0, ndl, spc, 1.0);
                    break;
                }
                case 69u: /* POW (s0.x ^ s0.z on R200!) */ {
                    float base = max(abs(s0.x), 1e-30);
                    res = vec4(pow(base, s0.z));
                    break;
                }
                case 70u: /* ME_RECIP_DX */
                case 71u: /* ME_RECIP_FF / IEEE */ {
                    float d = (abs(s0.w) > 1e-30) ? (1.0 / s0.w) : 1e30;
                    res = vec4(d);
                    break;
                }
                case 72u: /* ME_RECIP_SQRT_DX */
                case 73u: /* ME_RECIP_SQRT_FF / IEEE */ {
                    float d = inversesqrt(max(abs(s0.w), 1e-30));
                    res = vec4(d);
                    break;
                }
                case 75u: /* ME_EXP_BASE2_IEEE (EX2): reads s0.w on R200 */
                    res = vec4(exp2(s0.w));
                    break;
                case 76u: /* ME_LOG_BASE2_IEEE (LG2): reads s0.w on R200 */
                    res = vec4(log2(max(abs(s0.w), 1e-30)));
                    break;
                default:
                    break;
            }

            if (dcls == 0u) {
                uint ti = min(didx, 11u);
                tmps[ti] = apply_write_mask(tmps[ti], res, dmask);
            } else if (dcls == 3u) {
                if ((dmask & 1u) != 0u) a0.x = int(floor(res.x));
                if ((dmask & 2u) != 0u) a0.y = int(floor(res.y));
                if ((dmask & 4u) != 0u) a0.z = int(floor(res.z));
                if ((dmask & 8u) != 0u) a0.w = int(floor(res.w));
            } else if (dcls == 4u) {
                out_pos = apply_write_mask(out_pos, res, dmask);
            } else if (dcls == 5u) {
                if (didx == 0u)
                    out_col0 = apply_write_mask(out_col0, res, dmask);
                else
                    out_col1 = apply_write_mask(out_col1, res, dmask);
            } else if (dcls == 6u) {
                uint tci = min(didx, 5u);
                out_tc[tci] = apply_write_mask(out_tc[tci], res, dmask);
            } else if (dcls == 7u) {
                if ((dmask & 1u) != 0u)
                    out_fog = res.x;
            } else if (dcls == 8u) {
                if ((dmask & 1u) != 0u)
                    out_psz = res.x;
            }
        }

        gl_Position  = clip_to_vk_ndc(out_pos, vte_cntl);
        gl_PointSize = clamp(max(out_psz, 1.0), 1.0, max(ubo.vport_offset.w, 64.0));
        v_diffuse    = clamp(out_col0, 0.0, 1.0);
        v_spec       = clamp(out_col1, 0.0, 1.0);
        v_fog        = clamp(out_fog, 0.0, 1.0);
        write_tc_out(out_tc);

        for (int i = 0; i < 6; i++) {
            if ((ucp_blend & (1u << (2u + uint(i)))) != 0u)
                gl_ClipDistance[i] = dot(get_vec(0x60u + uint(i)), out_pos);
            else
                gl_ClipDistance[i] = 1.0;
        }
        return;
    }

    /* ------------------------------------------------------------------ */
    /* Mode 3: Fixed-Function Hardware TCL                                */
    /* ------------------------------------------------------------------ */
    uint ms0    = ubo.mat_sel0.x;
    uint ms1    = ubo.mat_sel0.y;
    uint ms2    = ubo.mat_sel0.z;
    uint ms3    = ubo.mat_sel0.w;
    uint ms4    = ubo.mat_sel1.x;
    uint lm0    = ubo.mat_sel1.z;
    uint lm1    = ubo.mat_sel1.w;
    uint tp0    = ubo.tex_proc.x;
    uint tp1    = ubo.tex_proc.y;
    uint tp2    = ubo.tex_proc.z;
    uint tp3    = ubo.tex_proc.w;

    vec4 obj_pos = vec4(in_attr0.xyz, ((vap_cntl & (1u << 16u)) != 0u) ? 1.0 : in_attr0.w);
    vec4 eye_pos;
    vec4 clip_pos;
    vec3 eye_norm = vec3(0.0, 0.0, 1.0);

    uint weight_cnt = (vtx_fmt_0 >> 2u) & 7u;
    bool pv_msel    = ((vtx_fmt_0 & (1u << 5u)) != 0u);
    uint pv_bits    = floatBitsToUint(in_attr14.w);

    if (weight_cnt > 0u) {
        float w[4];
        w[0] = in_attr12.x;
        w[1] = in_attr12.y;
        w[2] = in_attr12.z;
        w[3] = in_attr12.w;
        uint n_mats = min(weight_cnt, 4u);
        if (weight_cnt < 4u) {
            float sum = 0.0;
            for (uint i = 0u; i < weight_cnt; i++)
                sum += w[i];
            w[weight_cnt] = 1.0 - sum;
            n_mats = weight_cnt + 1u;
        }
        eye_pos  = vec4(0.0);
        eye_norm = vec3(0.0);
        for (uint i = 0u; i < n_mats; i++) {
            uint mv_idx = pv_msel ? ((pv_bits >> (i * 8u)) & 0xffu) : ((ms0 >> (i * 8u)) & 0xffu);
            uint it_idx = pv_msel ? mv_idx : ((ms1 >> (i * 8u)) & 0xffu);
            eye_pos  += w[i] * mul_r200_mat(mv_idx, obj_pos);
            eye_norm += w[i] * mul_r200_mat3(it_idx, in_attr1.xyz);
        }
        clip_pos = mul_mat_base(0xb8u, eye_pos);
    } else {
        uint mv0 = ms0 & 0xffu;
        uint it0 = ms1 & 0xffu;
        uint mp0 = ms2 & 0xffu;
        eye_pos  = mul_r200_mat(mv0, obj_pos);
        if ((ucp_blend & (1u << 22u)) != 0u) {
            clip_pos = mul_mat_base(0xb8u, eye_pos);
        } else {
            clip_pos = mul_r200_mat(mp0, obj_pos);
            if (dot(clip_pos, clip_pos) == 0.0)
                clip_pos = mul_mat_base(0xb8u, eye_pos);
        }
        eye_norm = mul_r200_mat3(it0, in_attr1.xyz);
    }

    if (((lm0 & (1u << 3u)) != 0u || (lm0 & (1u << 4u)) != 0u) && dot(eye_norm, eye_norm) > 1e-12)
        eye_norm = normalize(eye_norm);

    gl_Position = clip_to_vk_ndc(clip_pos, vte_cntl);

    /* User Clip Planes (0..5 at 0x60..0x65) */
    vec4 ucp_v = ((ucp_blend & 1u) != 0u) ? clip_pos
               : (((ucp_blend & 2u) != 0u) ? obj_pos : eye_pos);
    for (int i = 0; i < 6; i++) {
        if ((ucp_blend & (1u << (2u + uint(i)))) != 0u)
            gl_ClipDistance[i] = dot(get_vec(0x60u + uint(i)), ucp_v);
        else
            gl_ClipDistance[i] = 1.0;
    }

    /* Lighting */
    vec4 out_diff = in_attr2;
    vec4 out_spec = in_attr3;

    if ((lm0 & 1u) != 0u) {
        vec4 m0_emi  = get_vec(0xb0u);
        vec4 m0_amb  = get_vec(0xb1u);
        vec4 m0_dif  = get_vec(0xb2u);
        vec4 m0_spc  = get_vec(0xb3u);
        vec4 m1_emi  = get_vec(0xb4u);
        vec4 m1_amb  = get_vec(0xb5u);
        vec4 m1_dif  = get_vec(0xb6u);
        vec4 m1_spc  = get_vec(0xb7u);

        uint emi_src = (lm1 >>  0u) & 15u;
        uint amb_src = (lm1 >>  4u) & 15u;
        uint dif_src = (lm1 >>  8u) & 15u;
        uint spc_src = (lm1 >> 12u) & 15u;

        vec4 m_emi = get_lm1_source(emi_src, m0_emi, m1_emi);
        vec4 m_amb = get_lm1_source(amb_src, m0_amb, m1_amb);
        vec4 m_dif = get_lm1_source(dif_src, m0_dif, m1_dif);
        vec4 m_spc = get_lm1_source(spc_src, m0_spc, m1_spc);

        uint shin_src = (lm0 >> 11u) & 3u;
        float shin = (shin_src == 1u) ? get_scl(0x101u)
                   : ((shin_src == 2u) ? in_attr14.y
                   : ((shin_src == 3u) ? in_attr14.z : get_scl(0x100u)));
        shin = max(shin, 0.0);

        bool model_sp = ((lm0 & (1u << 1u)) != 0u);
        vec3 P = model_sp ? obj_pos.xyz : eye_pos.xyz;
        vec3 N = model_sp ? in_attr1.xyz : eye_norm;
        if (model_sp && ((lm0 & (1u << 3u)) != 0u) && dot(N, N) > 1e-12)
            N = normalize(N);
        bool has_norm = ((vtx_fmt_0 & (1u << 6u)) != 0u);

        vec3 glob_amb = get_vec(0x5cu).rgb;
        vec3 diff_acc = ((emi_src == 0u) ? m0_emi.rgb : m_emi.rgb)
                      + ((amb_src == 0u) ? glob_amb : (glob_amb * m_amb.rgb));
        vec3 spec_acc = vec3(0.0);

        bool local_view = ((lm0 & (1u << 2u)) != 0u);
        vec3 V;
        if (local_view) {
            vec3 eye_v = get_vec(0x5eu).xyz;
            vec3 dv    = model_sp ? (eye_v - P) : (-P);
            V          = (dot(dv, dv) > 1e-12) ? normalize(dv) : vec3(0.0, 0.0, 1.0);
        } else {
            vec3 ev = get_vec(0x5eu).xyz;
            V       = (dot(ev, ev) > 1e-12) ? normalize(ev) : vec3(0.0, 0.0, 1.0);
        }

        for (uint l = 0u; l < 8u; l++) {
            uint plc = get_per_light_ctl(l);
            if ((plc & 1u) == 0u)
                continue;

            vec3 l_amb = get_vec(0x28u + l).rgb;
            vec3 l_dif = get_vec(0x30u + l).rgb;
            vec3 l_spc = get_vec(0x38u + l).rgb;
            vec4 l_dp  = get_vec(0x40u + l);
            vec4 l_hw  = get_vec(0x48u + l);
            vec4 l_att = get_vec(0x50u + l);

            bool  is_local = ((plc & (1u << 3u)) != 0u);
            vec3  L;
            float att = 1.0;

            if (is_local) {
                vec3  dl    = l_dp.xyz - P;
                float dist2 = dot(dl, dl);
                float dist  = sqrt(max(dist2, 1e-12));
                L           = dl / dist;

                if ((plc & (1u << 6u)) != 0u) {
                    float rcut2 = get_scl(0x28u + l);
                    if (rcut2 > 0.0 && dist2 > rcut2)
                        continue;
                    float denom = l_att.x + l_att.y * dist + l_att.z * dist2;
                    if (denom > 1e-6)
                        att = 1.0 / denom;
                }
            } else {
                L = (dot(l_dp.xyz, l_dp.xyz) > 1e-12) ? normalize(l_dp.xyz) : vec3(0.0, 0.0, 1.0);
            }

            if ((plc & (1u << 4u)) != 0u) {
                float spot_dot = dot(-L, l_hw.xyz);
                float cutoff   = get_scl(0x18u + l);
                if (spot_dot < cutoff)
                    att = 0.0;
                else
                    att *= pow(max(spot_dot, 0.0), max(get_scl(0x10u + l), 0.0));
            }

            if ((plc & (1u << 1u)) != 0u)
                diff_acc += att * ((amb_src == 0u) ? l_amb : (l_amb * m_amb.rgb));

            if (has_norm || ((lm0 & (1u << 9u)) == 0u)) {
                float ndotl = max(dot(N, L), 0.0);
                if (ndotl > 0.0) {
                    diff_acc += att * ndotl * ((dif_src == 0u) ? l_dif : (l_dif * m_dif.rgb));

                    if (((lm0 & (1u << 5u)) != 0u) && ((plc & (1u << 2u)) != 0u)) {
                        vec3 H;
                        if (is_local || local_view) {
                            vec3 hv = L + V;
                            H       = (dot(hv, hv) > 1e-12) ? normalize(hv) : vec3(0.0, 0.0, 1.0);
                        } else {
                            H = (dot(l_hw.xyz, l_hw.xyz) > 1e-12) ? normalize(l_hw.xyz) : normalize(L + V);
                        }
                        float ndoth = max(dot(N, H), 0.0);
                        if (ndoth > 0.0) {
                            float sf = (shin > 0.0) ? pow(ndoth, shin) : 1.0;
                            spec_acc += att * sf * ((spc_src == 0u) ? l_spc : (l_spc * m_spc.rgb));
                        }
                    }
                }
            }
        }

        if ((lm0 & (1u << 6u)) != 0u) {
            out_diff.rgb = clamp(diff_acc + spec_acc, 0.0, 1.0);
            out_spec.rgb = vec3(0.0);
        } else {
            out_diff.rgb = clamp(diff_acc, 0.0, 1.0);
            out_spec.rgb = clamp(spec_acc, 0.0, 1.0);
        }
        out_diff.a = clamp(((dif_src == 0u) ? m0_dif.a : m_dif.a), 0.0, 1.0);
    }

    /* Vertex Fog */
    uint  fog_mode = (ucp_blend >> 8u) & 3u;
    float fog_val  = ((vtx_fmt_0 & (1u << 8u)) != 0u) ? in_attr15.x : out_spec.a;
    if (fog_mode != 0u) {
        vec4 fp     = get_vec(0x5du);
        bool radial = ((ucp_blend & (1u << 10u)) != 0u);
        if (fog_mode == 3u) {
            /* Linear fog: R200 VS_FOG_PARAM (0x5d) stores fp.z = +/-1/(end-start), fp.y = end/(end-start).
             * R200 HW linear fog feeds unsigned eye distance |eye_pos.z| (or radial length) when
             * fp.z < 0 (used by both Catalyst D3D and Catalyst OpenGL), and signed eye_pos.z when
             * fp.z >= 0 with eye_pos.z < 0 (Mesa OpenGL). */
            float dist = radial ? length(eye_pos.xyz) : abs(eye_pos.z);
            float fz   = (fp.z >= 0.0 && eye_pos.z < 0.0) ? -dist : dist;
            fog_val    = clamp(fz * fp.z + fp.y, 0.0, 1.0);
        } else {
            /* EXP stores fp.z = +/-density; EXP2 pre-squares fp.z = -density^2 (base-e via ME_EXP_BASEE_FF). */
            float fz = radial ? length(eye_pos.xyz) : abs(eye_pos.z);
            if (fog_mode == 1u)
                fog_val = clamp(exp(-abs(fp.z) * fz), 0.0, 1.0);
            else
                fog_val = clamp(exp(-abs(fp.z) * fz * fz), 0.0, 1.0);
        }
        out_spec.a = fog_val;
    }

    /* 6 Texture Units: TexGen + Texture Matrices */
    vec3 eye_u = (dot(eye_pos.xyz, eye_pos.xyz) > 1e-12) ? normalize(eye_pos.xyz) : vec3(0.0, 0.0, -1.0);
    vec4 in_tc[6];
    in_tc[0] = in_attr6;
    in_tc[1] = in_attr7;
    in_tc[2] = in_attr8;
    in_tc[3] = in_attr9;
    in_tc[4] = in_attr10;
    in_tc[5] = in_attr11;

    vec4 out_tc[6];
    for (uint u = 0u; u < 6u; u++) {
        uint src_sel = (tp1 >> (u * 4u)) & 15u;
        vec4 tc;

        if (src_sel <= 5u) {
            tc = in_tc[src_sel];
        } else if (src_sel == 8u) {
            tc = obj_pos;
        } else if (src_sel == 9u) {
            tc = eye_pos;
        } else if (src_sel == 10u) {
            tc = vec4(eye_norm, 1.0);
        } else if (src_sel == 11u) {
            vec3 r = reflect(eye_u, eye_norm);
            tc = vec4(r, 1.0);
        } else if (src_sel == 13u) {
            vec3  r = reflect(eye_u, eye_norm);
            float m = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0));
            if (m < 1e-6) m = 1.0;
            tc = vec4(r.x / m + 0.5, r.y / m + 0.5, 0.0, 1.0);
        } else {
            uint in_idx = (tp3 >> (u * 4u)) & 7u;
            tc = in_tc[min(in_idx, 5u)];
        }

        if ((tp0 & (1u << 16u)) != 0u)
            tc.w = 1.0;

        bool do_mat = ((tp0 & (1u << (8u + u))) != 0u) || ((tp0 & (1u << u)) != 0u);
        if (do_mat) {
            uint tm_idx = (u < 4u) ? ((ms3 >> (u * 8u)) & 0xffu) : ((ms4 >> ((u - 4u) * 8u)) & 0xffu);
            vec4 mtc    = mul_r200_mat(tm_idx, tc);
            uint cmask  = (tp2 >> (u * 4u)) & 15u;
            if (cmask == 0u)
                cmask = 15u;
            tc = apply_write_mask(tc, mtc, cmask);
        }
        out_tc[u] = tc;
    }

    v_diffuse = out_diff;
    v_spec    = out_spec;
    v_fog     = fog_val;
    write_tc_out(out_tc);
}
