#version 450

/*
 * ATI Radeon R200 (Radeon 8500) -- Vulkan Fragment Shader.
 *
 * Implements the full R200 6-Texture-Unit 2-Phase Pixel Shader 1.4 /
 * GL_ATI_fragment_shader & Fixed-Function Combiner pipeline:
 *   - Pass 1 (when PP_CNTL.MULTI_PASS_ENABLE): Pass-1 texld/texcrd via PP_CNTL_X
 *     + TXMULTI_CTL, followed by ALU stages 8..15 writing r0..r5.
 *   - Pass 2 / Single-Pass: 6-TU 2D/Cube/Projective/Dependent texld & texcrd,
 *     followed by ALU stages 0..7 (with TEX_BLEND_7_ENABLE = bit 11).
 *   - All R200 combiner ops (MADD, CND0, LERP, DOT3, DOT4, CND, DOT2_ADD),
 *     input replicate, COMP/BIAS/2X/NEG, output scale (1x..8x, /2../8),
 *     clamp (WRAP, 0..1, -8..8), write masks, rotate, and TXA_DOT_ALPHA.
 *   - Specular add, fog blend (depth/W/diffuse.a/spec.a/vtx_fog), alpha test, texkill.
 */

layout(location = 0) in vec4  v_diffuse;
layout(location = 1) in vec4  v_spec;
layout(location = 2) in vec4  v_tc0;
layout(location = 3) in vec4  v_tc1;
layout(location = 4) in vec4  v_tc2;
layout(location = 5) in vec4  v_tc3;
layout(location = 6) in vec4  v_tc4;
layout(location = 7) in vec4  v_tc5;
layout(location = 8) in float v_fog;

layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform R200UBO {
    vec4  rt_size;
    vec4  vport_scale;
    vec4  vport_offset;
    uvec4 vap_vte;        /* x=vap_cntl, y=vte_cntl, z=se_cntl, w=re_cntl */
    uvec4 vtx_fmt;
    uvec4 pp_regs;        /* x=pp_cntl, y=pp_cntl_x, z=pp_misc, w=pp_fog_color */
    uvec4 pp_regs2;       /* x=re_solid_color, y=pvs_cntl_1, z=pvs_cntl_2, w=ucp_vert_blend_ctl */
    uvec4 mat_sel0;
    uvec4 mat_sel1;
    uvec4 per_light;
    uvec4 tex_proc;
    uvec4 in_vtx_addr;
    uvec4 txformat[2];
    uvec4 txformat_x[2];
    uvec4 txmulti_ctl[2];
    uvec4 txfilter[2];
    vec4  tex_dims[6];
    vec4  tfactor[8];
    uvec4 stage[16];
    uvec4 tcl_vec[448];
    vec4  tcl_scl[80];
    vec4  fog_params;     /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uvec4 fog_table[16];  /* 256 x uint8_t hardware fog lookup table */
} ubo;

layout(set = 0, binding = 1) uniform sampler2D   u_tex[6];
layout(set = 0, binding = 2) uniform samplerCube u_cube[6];

vec4 sample_tex2d(int u, vec2 uv)
{
    switch (u) {
        case 0: return texture(u_tex[0], uv);
        case 1: return texture(u_tex[1], uv);
        case 2: return texture(u_tex[2], uv);
        case 3: return texture(u_tex[3], uv);
        case 4: return texture(u_tex[4], uv);
        default: return texture(u_tex[5], uv);
    }
}

vec4 sample_texcube(int u, vec3 dir)
{
    switch (u) {
        case 0: return texture(u_cube[0], dir);
        case 1: return texture(u_cube[1], dir);
        case 2: return texture(u_cube[2], dir);
        case 3: return texture(u_cube[3], dir);
        case 4: return texture(u_cube[4], dir);
        default: return texture(u_cube[5], dir);
    }
}

uint get_u6(uvec4 arr[2], int u)
{
    return (u < 4) ? arr[0][u] : arr[1][u - 4];
}

vec4 get_vtc(uint route)
{
    switch (route) {
        case 0u: return v_tc0;
        case 1u: return v_tc1;
        case 2u: return v_tc2;
        case 3u: return v_tc3;
        case 4u: return v_tc4;
        default: return v_tc5;
    }
}

vec4 unpack_bgra8(uint c)
{
    return vec4(
        float((c >> 16u) & 255u) / 255.0,
        float((c >>  8u) & 255u) / 255.0,
        float((c >>  0u) & 255u) / 255.0,
        float((c >> 24u) & 255u) / 255.0
    );
}

float sample_fog_table(float t)
{
    float idx = clamp(t, 0.0, 1.0) * 255.0;
    uint  i0  = uint(idx);
    uint  i1  = min(i0 + 1u, 255u);
    float fr  = idx - float(i0);
    uint  w0  = ubo.fog_table[i0 >> 4u][(i0 >> 2u) & 3u];
    uint  w1  = ubo.fog_table[i1 >> 4u][(i1 >> 2u) & 3u];
    float f0  = float((w0 >> ((i0 & 3u) * 8u)) & 255u) / 255.0;
    float f1  = float((w1 >> ((i1 & 3u) * 8u)) & 255u) / 255.0;
    return mix(f0, f1, fr);
}

vec4 sample_unit(int u, vec4 tc, uint tcmode, bool is_lookup_disable, bool is_d3d_stq, uint vte_cntl)
{
    uint txfmt  = get_u6(ubo.txformat, u);
    uint txfilt = get_u6(ubo.txfilter, u);

    /* R200 texkill (KILL_LT_ZERO = bit 30 of PP_TXFILTER) */
    if ((txfilt & (1u << 30u)) != 0u) {
        if (tc.x < 0.0 || tc.y < 0.0 || tc.z < 0.0)
            discard;
    }

    /* Projective divide uses tc.z in D3D STQ mode or when w==1 and z!=0 in 3-comp proj,
       and tc.w in 4-component OpenGL projection. */
    bool  do_proj = (tcmode == 3u || tcmode == 5u);
    float q_div   = is_d3d_stq ? tc.z : tc.w;
    if (do_proj && abs(q_div) < 1e-6)
        q_div = (abs(tc.z) > 1e-6) ? tc.z : 1.0;

    if (is_lookup_disable) {
        /* texcrd / ATI_FRAGMENT_SHADER_PASS_OP: pass coordinates directly into r[u] */
        if (do_proj)
            return vec4(tc.xyz / q_div, 1.0);
        if (tcmode == 0u)
            return vec4(tc.xy, 0.0, 1.0);
        if (tcmode == 6u)
            return vec4(tc.x, 0.0, 0.0, 1.0);
        if (tcmode == 7u)
            return vec4(0.0);
        return vec4(tc.xyz, tc.w);
    }

    vec4 s;
    bool is_cube = ((txfmt & (1u << 30u)) != 0u) || (tcmode == 1u);
    if (is_cube) {
        vec3 dir = tc.xyz;
        if (dot(dir, dir) < 1e-12)
            dir = vec3(0.0, 0.0, 1.0);
        s = sample_texcube(u, dir);
    } else {
        vec2 uv = tc.xy;
        if (tcmode == 6u || tcmode == 5u)
            uv.y = 0.5;
        if (do_proj)
            uv /= q_div;
        vec4 td = ubo.tex_dims[u];
        if (((txfmt & (1u << 7u)) != 0u) && ((vte_cntl & (1u << 12u)) != 0u)) {
            uv *= td.zw;
            if (td.x < 0.99999)
                uv.x = clamp(uv.x, 0.0, td.x - 0.5 * td.z);
            if (td.y < 0.99999)
                uv.y = clamp(uv.y, 0.0, td.y - 0.5 * td.w);
        } else {
            if (td.x < 0.99999)
                uv.x = clamp(uv.x * td.x, 0.0, td.x - 0.5 * td.z);
            if (td.y < 0.99999)
                uv.y = clamp(uv.y * td.y, 0.0, td.y - 0.5 * td.w);
        }
        s = sample_tex2d(u, uv);
    }

    uint fmt_code = txfmt & 31u;
    if ((txfmt & (1u << 6u)) == 0u && fmt_code != 18u && fmt_code != 19u && fmt_code != 20u)
        s.a = 1.0;
    return s;
}

vec3 fetch_c_arg(uint code, uint repl, uint mod4, vec4 cur, vec4 diff, vec4 spec,
                 vec4 tf0, vec4 tf1, vec4 r[6])
{
    vec3 v;
    switch (code) {
        case  0u: v = vec3(0.0); break;
        case  2u: v = cur.rgb;   break;
        case  3u: v = cur.aaa;   break;
        case  4u: v = diff.rgb;  break;
        case  5u: v = diff.aaa;  break;
        case  6u: v = spec.rgb;  break;
        case  7u: v = spec.aaa;  break;
        case  8u: v = tf0.rgb;   break;
        case  9u: v = tf0.aaa;   break;
        case 10u: v = r[0].rgb;  break;
        case 11u: v = r[0].aaa;  break;
        case 12u: v = r[1].rgb;  break;
        case 13u: v = r[1].aaa;  break;
        case 14u: v = r[2].rgb;  break;
        case 15u: v = r[2].aaa;  break;
        case 16u: v = r[3].rgb;  break;
        case 17u: v = r[3].aaa;  break;
        case 18u: v = r[4].rgb;  break;
        case 19u: v = r[4].aaa;  break;
        case 20u: v = r[5].rgb;  break;
        case 21u: v = r[5].aaa;  break;
        case 26u: v = tf1.rgb;   break;
        case 27u: v = tf1.aaa;   break;
        default:  v = vec3(0.0); break;
    }

    if (repl == 1u)      v = v.rrr;
    else if (repl == 2u) v = v.ggg;
    else if (repl == 3u) v = v.bbb;

    if ((mod4 & 1u) != 0u) v = vec3(1.0) - v; /* COMP */
    if ((mod4 & 2u) != 0u) v = v - vec3(0.5); /* BIAS */
    if ((mod4 & 4u) != 0u) v = v * 2.0;       /* 2X */
    if ((mod4 & 8u) != 0u) v = -v;            /* NEGATE */
    return v;
}

float fetch_a_arg(uint code, uint repl, uint mod4, vec4 cur, vec4 diff, vec4 spec,
                  vec4 tf0, vec4 tf1, vec4 r[6])
{
    vec4 src;
    switch (code & ~1u) {
        case  0u: src = vec4(0.0); break;
        case  2u: src = cur;       break;
        case  4u: src = diff;      break;
        case  6u: src = spec;      break;
        case  8u: src = tf0;       break;
        case 10u: src = r[0];      break;
        case 12u: src = r[1];      break;
        case 14u: src = r[2];      break;
        case 16u: src = r[3];      break;
        case 18u: src = r[4];      break;
        case 20u: src = r[5];      break;
        case 26u: src = tf1;       break;
        default:  src = vec4(0.0); break;
    }

    float v;
    if ((code & 1u) == 0u) {
        v = src.a;
    } else {
        if (repl == 1u)      v = src.r;
        else if (repl == 2u) v = src.g;
        else                 v = src.b;
    }

    if ((mod4 & 1u) != 0u) v = 1.0 - v; /* COMP */
    if ((mod4 & 2u) != 0u) v = v - 0.5; /* BIAS */
    if ((mod4 & 4u) != 0u) v = v * 2.0; /* 2X */
    if ((mod4 & 8u) != 0u) v = -v;      /* NEGATE */
    return v;
}

float apply_scale_f(float v, uint sc)
{
    if (sc == 1u) return v * 2.0;
    if (sc == 2u) return v * 4.0;
    if (sc == 3u) return v * 8.0;
    if (sc == 5u) return v * 0.5;
    if (sc == 6u) return v * 0.25;
    if (sc == 7u) return v * 0.125;
    return v;
}

vec3 apply_scale_v3(vec3 v, uint sc)
{
    if (sc == 1u) return v * 2.0;
    if (sc == 2u) return v * 4.0;
    if (sc == 3u) return v * 8.0;
    if (sc == 5u) return v * 0.5;
    if (sc == 6u) return v * 0.25;
    if (sc == 7u) return v * 0.125;
    return v;
}

float apply_clamp_f(float v, uint cl)
{
    if (cl == 1u) return clamp(v, 0.0, 1.0);
    if (cl == 2u) return clamp(v, -8.0, 8.0);
    return v;
}

vec3 apply_clamp_v3(vec3 v, uint cl)
{
    if (cl == 1u) return clamp(v, 0.0, 1.0);
    if (cl == 2u) return clamp(v, -8.0, 8.0);
    return v;
}

void exec_stage(uvec4 st, inout vec4 r[6], inout vec4 cur, vec4 diff, vec4 spec, inout bool wrote_r0)
{
    uint cb  = st.x;
    uint cb2 = st.y;
    uint ab  = st.z;
    uint ab2 = st.w;

    vec4 c_tf0 = ubo.tfactor[cb2 & 7u];
    vec4 c_tf1 = ubo.tfactor[(cb2 >> 4u) & 7u];
    vec4 a_tf0 = ubo.tfactor[ab2 & 7u];
    vec4 a_tf1 = ubo.tfactor[(ab2 >> 4u) & 7u];

    /* Color arguments */
    vec3 ca  = fetch_c_arg((cb >>  0u) & 31u, (cb2 >> 26u) & 3u, (cb >> 16u) & 15u, cur, diff, spec, c_tf0, c_tf1, r);
    vec3 cbv = fetch_c_arg((cb >>  5u) & 31u, (cb2 >> 28u) & 3u, (cb >> 20u) & 15u, cur, diff, spec, c_tf0, c_tf1, r);
    vec3 cc  = fetch_c_arg((cb >> 10u) & 31u, (cb2 >> 30u) & 3u, (cb >> 24u) & 15u, cur, diff, spec, c_tf0, c_tf1, r);

    /* Alpha arguments */
    float aa  = fetch_a_arg((ab >>  0u) & 31u, (ab2 >> 26u) & 3u, (ab >> 16u) & 15u, cur, diff, spec, a_tf0, a_tf1, r);
    float abv = fetch_a_arg((ab >>  5u) & 31u, (ab2 >> 28u) & 3u, (ab >> 20u) & 15u, cur, diff, spec, a_tf0, a_tf1, r);
    float ac  = fetch_a_arg((ab >> 10u) & 31u, (ab2 >> 30u) & 3u, (ab >> 24u) & 15u, cur, diff, spec, a_tf0, a_tf1, r);

    /* Color op */
    uint cop = (cb >> 28u) & 7u;
    vec3 cres;
    if (cop == 0u) {
        cres = ca * cbv + cc;
    } else if (cop == 2u) {
        cres = vec3((cc.r >= 0.0) ? ca.r : cbv.r,
                    (cc.g >= 0.0) ? ca.g : cbv.g,
                    (cc.b >= 0.0) ? ca.b : cbv.b);
    } else if (cop == 3u) {
        /* R200 LERP: mix(A, B, C) = B * C + A * (1 - C) */
        cres = mix(ca, cbv, cc);
    } else if (cop == 4u) {
        cres = vec3(dot(ca, cbv));
    } else if (cop == 5u) {
        cres = vec3(dot(ca, cbv) + aa * abv);
    } else if (cop == 6u) {
        cres = vec3((cc.r > 0.5) ? ca.r : cbv.r,
                    (cc.g > 0.5) ? ca.g : cbv.g,
                    (cc.b > 0.5) ? ca.b : cbv.b);
    } else if (cop == 7u) {
        cres = vec3(ca.r * cbv.r + ca.g * cbv.g + cc.b);
    } else {
        cres = ca * cbv + cc;
    }

    float dot_raw = cres.r;
    cres = apply_scale_v3(cres, (cb2 >> 8u) & 7u);
    cres = apply_clamp_v3(cres, (cb2 >> 12u) & 3u);

    /* Alpha op */
    uint  aop = (ab >> 28u) & 7u;
    float ares;
    if ((ab2 & (1u << 20u)) != 0u) {
        /* TXA_DOT_ALPHA: copy color dot product into alpha */
        ares = dot_raw;
    } else if (aop == 0u) {
        ares = aa * abv + ac;
    } else if (aop == 2u) {
        ares = (ac >= 0.0) ? aa : abv;
    } else if (aop == 3u) {
        ares = mix(aa, abv, ac);
    } else if (aop == 6u) {
        ares = (ac > 0.5) ? aa : abv;
    } else {
        ares = aa * abv + ac;
    }

    ares = apply_scale_f(ares, (ab2 >> 8u) & 7u);
    ares = apply_clamp_f(ares, (ab2 >> 12u) & 3u);

    /* Write color output */
    uint cdst  = (cb2 >> 16u) & 7u;
    uint cmask = (cb2 >> 20u) & 7u;
    if (cdst >= 1u && cdst <= 6u && cmask != 7u) {
        int  ri = int(cdst - 1u);
        vec3 ov = r[ri].rgb;
        if (cmask == 0u)      ov    = cres;
        else if (cmask == 1u) ov.rg = cres.rg;
        else if (cmask == 2u) ov.rb = cres.rb;
        else if (cmask == 3u) ov.r  = cres.r;
        else if (cmask == 4u) ov.gb = cres.gb;
        else if (cmask == 5u) ov.g  = cres.g;
        else if (cmask == 6u) ov.b  = cres.b;
        r[ri].rgb = ov;
        if (ri == 0) {
            cur.rgb  = ov;
            wrote_r0 = true;
        }
    }

    /* Write alpha output */
    uint adst = (ab2 >> 16u) & 7u;
    if (adst >= 1u && adst <= 6u) {
        int ri  = int(adst - 1u);
        r[ri].a = ares;
        if (ri == 0) {
            cur.a    = ares;
            wrote_r0 = true;
        }
    }
}

void main()
{
    uint vte_cntl  = ubo.vap_vte.y;
    uint se_cntl   = ubo.vap_vte.z;
    uint re_cntl   = ubo.vap_vte.w;
    uint pp_cntl   = ubo.pp_regs.x;
    uint pp_cntl_x = ubo.pp_regs.y;
    uint pp_misc   = ubo.pp_regs.z;
    uint fog_reg   = ubo.pp_regs.w;

    vec4 diff = v_diffuse;
    if ((se_cntl & (3u << 8u)) == 0u)
        diff.rgb = unpack_bgra8(ubo.pp_regs2.x).rgb;
    if ((se_cntl & (3u << 10u)) == 0u)
        diff.a = unpack_bgra8(ubo.pp_regs2.x).a;

    vec4 r[6];
    for (int i = 0; i < 6; i++)
        r[i] = vec4(0.0, 0.0, 0.0, 1.0);
    r[0] = diff;

    vec4 cur      = diff;
    bool wrote_r0 = false;
    bool mp       = ((pp_cntl & (1u << 19u)) != 0u);

    /* ------------------------------------------------------------------ */
    /* Phase 1 (PS 1.4 Two-Pass): stages 8..15                            */
    /* ------------------------------------------------------------------ */
    vec4 p1_r[6];
    for (int i = 0; i < 6; i++)
        p1_r[i] = vec4(0.0);

    if (mp) {
        for (int u = 0; u < 6; u++) {
            if ((pp_cntl_x & (1u << uint(u))) == 0u)
                continue;
            uint mctl      = get_u6(ubo.txmulti_ctl, u);
            uint route     = (mctl >> 4u) & 7u;
            uint tcmode    = (mctl >> 1u) & 7u;
            bool lookup_dis = ((mctl & 1u) != 0u);
            bool d3d_stq   = ((re_cntl & (1u << (16u + route * 2u))) != 0u);
            r[u] = sample_unit(u, get_vtc(route), tcmode, lookup_dis, d3d_stq, vte_cntl);
        }

        bool dummy_wr = false;
        for (int s = 0; s < 8; s++) {
            if ((pp_cntl_x & (1u << (12u + uint(s)))) == 0u)
                continue;
            exec_stage(ubo.stage[8 + s], r, cur, diff, v_spec, dummy_wr);
        }
        for (int i = 0; i < 6; i++)
            p1_r[i] = r[i];
    }

    /* ------------------------------------------------------------------ */
    /* Phase 2 / Single-Pass: texture fetch + stages 0..7                 */
    /* ------------------------------------------------------------------ */
    for (int u = 0; u < 6; u++) {
        if ((pp_cntl & (1u << (4u + uint(u)))) == 0u)
            continue;
        uint txfmt      = get_u6(ubo.txformat, u);
        uint txfmt_x    = get_u6(ubo.txformat_x, u);
        uint mctl       = get_u6(ubo.txmulti_ctl, u);
        uint tcmode     = (txfmt_x >> 16u) & 7u;
        bool lookup_dis = ((txfmt & (1u << 27u)) != 0u);
        uint dep_reg    = (mctl >> 24u) & 7u;

        vec4 tc;
        bool d3d_stq = false;
        if (mp && dep_reg >= 2u) {
            /* Dependent texture lookup from Phase 1 r[dep_reg - 2] */
            tc = p1_r[min(dep_reg - 2u, 5u)];
            d3d_stq = true;
        } else {
            uint route = (txfmt >> 24u) & 7u;
            tc         = get_vtc(route);
            d3d_stq    = ((re_cntl & (1u << (16u + route * 2u))) != 0u);
        }
        r[u] = sample_unit(u, tc, tcmode, lookup_dis, d3d_stq, vte_cntl);
    }

    bool any_blend = false;
    for (int s = 0; s < 8; s++) {
        uint en_bit = (s < 7) ? (1u << (12u + uint(s))) : (1u << 11u);
        if ((pp_cntl & en_bit) == 0u)
            continue;
        any_blend = true;
        exec_stage(ubo.stage[s], r, cur, diff, v_spec, wrote_r0);
    }

    /* When no combiner ALU stage is enabled (e.g. direct copy with PP_CNTL =
       TEX_0_ENABLE only), R200 outputs r[0] (which holds the sampled TU0 color
       if TEX_0_ENABLE is set, or diff otherwise). */
    vec4 res = (any_blend && !wrote_r0) ? cur : r[0];

    /* Specular add */
    if ((pp_cntl & (1u << 21u)) != 0u)
        res.rgb = clamp(res.rgb + v_spec.rgb, 0.0, 1.0);

    /* Fog blend */
    if ((pp_cntl & (1u << 22u)) != 0u) {
        vec3  fog_clr = unpack_bgra8(fog_reg).rgb;
        uint  fog_src = (fog_reg >> 25u) & 7u;
        bool  fog_tbl = ((fog_reg & (1u << 24u)) != 0u);
        float f;
        if (fog_src == 2u) {
            f = v_diffuse.a;
        } else if (fog_src == 3u) {
            f = v_spec.a;
        } else if (fog_src == 4u || !fog_tbl) {
            f = v_fog;
        } else if (fog_src == 1u) {
            /* R200_FOG_TABLE + R200_FOG_USE_W */
            float w_eye = (abs(gl_FragCoord.w) > 1e-12) ? (1.0 / gl_FragCoord.w) : 0.0;
            float scale = (abs(ubo.fog_params.x) > 1e-12) ? ubo.fog_params.x : 1.0;
            f = sample_fog_table(w_eye / scale + ubo.fog_params.y);
        } else {
            /* R200_FOG_TABLE + R200_FOG_USE_DEPTH */
            f = sample_fog_table(gl_FragCoord.z);
        }
        res.rgb = mix(fog_clr, res.rgb, clamp(f, 0.0, 1.0));
    }

    /* Alpha test */
    if ((pp_cntl & (1u << 23u)) != 0u) {
        float ref_a = float(pp_misc & 255u) / 255.0;
        uint  aop   = (pp_misc >> 8u) & 7u;
        float a     = clamp(res.a, 0.0, 1.0);
        bool  pass  = true;
        switch (aop) {
            case 0u: pass = false; break;
            case 1u: pass = (a <  ref_a - 0.5 / 255.0); break;
            case 2u: pass = (a <= ref_a + 0.5 / 255.0); break;
            case 3u: pass = (abs(a - ref_a) <= 0.5 / 255.0); break;
            case 4u: pass = (a >= ref_a - 0.5 / 255.0); break;
            case 5u: pass = (a >  ref_a + 0.5 / 255.0); break;
            case 6u: pass = (abs(a - ref_a) > 0.5 / 255.0); break;
            case 7u: pass = true; break;
        }
        if (!pass)
            discard;
    }

    out_color = clamp(res, 0.0, 1.0);
}
