#version 450

/*
 * ATI Radeon R100 (Radeon 7200) -- Vulkan Vertex Shader.
 *
 * Supports both pre-transformed / Setup Engine vertices (TCL bypass / XYZRHW)
 * and full R100 Hardware TCL (modelview/projection/skinning matrices, 8 lights,
 * vertex fog, texcoord generation + texture matrices, and 6 user clip planes).
 */

layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_norm;
layout(location = 2) in vec4 in_diffuse;
layout(location = 3) in vec4 in_spec;
layout(location = 4) in vec4 in_tc0;
layout(location = 5) in vec4 in_tc1;
layout(location = 6) in vec4 in_tc2;
layout(location = 7) in vec4 in_weights;

layout(location = 0) out vec4 v_diffuse;
layout(location = 1) out vec4 v_spec;
layout(location = 2) out vec4 v_tc0;
layout(location = 3) out vec4 v_tc1;
layout(location = 4) out vec4 v_tc2;
layout(location = 5) out float v_fog;

out gl_PerVertex {
    vec4  gl_Position;
    float gl_PointSize;
    float gl_ClipDistance[6];
};

layout(set = 0, binding = 0, std140) uniform RadeonUBO {
    vec4  rt_size;         /* rt_w, rt_h, 1/rt_w, 1/rt_h */
    vec4  vport_scale;     /* xscale, yscale, zscale, point_size */
    vec4  vport_offset;    /* xoffset, yoffset, zoffset, 0 */
    uvec4 flags;           /* x=tcl_en, y=se_cntl, z=se_coord_fmt, w=pp_cntl */
    uvec4 pp_regs;         /* x=pp_misc, y=pp_fog_color, z=re_solid_color, w=tcl_output_vtx_sel */
    uvec4 tcl_ctl;         /* x=mat_sel0, y=mat_sel1, z=ucp_vert_blend_ctl, w=tex_proc_ctl */
    uvec4 tcl_light_ctl;   /* x=light_model_ctl, y=per_light_0, z=per_light_1, w=per_light_2 */
    uvec4 tcl_light_ctl2;  /* x=per_light_3, y=blend_wgt_cnt, z=has_normal, w=has_diffuse */
    uvec4 txcblend;        /* cblend 0..2, pad */
    uvec4 txablend;        /* ablend 0..2, pad */
    uvec4 txformat;        /* fmt 0..2, pad */
    vec4  tfactor[3];
    vec4  tex_dims[3];     /* w, h, 1/w, 1/h */
    vec4  mat_emissive;
    vec4  mat_ambient;
    vec4  mat_diffuse;
    vec4  mat_specular;    /* w = shininess */
    vec4  tcl_vec[128];
    vec4  tcl_scl[16];
    vec4  fog_params;      /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uvec4 fog_table[16];   /* 256 x uint8_t hardware fog lookup table */
} ubo;

float get_scl(uint idx)
{
    return ubo.tcl_scl[(idx >> 2u) & 15u][idx & 3u];
}

vec4 mul_mat_base(uint base, vec4 v)
{
    return vec4(
        dot(ubo.tcl_vec[base + 0u], v),
        dot(ubo.tcl_vec[base + 1u], v),
        dot(ubo.tcl_vec[base + 2u], v),
        dot(ubo.tcl_vec[base + 3u], v)
    );
}

vec4 mul_mat(uint mat_idx, vec4 v)
{
    return mul_mat_base((mat_idx & 15u) * 4u, v);
}

vec3 mul_mat3_norm(uint mat_idx, vec3 n)
{
    uint base = (mat_idx & 15u) * 4u;
    return vec3(
        dot(ubo.tcl_vec[base + 0u].xyz, n),
        dot(ubo.tcl_vec[base + 1u].xyz, n),
        dot(ubo.tcl_vec[base + 2u].xyz, n)
    );
}

vec4 get_in_tc(uint idx)
{
    if (idx == 0u) return in_tc0;
    if (idx == 1u) return in_tc1;
    return in_tc2;
}

vec4 get_lm_source(uint src, vec4 mat_val)
{
    if (src == 2u) return in_diffuse;
    if (src == 3u) return in_spec;
    return mat_val;
}

uint get_per_light_ctl(uint l)
{
    uint word;
    if (l < 2u)      word = ubo.tcl_light_ctl.y;
    else if (l < 4u) word = ubo.tcl_light_ctl.z;
    else if (l < 6u) word = ubo.tcl_light_ctl.w;
    else             word = ubo.tcl_light_ctl2.x;
    return ((l & 1u) != 0u) ? (word >> 16u) : (word & 0xffffu);
}

void main()
{
    uint tcl_en       = ubo.flags.x;
    uint se_cntl      = ubo.flags.y;
    uint se_coord_fmt = ubo.flags.z;
    uint out_sel      = ubo.pp_regs.w;

    gl_PointSize = max(ubo.vport_scale.w, 1.0);

    if (tcl_en == 0u) {
        /* Pre-transformed / Setup Engine vertex path (XYZRHW / 2D-in-3D) */
        float w_clip;
        float rhw;
        if ((se_coord_fmt & (1u << 16u)) != 0u) {
            w_clip = (abs(in_pos.w) > 1e-12) ? in_pos.w : 1.0;
            rhw    = 1.0 / w_clip;
        } else {
            rhw    = (abs(in_pos.w) > 1e-12) ? in_pos.w : 1.0;
            w_clip = 1.0 / rhw;
        }

        float sx = in_pos.x;
        float sy = in_pos.y;
        float sz = in_pos.z;
        if ((se_coord_fmt & 1u) == 0u) {
            sx *= rhw;
            sy *= rhw;
        }
        if ((se_coord_fmt & 2u) == 0u) {
            sz *= rhw;
        }
        if ((se_cntl & (1u << 24u)) != 0u) {
            sx = sx * ubo.vport_scale.x + ubo.vport_offset.x;
            sy = sy * ubo.vport_scale.y + ubo.vport_offset.y;
        }
        if ((se_cntl & (1u << 25u)) != 0u) {
            sz = sz * ubo.vport_scale.z + ubo.vport_offset.z;
        }

        float ndc_x = sx * ubo.rt_size.z * 2.0 - 1.0;
        float ndc_y = sy * ubo.rt_size.w * 2.0 - 1.0;

        /* Preserve W_clip so Vulkan performs perspective-correct interpolation. */
        float w_out = (w_clip > 1e-6) ? w_clip : 1.0;
        gl_Position = vec4(ndc_x * w_out, ndc_y * w_out, sz * w_out, w_out);

        vec4 tc[3];
        tc[0] = in_tc0;
        tc[1] = in_tc1;
        tc[2] = in_tc2;
        for (int u = 0; u < 3; u++) {
            if ((se_coord_fmt & (1u << (17u + uint(u) * 2u))) != 0u)
                tc[u].xy *= w_out;
            if ((se_coord_fmt & (1u << (8u + uint(u)))) != 0u)
                tc[u].xy *= ubo.tex_dims[u].zw;
        }

        v_tc0     = tc[0];
        v_tc1     = tc[1];
        v_tc2     = tc[2];
        v_diffuse = in_diffuse;
        v_spec    = in_spec;
        v_fog     = in_spec.a;
        for (int i = 0; i < 6; i++)
            gl_ClipDistance[i] = 1.0;
        return;
    }

    /* Hardware TCL Path */
    uint mat_sel0  = ubo.tcl_ctl.x;
    uint mat_sel1  = ubo.tcl_ctl.y;
    uint ucp_blend = ubo.tcl_ctl.z;
    uint tex_proc  = ubo.tcl_ctl.w;
    uint lm        = ubo.tcl_light_ctl.x;

    vec4 obj_pos = vec4(in_pos.xyz, ((ucp_blend & (1u << 31u)) != 0u) ? 1.0 : in_pos.w);
    vec4 eye_pos;
    vec4 clip_pos;
    vec3 eye_norm = vec3(0.0, 0.0, 1.0);

    uint blend_cnt = (ucp_blend >> 12u) & 7u;
    if (((ucp_blend & (1u << 16u)) != 0u) && blend_cnt > 0u) {
        float w[4];
        w[0] = in_weights.x;
        w[1] = in_weights.y;
        w[2] = in_weights.z;
        w[3] = in_weights.w;
        uint n_mats = min(blend_cnt + 1u, 4u);
        if ((ucp_blend & (1u << 22u)) != 0u) {
            float sum = 0.0;
            for (uint i = 0u; i + 1u < n_mats; i++)
                sum += w[i];
            w[n_mats - 1u] = 1.0 - sum;
        }
        eye_pos  = vec4(0.0);
        eye_norm = vec3(0.0);
        for (uint i = 0u; i < n_mats; i++) {
            uint mv_idx = (mat_sel0 >> (i * 4u)) & 15u;
            uint it_idx = (mat_sel0 >> (16u + i * 4u)) & 15u;
            eye_pos  += w[i] * mul_mat(mv_idx, obj_pos);
            eye_norm += w[i] * mul_mat3_norm(it_idx, in_norm.xyz);
        }
        clip_pos = mul_mat_base(112u, eye_pos);
    } else {
        uint mv0 = mat_sel0 & 15u;
        uint it0 = (mat_sel0 >> 16u) & 15u;
        uint mp0 = mat_sel1 & 15u;
        eye_pos  = mul_mat(mv0, obj_pos);
        clip_pos = mul_mat(mp0, obj_pos);
        if (dot(clip_pos, clip_pos) == 0.0)
            clip_pos = mul_mat_base(112u, eye_pos);
        eye_norm = mul_mat3_norm(it0, in_norm.xyz);
    }

    if (((lm & (1u << 3u)) != 0u || (lm & (1u << 4u)) != 0u) && dot(eye_norm, eye_norm) > 1e-12) {
        eye_norm = normalize(eye_norm);
    }

    /* Homogeneous Viewport -> Vulkan NDC (preserves clip_pos.w for frustum clipping) */
    float ndc_x_w;
    float ndc_y_w;
    if ((se_cntl & (1u << 24u)) != 0u) {
        float sx_w = clip_pos.x * ubo.vport_scale.x + clip_pos.w * ubo.vport_offset.x;
        float sy_w = clip_pos.y * ubo.vport_scale.y + clip_pos.w * ubo.vport_offset.y;
        ndc_x_w    = sx_w * ubo.rt_size.z * 2.0 - clip_pos.w;
        ndc_y_w    = sy_w * ubo.rt_size.w * 2.0 - clip_pos.w;
    } else {
        ndc_x_w = clip_pos.x;
        ndc_y_w = -clip_pos.y;
    }
    float ndc_z_w = ((se_cntl & (1u << 25u)) != 0u)
        ? (clip_pos.z * ubo.vport_scale.z + clip_pos.w * ubo.vport_offset.z)
        : clip_pos.z;

    gl_Position = vec4(ndc_x_w, ndc_y_w, ndc_z_w, clip_pos.w);

    /* User Clip Planes (0..5) */
    vec4 ucp_v = ((ucp_blend & 1u) != 0u) ? clip_pos
               : (((ucp_blend & 2u) != 0u) ? obj_pos : eye_pos);
    for (int i = 0; i < 6; i++) {
        if ((ucp_blend & (1u << (2u + uint(i)))) != 0u)
            gl_ClipDistance[i] = dot(ubo.tcl_vec[116u + uint(i)], ucp_v);
        else
            gl_ClipDistance[i] = 1.0;
    }

    /* Hardware Lighting (up to 8 lights) */
    vec4 out_diff = in_diffuse;
    vec4 out_spec = in_spec;

    if (((lm & 1u) != 0u) && ((out_sel & 2u) != 0u)) {
        uint e_src = (lm >> 16u) & 3u;
        uint a_src = (lm >> 18u) & 3u;
        uint d_src = (lm >> 20u) & 3u;
        uint s_src = (lm >> 22u) & 3u;

        vec4 mat_e = get_lm_source(e_src, ubo.mat_emissive);
        vec4 mat_a = get_lm_source(a_src, ubo.mat_ambient);
        vec4 mat_d = get_lm_source(d_src, ubo.mat_diffuse);
        vec4 mat_s = get_lm_source(s_src, ubo.mat_specular);

        vec3 diff_acc = (e_src == 0u) ? vec3(0.0) : mat_e.rgb;
        diff_acc += (a_src == 0u) ? ubo.tcl_vec[122].rgb : (mat_a.rgb * ubo.tcl_vec[122].rgb);
        vec3 spec_acc = vec3(0.0);

        vec3 N = ((lm & (1u << 1u)) != 0u) ? in_norm.xyz : eye_norm;
        vec3 P = ((lm & (1u << 1u)) != 0u) ? obj_pos.xyz : eye_pos.xyz;
        vec3 V;
        if ((lm & (1u << 2u)) != 0u) {
            V = (dot(P, P) > 1e-12) ? normalize(-P) : vec3(0.0, 0.0, 1.0);
        } else {
            vec3 ev = ubo.tcl_vec[124].xyz;
            V = (dot(ev, ev) > 1e-12) ? normalize(ev) : vec3(0.0, 0.0, -1.0);
        }

        float shin = max(ubo.mat_specular.w, get_scl(60u));

        for (uint l = 0u; l < 8u; l++) {
            uint lctl = get_per_light_ctl(l);
            if ((lctl & 1u) == 0u)
                continue;

            vec3 l_amb    = ubo.tcl_vec[64u + l].rgb;
            vec3 l_dif    = ubo.tcl_vec[72u + l].rgb;
            vec3 l_spc    = ubo.tcl_vec[80u + l].rgb;
            vec4 l_dirpos = ubo.tcl_vec[88u + l];
            vec4 l_hwspot = ubo.tcl_vec[96u + l];
            vec4 l_atten  = ubo.tcl_vec[104u + l];

            vec3  L;
            float atten = 1.0;

            if ((lctl & 8u) != 0u) {
                /* Point or Spot light */
                vec3  delta = l_dirpos.xyz - P;
                float dist  = length(delta);
                L = (dist > 1e-6) ? (delta / dist) : vec3(0.0, 0.0, 1.0);
                float denom = l_atten.x + l_atten.y * dist + l_atten.z * dist * dist;
                atten = (denom > 1e-6) ? (1.0 / denom) : 1.0;

                if ((lctl & 64u) != 0u) {
                    float rcut = get_scl(32u + l);
                    if (rcut > 0.0 && dist > rcut)
                        atten = 0.0;
                }
                if (((lctl & 16u) != 0u) && atten > 0.0) {
                    vec3  sdir = (dot(l_hwspot.xyz, l_hwspot.xyz) > 1e-12) ? normalize(l_hwspot.xyz) : vec3(0.0, 0.0, 1.0);
                    float sdot = dot(-L, sdir);
                    float scut = get_scl(16u + l);
                    if (sdot < scut) {
                        atten = 0.0;
                    } else {
                        float sexp = get_scl(8u + l);
                        atten *= pow(max(sdot, 0.0), max(sexp, 0.0));
                    }
                }
            } else {
                /* Directional light */
                L = (dot(l_dirpos.xyz, l_dirpos.xyz) > 1e-12) ? normalize(l_dirpos.xyz) : vec3(0.0, 0.0, 1.0);
            }

            if ((lctl & 2u) != 0u) {
                diff_acc += atten * ((a_src == 0u) ? l_amb : (mat_a.rgb * l_amb));
            }
            if ((lm & (1u << 9u)) == 0u || ubo.tcl_light_ctl2.z != 0u) {
                float ndotl = max(dot(N, L), 0.0);
                diff_acc += atten * ndotl * ((d_src == 0u) ? l_dif : (mat_d.rgb * l_dif));

                if (((lm & 32u) != 0u) && ((lctl & 4u) != 0u) && ndotl > 0.0) {
                    vec3 H;
                    if (((lctl & 8u) == 0u) && ((lm & 4u) == 0u) && dot(l_hwspot.xyz, l_hwspot.xyz) > 1e-8)
                        H = normalize(l_hwspot.xyz);
                    else
                        H = normalize(L + V);
                    float ndoth = max(dot(N, H), 0.0);
                    float pf    = (shin > 0.0) ? pow(ndoth, shin) : 1.0;
                    spec_acc   += atten * pf * ((s_src == 0u) ? l_spc : (mat_s.rgb * l_spc));
                }
            }
        }

        if ((lm & 64u) != 0u) {
            diff_acc += spec_acc;
            spec_acc  = vec3(0.0);
        }

        float alpha_out = (d_src == 0u) ? ubo.mat_diffuse.a : mat_d.a;
        out_diff = vec4(clamp(diff_acc, 0.0, 1.0), clamp(alpha_out, 0.0, 1.0));
        if ((out_sel & 4u) != 0u)
            out_spec.rgb = clamp(spec_acc, 0.0, 1.0);
    }

    /* Vertex Fog */
    uint  fog_mode = (ucp_blend >> 8u) & 3u;
    float fog_out  = in_spec.a;
    if (fog_mode != 0u) {
        vec4 fp     = ubo.tcl_vec[123];
        bool radial = ((ucp_blend & (1u << 10u)) != 0u);
        if (fog_mode == 3u) {
            /* Linear fog: R100 VS_FOG_PARAM stores fp.z = +/-1/(end-start), fp.y = end/(end-start).
             * R100 HW linear fog feeds unsigned eye distance |eye_pos.z| (or radial length) when
             * fp.z < 0 (used by both Catalyst D3D and Catalyst OpenGL), and signed eye_pos.z when
             * fp.z >= 0 with eye_pos.z < 0 (Mesa OpenGL). */
            float dist = radial ? length(eye_pos.xyz) : abs(eye_pos.z);
            float fz   = (fp.z >= 0.0 && eye_pos.z < 0.0) ? -dist : dist;
            fog_out    = clamp(fz * fp.z + fp.y, 0.0, 1.0);
        } else {
            /* EXP stores fp.z = +/-density; EXP2 pre-squares fp.z = -density^2. */
            float fz = radial ? length(eye_pos.xyz) : abs(eye_pos.z);
            if (fog_mode == 1u)
                fog_out = clamp(exp(-abs(fp.z) * fz), 0.0, 1.0);
            else if (fog_mode == 2u)
                fog_out = clamp(exp(-abs(fp.z) * fz * fz), 0.0, 1.0);
        }
    }

    /* Texcoord Generation & Texture Matrices */
    vec4 out_tc[3];
    for (uint u = 0u; u < 3u; u++) {
        uint route = (out_sel >> (16u + u * 4u)) & 15u;
        if ((route & 8u) != 0u) {
            uint k      = route & 3u;
            uint gen_in = (tex_proc >> (16u + k * 4u)) & 15u;
            vec4 s;
            if (gen_in <= 2u) {
                s = get_in_tc(gen_in);
            } else if (gen_in == 4u) {
                s = obj_pos;
            } else if (gen_in == 5u) {
                s = eye_pos;
            } else if (gen_in == 6u) {
                s = vec4(eye_norm, 1.0);
            } else if (gen_in == 7u) {
                vec3 en = (dot(eye_pos.xyz, eye_pos.xyz) > 1e-12) ? normalize(eye_pos.xyz) : vec3(0.0, 0.0, -1.0);
                s = vec4(reflect(en, eye_norm), 1.0);
            } else if (gen_in == 8u) {
                vec3 en = (dot(eye_pos.xyz, eye_pos.xyz) > 1e-12) ? normalize(eye_pos.xyz) : vec3(0.0, 0.0, -1.0);
                s = vec4(en, 1.0);
            } else {
                s = get_in_tc(u);
            }
            if ((tex_proc & (1u << (4u + k))) != 0u) {
                uint tmat = (mat_sel1 >> (16u + k * 4u)) & 15u;
                s = mul_mat(tmat, s);
            }
            out_tc[u] = s;
        } else {
            out_tc[u] = get_in_tc(min(route & 3u, 2u));
        }
    }

    v_diffuse = out_diff;
    v_spec    = out_spec;
    v_tc0     = out_tc[0];
    v_tc1     = out_tc[1];
    v_tc2     = out_tc[2];
    v_fog     = fog_out;
}
