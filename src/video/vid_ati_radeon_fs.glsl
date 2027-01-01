#version 450

/*
 * ATI Radeon R100 (Radeon 7200) -- Vulkan Fragment Shader.
 *
 * Implements R100 3-Texture-Unit sampling, 3-stage programmable color/alpha
 * combiners (ADD, SUBTRACT, ADDSIGNED, BLEND, DOT3, 1x/2x/4x scale, clamp),
 * specular add, fog blend, and alpha test.
 */

layout(location = 0) in vec4 v_diffuse;
layout(location = 1) in vec4 v_spec;
layout(location = 2) in vec4 v_tc0;
layout(location = 3) in vec4 v_tc1;
layout(location = 4) in vec4 v_tc2;
layout(location = 5) in float v_fog;

layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform RadeonUBO {
    vec4  rt_size;
    vec4  vport_scale;
    vec4  vport_offset;
    uvec4 flags;           /* x=tcl_en, y=se_cntl, z=se_coord_fmt, w=pp_cntl */
    uvec4 pp_regs;         /* x=pp_misc, y=pp_fog_color, z=re_solid_color, w=tcl_output_vtx_sel */
    uvec4 tcl_ctl;
    uvec4 tcl_light_ctl;
    uvec4 tcl_light_ctl2;
    uvec4 txcblend;
    uvec4 txablend;
    uvec4 txformat;
    vec4  tfactor[3];
    vec4  tex_dims[3];
    vec4  mat_emissive;
    vec4  mat_ambient;
    vec4  mat_diffuse;
    vec4  mat_specular;
    vec4  tcl_vec[128];
    vec4  tcl_scl[16];
    vec4  fog_params;      /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uvec4 fog_table[16];   /* 256 x uint8_t hardware fog lookup table */
} ubo;

layout(set = 0, binding = 1) uniform sampler2D u_tex[3];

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

vec3 fetch_color_arg(uint code, vec4 cur, vec4 diff, vec4 spec, vec4 tfac, vec4 t0, vec4 t1, vec4 t2)
{
    switch (code) {
        case 0u:  return vec3(0.0);
        case 2u:  return cur.rgb;
        case 3u:  return cur.aaa;
        case 4u:  return diff.rgb;
        case 5u:  return diff.aaa;
        case 6u:  return spec.rgb;
        case 7u:  return spec.aaa;
        case 8u:  return tfac.rgb;
        case 9u:  return tfac.aaa;
        case 10u: return t0.rgb;
        case 11u: return t0.aaa;
        case 12u: return t1.rgb;
        case 13u: return t1.aaa;
        case 14u: return t2.rgb;
        case 15u: return t2.aaa;
        default:  return vec3(0.0);
    }
}

float fetch_alpha_arg(uint code, vec4 cur, vec4 diff, vec4 spec, vec4 tfac, vec4 t0, vec4 t1, vec4 t2)
{
    switch (code) {
        case 0u: return 0.0;
        case 1u: return cur.a;
        case 2u: return diff.a;
        case 3u: return spec.a;
        case 4u: return tfac.a;
        case 5u: return t0.a;
        case 6u: return t1.a;
        case 7u: return t2.a;
        default: return 0.0;
    }
}

void main()
{
    uint tcl_en       = ubo.flags.x;
    uint se_cntl      = ubo.flags.y;
    uint se_coord_fmt = ubo.flags.z;
    uint pp_cntl      = ubo.flags.w;
    uint pp_misc      = ubo.pp_regs.x;

    vec4 t[3];
    t[0] = vec4(1.0);
    t[1] = vec4(1.0);
    t[2] = vec4(1.0);

    for (int u = 0; u < 3; u++) {
        if ((pp_cntl & (1u << (4u + uint(u)))) == 0u)
            continue;
        uint fmt   = ubo.txformat[u];
        uint route = (fmt >> 24u) & 3u;
        vec4 tc    = (route == 0u) ? v_tc0 : ((route == 1u) ? v_tc1 : v_tc2);
        vec2 uv    = tc.xy;
        if (((fmt & (1u << 31u)) != 0u) && abs(tc.z) > 1e-6)
            uv = tc.xy / tc.z;
        vec4 td = ubo.tex_dims[u];
        if ((tcl_en == 0u) && ((se_coord_fmt & (1u << (8u + route))) != 0u)) {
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
        vec4 s = texture(u_tex[u], uv);
        if ((fmt & (1u << 6u)) == 0u)
            s.a = 1.0;
        t[u] = s;
    }

    vec4 diff = v_diffuse;
    if ((se_cntl & (3u << 8u)) == 0u)
        diff.rgb = unpack_bgra8(ubo.pp_regs.z).rgb;
    if ((se_cntl & (3u << 10u)) == 0u)
        diff.a = unpack_bgra8(ubo.pp_regs.z).a;

    vec4 cur = diff;

    for (int s = 0; s < 3; s++) {
        if ((pp_cntl & (1u << (12u + uint(s)))) == 0u)
            continue;

        uint cb   = ubo.txcblend[s];
        uint ab   = ubo.txablend[s];
        vec4 tfac = ubo.tfactor[s];

        /* Color combiner */
        vec3 ca = fetch_color_arg((cb >>  0u) & 31u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);
        vec3 cbv= fetch_color_arg((cb >>  5u) & 31u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);
        vec3 cc = fetch_color_arg((cb >> 10u) & 31u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);

        if ((cb & (1u << 15u)) != 0u) ca  = vec3(1.0) - ca;
        if ((cb & (1u << 16u)) != 0u) cbv = vec3(1.0) - cbv;
        if ((cb & (1u << 17u)) != 0u) cc  = vec3(1.0) - cc;

        uint cop = (cb >> 18u) & 7u;
        vec3 cres;
        if (cop == 0u) {
            cres = ca * cbv + cc;
        } else if (cop == 1u) {
            cres = ca * cbv - cc;
        } else if (cop == 2u) {
            cres = ca * cbv + cc - vec3(0.5);
        } else if (cop == 3u) {
            cres = ca * cc + cbv * (vec3(1.0) - cc);
        } else if (cop == 4u) {
            float d = dot(2.0 * (ca - vec3(0.5)), 2.0 * (cbv - vec3(0.5)));
            cres = vec3(d);
        } else {
            cres = ca * cbv + cc;
        }

        uint cscale = (cb >> 21u) & 3u;
        if (cscale == 1u)      cres *= 2.0;
        else if (cscale == 2u) cres *= 4.0;
        if ((cb & (1u << 23u)) != 0u)
            cres = clamp(cres, 0.0, 1.0);

        /* Alpha combiner */
        float aa  = fetch_alpha_arg((ab >> 0u) & 15u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);
        float abv = fetch_alpha_arg((ab >> 4u) & 15u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);
        float ac  = fetch_alpha_arg((ab >> 8u) & 15u, cur, diff, v_spec, tfac, t[0], t[1], t[2]);

        if ((ab & (1u << 15u)) != 0u) aa  = 1.0 - aa;
        if ((ab & (1u << 16u)) != 0u) abv = 1.0 - abv;
        if ((ab & (1u << 17u)) != 0u) ac  = 1.0 - ac;

        uint  aop = (ab >> 18u) & 7u;
        float ares;
        if (cop == 4u && (ab & (1u << 9u)) == 0u) {
            ares = cres.r;
        } else if (aop == 0u) {
            ares = aa * abv + ac;
        } else if (aop == 1u) {
            ares = aa * abv - ac;
        } else if (aop == 2u) {
            ares = aa * abv + ac - 0.5;
        } else if (aop == 3u) {
            ares = aa * ac + abv * (1.0 - ac);
        } else {
            ares = aa * abv + ac;
        }

        uint ascale = (ab >> 21u) & 3u;
        if (ascale == 1u)      ares *= 2.0;
        else if (ascale == 2u) ares *= 4.0;
        if ((ab & (1u << 23u)) != 0u)
            ares = clamp(ares, 0.0, 1.0);

        cur = vec4(cres, ares);
        if ((cb & (1u << 24u)) != 0u) t[0] = cur;
        if ((cb & (1u << 25u)) != 0u) t[1] = cur;
        if ((cb & (1u << 26u)) != 0u) t[2] = cur;
    }

    /* Specular add */
    if ((pp_cntl & (1u << 21u)) != 0u) {
        cur.rgb = clamp(cur.rgb + v_spec.rgb, 0.0, 1.0);
    }

    /* Fog blend */
    if ((pp_cntl & (1u << 22u)) != 0u) {
        vec3  fog_clr = unpack_bgra8(ubo.pp_regs.y).rgb;
        uint  fog_src = (ubo.pp_regs.y >> 25u) & 3u;
        bool  fog_tbl = ((ubo.pp_regs.y & (1u << 24u)) != 0u);
        float f;
        if (fog_src == 2u) {
            f = v_diffuse.a;
        } else if (fog_src == 3u || !fog_tbl) {
            f = v_fog;
        } else if (fog_src == 1u) {
            /* RADEON_FOG_TABLE + RADEON_FOG_USE_W */
            float w_eye = (abs(gl_FragCoord.w) > 1e-12) ? (1.0 / gl_FragCoord.w) : 0.0;
            float scale = (abs(ubo.fog_params.x) > 1e-12) ? ubo.fog_params.x : 1.0;
            f = sample_fog_table(w_eye / scale + ubo.fog_params.y);
        } else {
            /* RADEON_FOG_TABLE + RADEON_FOG_USE_DEPTH */
            f = sample_fog_table(gl_FragCoord.z);
        }
        cur.rgb = mix(fog_clr, cur.rgb, clamp(f, 0.0, 1.0));
    }

    /* Alpha test */
    if ((pp_cntl & (1u << 23u)) != 0u) {
        float ref_a = float(pp_misc & 255u) / 255.0;
        uint  aop   = (pp_misc >> 8u) & 7u;
        float a     = clamp(cur.a, 0.0, 1.0);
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

    out_color = clamp(cur, 0.0, 1.0);
}
