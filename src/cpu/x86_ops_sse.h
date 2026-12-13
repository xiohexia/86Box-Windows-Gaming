/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          x86 SSE1 and MMX2 (Pentium III Katmai / Coppermine) instructions.
 *
 *          Copyright 2026 86Box contributors.
 */
#include <math.h>
#include <string.h>
#if defined(__SSE__) || defined(__x86_64__) || defined(_M_X64)
#    include <xmmintrin.h>
#    define SSE_USE_HOST_INTRINSICS 1
#else
#    define SSE_USE_HOST_INTRINSICS 0
#endif

/* ------------------------------------------------------------------ */
/* SSE1 Entry, Memory Access & Exception Helpers                       */
/* ------------------------------------------------------------------ */

#define SSE_ENTER()                                                                  \
    if (!cpu_has_feature(CPU_FEATURE_SSE) || (cr0 & 0x4) || !(cr4 & CR4_OSFXSR)) {   \
        cpu_state.pc = cpu_state.oldpc;                                              \
        x86illegal();                                                                \
        return 1;                                                                    \
    }                                                                                \
    if (cr0 & 0x8) {                                                                 \
        x86_int(7);                                                                  \
        return 1;                                                                    \
    }

#define SSE_MMX_ENTER()                                                              \
    if (!cpu_has_feature(CPU_FEATURE_SSE) || (cr0 & 0x4) || !(cr4 & CR4_OSFXSR)) {   \
        cpu_state.pc = cpu_state.oldpc;                                              \
        x86illegal();                                                                \
        return 1;                                                                    \
    }                                                                                \
    if (cr0 & 0x8) {                                                                 \
        x86_int(7);                                                                  \
        return 1;                                                                    \
    }                                                                                \
    if (fpu_softfloat) {                                                             \
        FPU_check_pending_exceptions();                                              \
    } else if (x87_legacy_pending())                                                 \
        return 1;                                                                    \
    if ((cpu_state.TOP & 7) || !cpu_state.ismmx)                                     \
        CPU_BLOCK_END();                                                             \
    x87_set_mmx()

#define MMX2_ENTER()                                                                 \
    if (!cpu_has_feature(CPU_FEATURE_SSE)) {                                         \
        cpu_state.pc = cpu_state.oldpc;                                              \
        x86illegal();                                                                \
        return 1;                                                                    \
    }                                                                                \
    MMX_ENTER()

#define SSE_GETSRC_128_ALIGNED(dst)                                                  \
    if (cpu_mod == 3) {                                                              \
        (dst) = cpu_state.XMM[cpu_rm];                                               \
        CLOCK_CYCLES(1);                                                             \
    } else {                                                                         \
        if (cpu_state.eaaddr & 0xf) {                                                \
            x86gpf(NULL, 0);                                                         \
            return 1;                                                                \
        }                                                                            \
        SEG_CHECK_READ(cpu_state.ea_seg);                                            \
        CHECK_READ_EA(16);                                                           \
        (dst).q[0] = readmemq(easeg, cpu_state.eaaddr);                              \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        (dst).q[1] = readmemq(easeg, cpu_state.eaaddr + 8);                          \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        CLOCK_CYCLES(2);                                                             \
    }

#define SSE_GETSRC_128_UNALIGNED(dst)                                                \
    if (cpu_mod == 3) {                                                              \
        (dst) = cpu_state.XMM[cpu_rm];                                               \
        CLOCK_CYCLES(1);                                                             \
    } else {                                                                         \
        SEG_CHECK_READ(cpu_state.ea_seg);                                            \
        CHECK_READ_EA(16);                                                           \
        PROBE_READ_EA(16);                                                           \
        (dst).q[0] = readmemq(easeg, cpu_state.eaaddr);                              \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        (dst).q[1] = readmemq(easeg, cpu_state.eaaddr + 8);                          \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        CLOCK_CYCLES(2);                                                             \
    }

#define SSE_GETSRC_64(dst)                                                           \
    if (cpu_mod == 3) {                                                              \
        (dst).q[0] = cpu_state.XMM[cpu_rm].q[0];                                     \
        CLOCK_CYCLES(1);                                                             \
    } else {                                                                         \
        SEG_CHECK_READ(cpu_state.ea_seg);                                            \
        CHECK_READ_EA(8);                                                            \
        (dst).q[0] = readmemq(easeg, cpu_state.eaaddr);                              \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        CLOCK_CYCLES(2);                                                             \
    }

#define SSE_GETSRC_32(dst)                                                           \
    if (cpu_mod == 3) {                                                              \
        (dst).l[0] = cpu_state.XMM[cpu_rm].l[0];                                     \
        CLOCK_CYCLES(1);                                                             \
    } else {                                                                         \
        SEG_CHECK_READ(cpu_state.ea_seg);                                            \
        CHECK_READ_EA(4);                                                            \
        (dst).l[0] = readmeml(easeg, cpu_state.eaaddr);                              \
        if (cpu_state.abrt)                                                          \
            return 1;                                                                \
        CLOCK_CYCLES(2);                                                             \
    }

static inline uint32_t
sse_f32_to_u32(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline float
sse_u32_to_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline int
sse_u32_is_nan(uint32_t u)
{
    return (u & 0x7fffffffu) > 0x7f800000u;
}

static inline int
sse_u32_is_snan(uint32_t u)
{
    return sse_u32_is_nan(u) && !(u & 0x00400000u);
}

static inline int
sse_u32_is_denorm(uint32_t u)
{
    return ((u & 0x7f800000u) == 0u) && ((u & 0x007fffffu) != 0u);
}

static inline int
sse_commit_exc(uint32_t exc)
{
    exc &= MXCSR_EXC_MASK;
    if (!exc)
        return 0;
    cpu_state.mxcsr |= exc;
    if (exc & ~((cpu_state.mxcsr >> 7) & MXCSR_EXC_MASK)) {
        if (cr4 & CR4_OSXMMEXCPT) {
            x86_int(19);
        } else {
            cpu_state.pc = cpu_state.oldpc;
            x86illegal();
        }
        return 1;
    }
    return 0;
}

/* Probe both pages of an unaligned 16-byte write so a page fault on the upper
   qword cannot leave the lower qword partially written. */
static inline int
sse_probe_write_16(void)
{
    if (cr0 >> 31) {
        const uint32_t lo = easeg + cpu_state.eaaddr;
        const uint32_t hi = lo + 15u;
        mmutranslatereal(lo, 1);
        if (cpu_state.abrt)
            return 1;
        if ((lo ^ hi) & ~0xfffu) {
            mmutranslatereal(hi, 1);
            if (cpu_state.abrt)
                return 1;
        }
    }
    return 0;
}

#if SSE_USE_HOST_INTRINSICS
#    if defined(__GNUC__) || defined(__clang__)
#        define SSE_FP_BARRIER(v) __asm__ volatile("" : "+x"(v) :: "memory")
#    else
static inline __m128
sse_fp_barrier_msvc(__m128 v)
{
    volatile __m128 tmp = v;
    return tmp;
}
#        define SSE_FP_BARRIER(v) do { (v) = sse_fp_barrier_msvc(v); } while (0)
#    endif

static inline uint32_t
sse_host_begin_fp(void)
{
    uint32_t saved = _mm_getcsr();
    /* Apply guest RC (bits 13..14) and FTZ (bit 15), mask all host traps (bits 7..12),
       clear sticky flags (bits 0..5). */
    _mm_setcsr((cpu_state.mxcsr & 0x0000e000u) | 0x00001f80u);
    return saved;
}

static inline uint32_t
sse_host_end_fp(uint32_t saved)
{
    uint32_t exc = _mm_getcsr() & MXCSR_EXC_MASK;
    _mm_setcsr(saved);
    return exc;
}
#endif

static inline int32_t
sse_cvt_f32_to_i32(float x, int trunc, uint32_t *exc)
{
    uint32_t ux = sse_f32_to_u32(x);
    if (sse_u32_is_nan(ux) || ((ux & 0x7fffffffu) == 0x7f800000u)) {
        *exc |= MXCSR_IE;
        return (int32_t) 0x80000000u;
    }
    double d = (double) x;
    double r;
    if (trunc) {
        r = (d >= 0.0) ? floor(d) : ceil(d);
    } else {
        switch ((cpu_state.mxcsr >> MXCSR_RC_SHIFT) & 3u) {
            case MXCSR_RC_NEAR: {
                double f = floor(d);
                double diff = d - f;
                if (diff > 0.5)
                    r = f + 1.0;
                else if (diff < 0.5)
                    r = f;
                else
                    r = (fmod(f, 2.0) == 0.0) ? f : (f + 1.0);
                break;
            }
            case MXCSR_RC_DOWN:
                r = floor(d);
                break;
            case MXCSR_RC_UP:
                r = ceil(d);
                break;
            default: /* MXCSR_RC_ZERO */
                r = (d >= 0.0) ? floor(d) : ceil(d);
                break;
        }
    }
    if (r < -2147483648.0 || r > 2147483647.0) {
        *exc |= MXCSR_IE;
        return (int32_t) 0x80000000u;
    }
    if (r != d)
        *exc |= MXCSR_PE;
    return (int32_t) r;
}

static inline float
sse_cvt_i32_to_f32(int32_t v, uint32_t *exc)
{
#if SSE_USE_HOST_INTRINSICS
    uint32_t saved = sse_host_begin_fp();
    __m128   z     = _mm_setzero_ps();
    SSE_FP_BARRIER(z);
    __m128   r     = _mm_cvt_si2ss(z, v);
    SSE_FP_BARRIER(r);
    *exc |= sse_host_end_fp(saved);
    return _mm_cvtss_f32(r);
#else
    float f = (float) v;
    if ((double) f != (double) v)
        *exc |= MXCSR_PE;
    return f;
#endif
}

static inline uint32_t
sse_cmp_f32(float a, float b, uint8_t pred, uint32_t *exc)
{
    uint32_t ua = sse_f32_to_u32(a);
    uint32_t ub = sse_f32_to_u32(b);
    int      unord = sse_u32_is_nan(ua) || sse_u32_is_nan(ub);

    pred &= 7u;
    if (unord) {
        if (sse_u32_is_snan(ua) || sse_u32_is_snan(ub)
            || pred == 1u || pred == 2u || pred == 5u || pred == 6u)
            *exc |= MXCSR_IE;
    } else if (sse_u32_is_denorm(ua) || sse_u32_is_denorm(ub)) {
        *exc |= MXCSR_DE;
    }

    int res = 0;
    switch (pred) {
        case 0u: res = !unord && (a == b); break;
        case 1u: res = !unord && (a < b);  break;
        case 2u: res = !unord && (a <= b); break;
        case 3u: res = unord;              break;
        case 4u: res = unord || (a != b);  break;
        case 5u: res = unord || !(a < b);  break;
        case 6u: res = unord || !(a <= b); break;
        case 7u: res = !unord;             break;
    }
    return res ? 0xffffffffu : 0u;
}

static inline int
sse_do_comiss(float a, float b, int is_comiss)
{
    uint32_t ua  = sse_f32_to_u32(a);
    uint32_t ub  = sse_f32_to_u32(b);
    uint32_t exc = 0u;
    int      unord = sse_u32_is_nan(ua) || sse_u32_is_nan(ub);

    if (unord) {
        if (is_comiss || sse_u32_is_snan(ua) || sse_u32_is_snan(ub))
            exc |= MXCSR_IE;
    } else if (sse_u32_is_denorm(ua) || sse_u32_is_denorm(ub)) {
        exc |= MXCSR_DE;
    }

    if (sse_commit_exc(exc))
        return 1;

    flags_rebuild();
    cpu_state.flags &= ~(V_FLAG | N_FLAG | A_FLAG | Z_FLAG | P_FLAG | C_FLAG);
    if (unord)
        cpu_state.flags |= (Z_FLAG | P_FLAG | C_FLAG);
    else if (a == b)
        cpu_state.flags |= Z_FLAG;
    else if (a < b)
        cpu_state.flags |= C_FLAG;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Packed Single-Precision Data Movement (0F 10..17, 28, 29, 2B, 50)   */
/* ------------------------------------------------------------------ */

#define SSE_DEF_A16_A32(name, body)                                                  \
    static int op##name##_a16(uint32_t fetchdat)                                     \
    {                                                                                \
        SSE_ENTER();                                                                 \
        fetch_ea_16(fetchdat);                                                       \
        body                                                                         \
    }                                                                                \
    static int op##name##_a32(uint32_t fetchdat)                                     \
    {                                                                                \
        SSE_ENTER();                                                                 \
        fetch_ea_32(fetchdat);                                                       \
        body                                                                         \
    }

SSE_DEF_A16_A32(MOVUPS_xmm_rm, {
    XMM_REG src;
    SSE_GETSRC_128_UNALIGNED(src);
    cpu_state.XMM[cpu_reg] = src;
    return 0;
})

SSE_DEF_A16_A32(MOVUPS_rm_xmm, {
    if (cpu_mod == 3) {
        cpu_state.XMM[cpu_rm] = cpu_state.XMM[cpu_reg];
        CLOCK_CYCLES(1);
    } else {
        SEG_CHECK_WRITE(cpu_state.ea_seg);
        CHECK_WRITE_EA(16);
        if (sse_probe_write_16())
            return 1;
        writememq(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].q[0]);
        if (cpu_state.abrt)
            return 1;
        writememq(easeg, cpu_state.eaaddr + 8, cpu_state.XMM[cpu_reg].q[1]);
        if (cpu_state.abrt)
            return 1;
        CLOCK_CYCLES(2);
    }
    return 0;
})

SSE_DEF_A16_A32(MOVLPS_MOVHLPS, {
    if (cpu_mod == 3) {
        /* MOVHLPS xmm1, xmm2 */
        cpu_state.XMM[cpu_reg].q[0] = cpu_state.XMM[cpu_rm].q[1];
        CLOCK_CYCLES(1);
    } else {
        /* MOVLPS xmm, m64 */
        SEG_CHECK_READ(cpu_state.ea_seg);
        CHECK_READ_EA(8);
        uint64_t v = readmemq(easeg, cpu_state.eaaddr);
        if (cpu_state.abrt)
            return 1;
        cpu_state.XMM[cpu_reg].q[0] = v;
        CLOCK_CYCLES(2);
    }
    return 0;
})

SSE_DEF_A16_A32(MOVLPS_rm_xmm, {
    if (cpu_mod == 3)
        return ILLEGAL(fetchdat);
    SEG_CHECK_WRITE(cpu_state.ea_seg);
    CHECK_WRITE_EA(8);
    writememq(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].q[0]);
    if (cpu_state.abrt)
        return 1;
    CLOCK_CYCLES(2);
    return 0;
})

SSE_DEF_A16_A32(UNPCKLPS, {
    XMM_REG src;
    XMM_REG res;
    SSE_GETSRC_128_ALIGNED(src);
    res.l[0] = cpu_state.XMM[cpu_reg].l[0];
    res.l[1] = src.l[0];
    res.l[2] = cpu_state.XMM[cpu_reg].l[1];
    res.l[3] = src.l[1];
    cpu_state.XMM[cpu_reg] = res;
    return 0;
})

SSE_DEF_A16_A32(UNPCKHPS, {
    XMM_REG src;
    XMM_REG res;
    SSE_GETSRC_128_ALIGNED(src);
    res.l[0] = cpu_state.XMM[cpu_reg].l[2];
    res.l[1] = src.l[2];
    res.l[2] = cpu_state.XMM[cpu_reg].l[3];
    res.l[3] = src.l[3];
    cpu_state.XMM[cpu_reg] = res;
    return 0;
})

SSE_DEF_A16_A32(MOVHPS_MOVLHPS, {
    if (cpu_mod == 3) {
        /* MOVLHPS xmm1, xmm2 */
        cpu_state.XMM[cpu_reg].q[1] = cpu_state.XMM[cpu_rm].q[0];
        CLOCK_CYCLES(1);
    } else {
        /* MOVHPS xmm, m64 */
        SEG_CHECK_READ(cpu_state.ea_seg);
        CHECK_READ_EA(8);
        uint64_t v = readmemq(easeg, cpu_state.eaaddr);
        if (cpu_state.abrt)
            return 1;
        cpu_state.XMM[cpu_reg].q[1] = v;
        CLOCK_CYCLES(2);
    }
    return 0;
})

SSE_DEF_A16_A32(MOVHPS_rm_xmm, {
    if (cpu_mod == 3)
        return ILLEGAL(fetchdat);
    SEG_CHECK_WRITE(cpu_state.ea_seg);
    CHECK_WRITE_EA(8);
    writememq(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].q[1]);
    if (cpu_state.abrt)
        return 1;
    CLOCK_CYCLES(2);
    return 0;
})

SSE_DEF_A16_A32(MOVAPS_xmm_rm, {
    XMM_REG src;
    SSE_GETSRC_128_ALIGNED(src);
    cpu_state.XMM[cpu_reg] = src;
    return 0;
})

SSE_DEF_A16_A32(MOVAPS_rm_xmm, {
    if (cpu_mod == 3) {
        cpu_state.XMM[cpu_rm] = cpu_state.XMM[cpu_reg];
        CLOCK_CYCLES(1);
    } else {
        if (cpu_state.eaaddr & 0xf) {
            x86gpf(NULL, 0);
            return 1;
        }
        SEG_CHECK_WRITE(cpu_state.ea_seg);
        CHECK_WRITE_EA(16);
        writememq(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].q[0]);
        if (cpu_state.abrt)
            return 1;
        writememq(easeg, cpu_state.eaaddr + 8, cpu_state.XMM[cpu_reg].q[1]);
        if (cpu_state.abrt)
            return 1;
        CLOCK_CYCLES(2);
    }
    return 0;
})

SSE_DEF_A16_A32(MOVNTPS, {
    if (cpu_mod == 3)
        return ILLEGAL(fetchdat);
    if (cpu_state.eaaddr & 0xf) {
        x86gpf(NULL, 0);
        return 1;
    }
    SEG_CHECK_WRITE(cpu_state.ea_seg);
    CHECK_WRITE_EA(16);
    writememq(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].q[0]);
    if (cpu_state.abrt)
        return 1;
    writememq(easeg, cpu_state.eaaddr + 8, cpu_state.XMM[cpu_reg].q[1]);
    if (cpu_state.abrt)
        return 1;
    CLOCK_CYCLES(2);
    return 0;
})

SSE_DEF_A16_A32(MOVMSKPS, {
    if (cpu_mod != 3)
        return ILLEGAL(fetchdat);
    const XMM_REG *s = &cpu_state.XMM[cpu_rm];
    uint32_t       m = ((s->l[0] >> 31) & 1u)
                     | (((s->l[1] >> 31) & 1u) << 1)
                     | (((s->l[2] >> 31) & 1u) << 2)
                     | (((s->l[3] >> 31) & 1u) << 3);
    cpu_state.regs[cpu_reg].l = m;
    CLOCK_CYCLES(1);
    return 0;
})

/* ------------------------------------------------------------------ */
/* Scalar Single-Precision Data Movement (F3 0F 10, F3 0F 11)          */
/* ------------------------------------------------------------------ */

SSE_DEF_A16_A32(MOVSS_xmm_rm, {
    if (cpu_mod == 3) {
        cpu_state.XMM[cpu_reg].l[0] = cpu_state.XMM[cpu_rm].l[0];
        CLOCK_CYCLES(1);
    } else {
        SEG_CHECK_READ(cpu_state.ea_seg);
        CHECK_READ_EA(4);
        uint32_t v = readmeml(easeg, cpu_state.eaaddr);
        if (cpu_state.abrt)
            return 1;
        cpu_state.XMM[cpu_reg].l[0] = v;
        cpu_state.XMM[cpu_reg].l[1] = 0u;
        cpu_state.XMM[cpu_reg].l[2] = 0u;
        cpu_state.XMM[cpu_reg].l[3] = 0u;
        CLOCK_CYCLES(2);
    }
    return 0;
})

SSE_DEF_A16_A32(MOVSS_rm_xmm, {
    if (cpu_mod == 3) {
        cpu_state.XMM[cpu_rm].l[0] = cpu_state.XMM[cpu_reg].l[0];
        CLOCK_CYCLES(1);
    } else {
        SEG_CHECK_WRITE(cpu_state.ea_seg);
        CHECK_WRITE_EA(4);
        writememl(easeg, cpu_state.eaaddr, cpu_state.XMM[cpu_reg].l[0]);
        if (cpu_state.abrt)
            return 1;
        CLOCK_CYCLES(2);
    }
    return 0;
})

/* ------------------------------------------------------------------ */
/* Conversions (0F 2A/2C/2D and F3 0F 2A/2C/2D)                        */
/* ------------------------------------------------------------------ */

#define SSE_MMX_DEF_A16_A32(name, body)                                              \
    static int op##name##_a16(uint32_t fetchdat)                                     \
    {                                                                                \
        SSE_MMX_ENTER();                                                             \
        fetch_ea_16(fetchdat);                                                       \
        body                                                                         \
    }                                                                                \
    static int op##name##_a32(uint32_t fetchdat)                                     \
    {                                                                                \
        SSE_MMX_ENTER();                                                             \
        fetch_ea_32(fetchdat);                                                       \
        body                                                                         \
    }

/* Intel SDM Vol. 2A: CVTPI2PS xmm, mm transitions x87 FPU to MMX state,
   but CVTPI2PS xmm, m64 does NOT transition x87 FPU to MMX state (nor does
   it check pending x87 exceptions). */
SSE_DEF_A16_A32(CVTPI2PS, {
    MMX_REG  src;
    uint32_t exc = 0u;
    if (cpu_mod == 3) {
        if (fpu_softfloat) {
            FPU_check_pending_exceptions();
        } else if (x87_legacy_pending())
            return 1;
        if ((cpu_state.TOP & 7) || !cpu_state.ismmx)
            CPU_BLOCK_END();
        x87_set_mmx();
    }
    MMX_GETSRC();
    float r0 = sse_cvt_i32_to_f32(src.sl[0], &exc);
    float r1 = sse_cvt_i32_to_f32(src.sl[1], &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.XMM[cpu_reg].f[0] = r0;
    cpu_state.XMM[cpu_reg].f[1] = r1;
    return 0;
})

SSE_MMX_DEF_A16_A32(CVTTPS2PI, {
    XMM_REG  src;
    uint32_t exc = 0u;
    SSE_GETSRC_64(src);
    int32_t r0 = sse_cvt_f32_to_i32(src.f[0], 1, &exc);
    int32_t r1 = sse_cvt_f32_to_i32(src.f[1], 1, &exc);
    if (sse_commit_exc(exc))
        return 1;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    dst->sl[0]   = r0;
    dst->sl[1]   = r1;
    MMX_SETEXP(cpu_reg);
    return 0;
})

SSE_MMX_DEF_A16_A32(CVTPS2PI, {
    XMM_REG  src;
    uint32_t exc = 0u;
    SSE_GETSRC_64(src);
    int32_t r0 = sse_cvt_f32_to_i32(src.f[0], 0, &exc);
    int32_t r1 = sse_cvt_f32_to_i32(src.f[1], 0, &exc);
    if (sse_commit_exc(exc))
        return 1;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    dst->sl[0]   = r0;
    dst->sl[1]   = r1;
    MMX_SETEXP(cpu_reg);
    return 0;
})

SSE_DEF_A16_A32(CVTSI2SS, {
    int32_t  src;
    uint32_t exc = 0u;
    if (cpu_mod == 3) {
        src = (int32_t) cpu_state.regs[cpu_rm].l;
        CLOCK_CYCLES(1);
    } else {
        SEG_CHECK_READ(cpu_state.ea_seg);
        CHECK_READ_EA(4);
        src = (int32_t) readmeml(easeg, cpu_state.eaaddr);
        if (cpu_state.abrt)
            return 1;
        CLOCK_CYCLES(2);
    }
    float r0 = sse_cvt_i32_to_f32(src, &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.XMM[cpu_reg].f[0] = r0;
    return 0;
})

SSE_DEF_A16_A32(CVTTSS2SI, {
    XMM_REG  src;
    uint32_t exc = 0u;
    SSE_GETSRC_32(src);
    int32_t r0 = sse_cvt_f32_to_i32(src.f[0], 1, &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.regs[cpu_reg].l = (uint32_t) r0;
    return 0;
})

SSE_DEF_A16_A32(CVTSS2SI, {
    XMM_REG  src;
    uint32_t exc = 0u;
    SSE_GETSRC_32(src);
    int32_t r0 = sse_cvt_f32_to_i32(src.f[0], 0, &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.regs[cpu_reg].l = (uint32_t) r0;
    return 0;
})

/* ------------------------------------------------------------------ */
/* Scalar Compare -> EFLAGS (0F 2E UCOMISS, 0F 2F COMISS)              */
/* ------------------------------------------------------------------ */

SSE_DEF_A16_A32(UCOMISS, {
    XMM_REG src;
    SSE_GETSRC_32(src);
    return sse_do_comiss(cpu_state.XMM[cpu_reg].f[0], src.f[0], 0);
})

SSE_DEF_A16_A32(COMISS, {
    XMM_REG src;
    SSE_GETSRC_32(src);
    return sse_do_comiss(cpu_state.XMM[cpu_reg].f[0], src.f[0], 1);
})

/* ------------------------------------------------------------------ */
/* Packed Bitwise Logic (0F 54..57) — never raise FP exceptions        */
/* ------------------------------------------------------------------ */

SSE_DEF_A16_A32(ANDPS, {
    XMM_REG src;
    SSE_GETSRC_128_ALIGNED(src);
    cpu_state.XMM[cpu_reg].q[0] &= src.q[0];
    cpu_state.XMM[cpu_reg].q[1] &= src.q[1];
    return 0;
})

SSE_DEF_A16_A32(ANDNPS, {
    XMM_REG src;
    SSE_GETSRC_128_ALIGNED(src);
    cpu_state.XMM[cpu_reg].q[0] = ~cpu_state.XMM[cpu_reg].q[0] & src.q[0];
    cpu_state.XMM[cpu_reg].q[1] = ~cpu_state.XMM[cpu_reg].q[1] & src.q[1];
    return 0;
})

SSE_DEF_A16_A32(ORPS, {
    XMM_REG src;
    SSE_GETSRC_128_ALIGNED(src);
    cpu_state.XMM[cpu_reg].q[0] |= src.q[0];
    cpu_state.XMM[cpu_reg].q[1] |= src.q[1];
    return 0;
})

SSE_DEF_A16_A32(XORPS, {
    XMM_REG src;
    SSE_GETSRC_128_ALIGNED(src);
    cpu_state.XMM[cpu_reg].q[0] ^= src.q[0];
    cpu_state.XMM[cpu_reg].q[1] ^= src.q[1];
    return 0;
})

/* ------------------------------------------------------------------ */
/* Packed & Scalar Single-Precision Arithmetic (0F 51..5F, F3 0F 51..5F) */
/* ------------------------------------------------------------------ */

#if SSE_USE_HOST_INTRINSICS

#    define SSE_PACKED_BINOP(name, intrinsic)                                        \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG  src;                                                            \
            XMM_REG  res;                                                            \
            SSE_GETSRC_128_ALIGNED(src);                                             \
            uint32_t saved = sse_host_begin_fp();                                    \
            __m128   a     = _mm_load_ps(cpu_state.XMM[cpu_reg].f);                  \
            __m128   b     = _mm_loadu_ps(src.f);                                    \
            SSE_FP_BARRIER(a);                                                       \
            SSE_FP_BARRIER(b);                                                       \
            __m128   r     = intrinsic(a, b);                                        \
            SSE_FP_BARRIER(r);                                                       \
            uint32_t exc   = sse_host_end_fp(saved);                                 \
            _mm_storeu_ps(res.f, r);                                                 \
            if (sse_commit_exc(exc))                                                 \
                return 1;                                                            \
            cpu_state.XMM[cpu_reg] = res;                                            \
            return 0;                                                                \
        })

#    define SSE_PACKED_UNOP(name, intrinsic)                                         \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG  src;                                                            \
            XMM_REG  res;                                                            \
            SSE_GETSRC_128_ALIGNED(src);                                             \
            uint32_t saved = sse_host_begin_fp();                                    \
            __m128   b     = _mm_loadu_ps(src.f);                                    \
            SSE_FP_BARRIER(b);                                                       \
            __m128   r     = intrinsic(b);                                           \
            SSE_FP_BARRIER(r);                                                       \
            uint32_t exc   = sse_host_end_fp(saved);                                 \
            _mm_storeu_ps(res.f, r);                                                 \
            if (sse_commit_exc(exc))                                                 \
                return 1;                                                            \
            cpu_state.XMM[cpu_reg] = res;                                            \
            return 0;                                                                \
        })

#    define SSE_SCALAR_BINOP(name, intrinsic)                                        \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG  src;                                                            \
            SSE_GETSRC_32(src);                                                      \
            uint32_t saved = sse_host_begin_fp();                                    \
            __m128   a     = _mm_set_ss(cpu_state.XMM[cpu_reg].f[0]);                \
            __m128   b     = _mm_set_ss(src.f[0]);                                   \
            SSE_FP_BARRIER(a);                                                       \
            SSE_FP_BARRIER(b);                                                       \
            __m128   r     = intrinsic(a, b);                                        \
            SSE_FP_BARRIER(r);                                                       \
            uint32_t exc   = sse_host_end_fp(saved);                                 \
            float    out   = _mm_cvtss_f32(r);                                       \
            if (sse_commit_exc(exc))                                                 \
                return 1;                                                            \
            cpu_state.XMM[cpu_reg].f[0] = out;                                       \
            return 0;                                                                \
        })

#    define SSE_SCALAR_UNOP(name, intrinsic)                                         \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG  src;                                                            \
            SSE_GETSRC_32(src);                                                      \
            uint32_t saved = sse_host_begin_fp();                                    \
            __m128   b     = _mm_set_ss(src.f[0]);                                   \
            SSE_FP_BARRIER(b);                                                       \
            __m128   r     = intrinsic(b);                                           \
            SSE_FP_BARRIER(r);                                                       \
            uint32_t exc   = sse_host_end_fp(saved);                                 \
            float    out   = _mm_cvtss_f32(r);                                       \
            if (sse_commit_exc(exc))                                                 \
                return 1;                                                            \
            cpu_state.XMM[cpu_reg].f[0] = out;                                       \
            return 0;                                                                \
        })

SSE_PACKED_UNOP(SQRTPS, _mm_sqrt_ps)
SSE_PACKED_UNOP(RSQRTPS, _mm_rsqrt_ps)
SSE_PACKED_UNOP(RCPPS, _mm_rcp_ps)
SSE_PACKED_BINOP(ADDPS, _mm_add_ps)
SSE_PACKED_BINOP(MULPS, _mm_mul_ps)
SSE_PACKED_BINOP(SUBPS, _mm_sub_ps)
SSE_PACKED_BINOP(MINPS, _mm_min_ps)
SSE_PACKED_BINOP(DIVPS, _mm_div_ps)
SSE_PACKED_BINOP(MAXPS, _mm_max_ps)

SSE_SCALAR_UNOP(SQRTSS, _mm_sqrt_ss)
SSE_SCALAR_UNOP(RSQRTSS, _mm_rsqrt_ss)
SSE_SCALAR_UNOP(RCPSS, _mm_rcp_ss)
SSE_SCALAR_BINOP(ADDSS, _mm_add_ss)
SSE_SCALAR_BINOP(MULSS, _mm_mul_ss)
SSE_SCALAR_BINOP(SUBSS, _mm_sub_ss)
SSE_SCALAR_BINOP(MINSS, _mm_min_ss)
SSE_SCALAR_BINOP(DIVSS, _mm_div_ss)
SSE_SCALAR_BINOP(MAXSS, _mm_max_ss)

#else /* Portable C11 fallback for non-x86 hosts */

static inline float sse_c_sqrt(float x)  { return sqrtf(x); }
static inline float sse_c_rsqrt(float x) { return 1.0f / sqrtf(x); }
static inline float sse_c_rcp(float x)   { return 1.0f / x; }
static inline float sse_c_add(float a, float b) { return a + b; }
static inline float sse_c_mul(float a, float b) { return a * b; }
static inline float sse_c_sub(float a, float b) { return a - b; }
static inline float sse_c_div(float a, float b) { return a / b; }
static inline float sse_c_min(float a, float b) { return (a < b) ? a : b; }
static inline float sse_c_max(float a, float b) { return (a > b) ? a : b; }

#    define SSE_PACKED_BINOP(name, fn)                                               \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG src;                                                             \
            SSE_GETSRC_128_ALIGNED(src);                                             \
            for (int i = 0; i < 4; i++)                                              \
                cpu_state.XMM[cpu_reg].f[i] = fn(cpu_state.XMM[cpu_reg].f[i], src.f[i]); \
            return 0;                                                                \
        })

#    define SSE_PACKED_UNOP(name, fn)                                                \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG src;                                                             \
            SSE_GETSRC_128_ALIGNED(src);                                             \
            for (int i = 0; i < 4; i++)                                              \
                cpu_state.XMM[cpu_reg].f[i] = fn(src.f[i]);                          \
            return 0;                                                                \
        })

#    define SSE_SCALAR_BINOP(name, fn)                                               \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG src;                                                             \
            SSE_GETSRC_32(src);                                                      \
            cpu_state.XMM[cpu_reg].f[0] = fn(cpu_state.XMM[cpu_reg].f[0], src.f[0]); \
            return 0;                                                                \
        })

#    define SSE_SCALAR_UNOP(name, fn)                                                \
        SSE_DEF_A16_A32(name, {                                                      \
            XMM_REG src;                                                             \
            SSE_GETSRC_32(src);                                                      \
            cpu_state.XMM[cpu_reg].f[0] = fn(src.f[0]);                              \
            return 0;                                                                \
        })

SSE_PACKED_UNOP(SQRTPS, sse_c_sqrt)
SSE_PACKED_UNOP(RSQRTPS, sse_c_rsqrt)
SSE_PACKED_UNOP(RCPPS, sse_c_rcp)
SSE_PACKED_BINOP(ADDPS, sse_c_add)
SSE_PACKED_BINOP(MULPS, sse_c_mul)
SSE_PACKED_BINOP(SUBPS, sse_c_sub)
SSE_PACKED_BINOP(MINPS, sse_c_min)
SSE_PACKED_BINOP(DIVPS, sse_c_div)
SSE_PACKED_BINOP(MAXPS, sse_c_max)

SSE_SCALAR_UNOP(SQRTSS, sse_c_sqrt)
SSE_SCALAR_UNOP(RSQRTSS, sse_c_rsqrt)
SSE_SCALAR_UNOP(RCPSS, sse_c_rcp)
SSE_SCALAR_BINOP(ADDSS, sse_c_add)
SSE_SCALAR_BINOP(MULSS, sse_c_mul)
SSE_SCALAR_BINOP(SUBSS, sse_c_sub)
SSE_SCALAR_BINOP(MINSS, sse_c_min)
SSE_SCALAR_BINOP(DIVSS, sse_c_div)
SSE_SCALAR_BINOP(MAXSS, sse_c_max)

#endif

/* ------------------------------------------------------------------ */
/* Compare & Shuffle (0F C2 CMPPS, F3 0F C2 CMPSS, 0F C6 SHUFPS)       */
/* ------------------------------------------------------------------ */

SSE_DEF_A16_A32(CMPPS, {
    XMM_REG  src;
    XMM_REG  res;
    uint32_t exc = 0u;
    uint8_t  imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    SSE_GETSRC_128_ALIGNED(src);
    for (int i = 0; i < 4; i++)
        res.l[i] = sse_cmp_f32(cpu_state.XMM[cpu_reg].f[i], src.f[i], imm, &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.XMM[cpu_reg] = res;
    return 0;
})

SSE_DEF_A16_A32(CMPSS, {
    XMM_REG  src;
    uint32_t exc = 0u;
    uint8_t  imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    SSE_GETSRC_32(src);
    uint32_t r0 = sse_cmp_f32(cpu_state.XMM[cpu_reg].f[0], src.f[0], imm, &exc);
    if (sse_commit_exc(exc))
        return 1;
    cpu_state.XMM[cpu_reg].l[0] = r0;
    return 0;
})

SSE_DEF_A16_A32(SHUFPS, {
    XMM_REG src;
    XMM_REG res;
    uint8_t imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    SSE_GETSRC_128_ALIGNED(src);
    res.l[0] = cpu_state.XMM[cpu_reg].l[imm & 3u];
    res.l[1] = cpu_state.XMM[cpu_reg].l[(imm >> 2) & 3u];
    res.l[2] = src.l[(imm >> 4) & 3u];
    res.l[3] = src.l[(imm >> 6) & 3u];
    cpu_state.XMM[cpu_reg] = res;
    return 0;
})

/* ------------------------------------------------------------------ */
/* SSE1 Integer / MMX2 Extensions                                      */
/* (0F 70, C4, C5, D7, DA, DE, E0, E3, E4, E7, EA, EE, F6, F7)         */
/* ------------------------------------------------------------------ */

#define MMX2_DEF_A16_A32(name, body)                                                 \
    static int op##name##_a16(uint32_t fetchdat)                                     \
    {                                                                                \
        MMX2_ENTER();                                                                \
        fetch_ea_16(fetchdat);                                                       \
        body                                                                         \
    }                                                                                \
    static int op##name##_a32(uint32_t fetchdat)                                     \
    {                                                                                \
        MMX2_ENTER();                                                                \
        fetch_ea_32(fetchdat);                                                       \
        body                                                                         \
    }

MMX2_DEF_A16_A32(PSHUFW, {
    MMX_REG src;
    MMX_REG res;
    uint8_t imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    MMX_GETSRC();
    res.w[0] = src.w[imm & 3u];
    res.w[1] = src.w[(imm >> 2) & 3u];
    res.w[2] = src.w[(imm >> 4) & 3u];
    res.w[3] = src.w[(imm >> 6) & 3u];
    *MMX_GETREGP(cpu_reg) = res;
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PINSRW, {
    uint16_t val;
    uint8_t  imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    if (cpu_mod == 3) {
        val = cpu_state.regs[cpu_rm].w;
        CLOCK_CYCLES(1);
    } else {
        SEG_CHECK_READ(cpu_state.ea_seg);
        CHECK_READ_EA(2);
        val = readmemw(easeg, cpu_state.eaaddr);
        if (cpu_state.abrt)
            return 1;
        CLOCK_CYCLES(2);
    }
    MMX_GETREGP(cpu_reg)->w[imm & 3u] = val;
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PEXTRW, {
    if (cpu_mod != 3)
        return ILLEGAL(fetchdat);
    uint8_t imm = getbyte();
    if (cpu_state.abrt)
        return 1;
    cpu_state.regs[cpu_reg].l = (uint32_t) MMX_GETREGP(cpu_rm)->w[imm & 3u];
    CLOCK_CYCLES(1);
    return 0;
})

MMX2_DEF_A16_A32(PMOVMSKB, {
    if (cpu_mod != 3)
        return ILLEGAL(fetchdat);
    MMX_REG  s = MMX_GETREG(cpu_rm);
    uint32_t m = 0u;
    for (int i = 0; i < 8; i++)
        m |= ((uint32_t) (s.b[i] >> 7)) << i;
    cpu_state.regs[cpu_reg].l = m;
    CLOCK_CYCLES(1);
    return 0;
})

MMX2_DEF_A16_A32(PMINUB, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 8; i++)
        dst->b[i] = (dst->b[i] < src.b[i]) ? dst->b[i] : src.b[i];
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PMAXUB, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 8; i++)
        dst->b[i] = (dst->b[i] > src.b[i]) ? dst->b[i] : src.b[i];
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PAVGB, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 8; i++)
        dst->b[i] = (uint8_t) (((uint32_t) dst->b[i] + (uint32_t) src.b[i] + 1u) >> 1);
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PAVGW, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 4; i++)
        dst->w[i] = (uint16_t) (((uint32_t) dst->w[i] + (uint32_t) src.w[i] + 1u) >> 1);
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PMULHUW, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 4; i++)
        dst->w[i] = (uint16_t) (((uint32_t) dst->w[i] * (uint32_t) src.w[i]) >> 16);
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(MOVNTQ, {
    if (cpu_mod == 3)
        return ILLEGAL(fetchdat);
    SEG_CHECK_WRITE(cpu_state.ea_seg);
    CHECK_WRITE_EA(8);
    writememq(easeg, cpu_state.eaaddr, MMX_GETREGP(cpu_reg)->q);
    if (cpu_state.abrt)
        return 1;
    CLOCK_CYCLES(2);
    return 0;
})

MMX2_DEF_A16_A32(PMINSW, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 4; i++)
        dst->sw[i] = (dst->sw[i] < src.sw[i]) ? dst->sw[i] : src.sw[i];
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PMAXSW, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    MMX_GETSRC();
    for (int i = 0; i < 4; i++)
        dst->sw[i] = (dst->sw[i] > src.sw[i]) ? dst->sw[i] : src.sw[i];
    MMX_SETEXP(cpu_reg);
    return 0;
})

MMX2_DEF_A16_A32(PSADBW, {
    MMX_REG  src;
    MMX_REG *dst = MMX_GETREGP(cpu_reg);
    uint16_t sum = 0u;
    MMX_GETSRC();
    for (int i = 0; i < 8; i++) {
        int diff = (int) dst->b[i] - (int) src.b[i];
        sum += (uint16_t) (diff < 0 ? -diff : diff);
    }
    dst->q    = 0ULL;
    dst->w[0] = sum;
    MMX_SETEXP(cpu_reg);
    return 0;
})

static int
opMASKMOVQ_a16(uint32_t fetchdat)
{
    MMX2_ENTER();
    fetch_ea_16(fetchdat);
    if (cpu_mod != 3)
        return ILLEGAL(fetchdat);
    MMX_REG src  = MMX_GETREG(cpu_reg);
    MMX_REG mask = MMX_GETREG(cpu_rm);
    uint32_t base = cpu_state.ea_seg->base;
    uint16_t addr = DI;
    for (int i = 0; i < 8; i++) {
        if (mask.b[i] & 0x80u) {
            uint32_t ea = (uint32_t) ((uint16_t) (addr + (uint16_t) i));
            CHECK_WRITE(cpu_state.ea_seg, ea, ea);
            writememb(base, ea, src.b[i]);
            if (cpu_state.abrt)
                return 1;
        }
    }
    CLOCK_CYCLES(4);
    return 0;
}

static int
opMASKMOVQ_a32(uint32_t fetchdat)
{
    MMX2_ENTER();
    fetch_ea_32(fetchdat);
    if (cpu_mod != 3)
        return ILLEGAL(fetchdat);
    MMX_REG src  = MMX_GETREG(cpu_reg);
    MMX_REG mask = MMX_GETREG(cpu_rm);
    uint32_t base = cpu_state.ea_seg->base;
    uint32_t addr = EDI;
    for (int i = 0; i < 8; i++) {
        if (mask.b[i] & 0x80u) {
            uint32_t ea = addr + (uint32_t) i;
            CHECK_WRITE(cpu_state.ea_seg, ea, ea);
            writememb(base, ea, src.b[i]);
            if (cpu_state.abrt)
                return 1;
        }
    }
    CLOCK_CYCLES(4);
    return 0;
}
