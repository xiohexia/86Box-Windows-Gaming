#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#define fplog 0
#include <math.h>
#include <float.h>
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__amd64__) || defined(_M_X64))
#    include <immintrin.h>
#endif
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/pic.h>
#include "x86.h"
#include "x86_flags.h"
#include "x86_ops.h"
#include "x86seg_common.h"
#include "x87_sf.h"
#include "x87.h"
#include "386_common.h"
#include "softfloat3e/config.h"
#include "softfloat3e/fpu_trans.h"
#include "softfloat3e/specialize.h"
#include <86box/plat_unused.h>

/* Bit 7 masks interrupts on the 8087 and is reserved on later coprocessors.
   Intel 8087 Numerics Supplement, Fig. S-7; 80C187 datasheet, Fig. 5. */
uint16_t
x87_initial_control_word(void)
{
    if (fpu_type == FPU_8087)
        return 0x03ff;

    return 0x037f;
}

uint32_t x87_pc_off;
uint32_t x87_op_off;
uint16_t x87_pc_seg;
uint16_t x87_op_seg;
uint8_t  x87_sf_written;

#ifdef ENABLE_FPU_X87_LOG
int fpu_x87_do_log = ENABLE_FPU_X87_LOG;

void
fpu_x87_log(const char *fmt, ...)
{
    va_list ap;

    if (fpu_x87_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define fpu_x87_log(fmt, ...)
#endif

uint16_t
x87_gettag(void)
{
    uint16_t ret = 0;

    for (uint8_t c = 0; c < 8; c++) {
        if (!(cpu_state.tag[c] & TAG_VALID))
            ret |= X87_TAG_EMPTY << (c * 2);
        else if (cpu_state.tag[c] & TAG_UINT64)
            ret |= 2 << (c * 2);
        else if (cpu_state.ST[c] == 0.0 && !cpu_state.ismmx)
            ret |= X87_TAG_ZERO << (c * 2);
        else
            ret |= X87_TAG_VALID << (c * 2);
    }

    return ret;
}

void
x87_settag(uint16_t new_tag)
{
    for (uint8_t c = 0; c < 8; c++) {
        int tag = (new_tag >> (c * 2)) & 3;

        /* The tag word loads no register: a denormal one stays denormal,
           tagged empty or not, whatever class the word gives it. This is
           the 80387's rule, FLDENV and FRSTOR reading a tag only as empty
           or nonempty (80387 PRM 1987, p. C-4). The 8087 and the 80287
           honor the loaded tag instead (the same page), which is not
           modeled: x87_gettag() stores a denormal register's tag as zero,
           and honoring that would lose the denormal on an FSTENV and
           FLDENV round trip. */
        const uint8_t denormal = cpu_state.tag[c] & TAG_DENORMAL;

        if (tag == X87_TAG_EMPTY)
            cpu_state.tag[c] = denormal;
        else if (denormal)
            cpu_state.tag[c] = TAG_VALID | TAG_DENORMAL;
        else if (tag == 2)
            cpu_state.tag[c] = TAG_VALID | TAG_UINT64;
        else
            cpu_state.tag[c] = TAG_VALID;
    }
}

static extFloat80_t
FPU_handle_NaN32_Func(extFloat80_t a, int aIsNaN, float32 b32, int bIsNaN, struct softfloat_status_t *status)
{
    int aIsSignalingNaN = extF80_isSignalingNaN(a);
    int bIsSignalingNaN = f32_isSignalingNaN(b32);

    if (aIsSignalingNaN | bIsSignalingNaN)
        softfloat_raiseFlags(status, softfloat_flag_invalid);

    // propagate QNaN to SNaN
    a = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, 0, 0, status);

    if (aIsNaN & !bIsNaN)
        return a;

    // float32 is NaN so conversion will propagate SNaN to QNaN and raise
    // appropriate exception flags
    extFloat80_t b = f32_to_extF80(b32, status);

    if (aIsSignalingNaN) {
        if (bIsSignalingNaN)
            goto returnLargerSignificand;
        return bIsNaN ? b : a;
    } else if (aIsNaN) {
        if (bIsSignalingNaN)
            return a;
returnLargerSignificand:
        if (a.signif < b.signif)
            return b;
        if (b.signif < a.signif)
            return a;
        return (a.signExp < b.signExp) ? a : b;
    } else {
        return b;
    }
}

int
FPU_handle_NaN32(extFloat80_t a, float32 b, extFloat80_t *r, struct softfloat_status_t *status)
{
/*----------------------------------------------------------------------------
| The pattern for a default generated extended double-precision NaN.
*----------------------------------------------------------------------------*/
    const floatx80 floatx80_default_nan =
        packFloatx80(0, floatx80_default_nan_exp, floatx80_default_nan_fraction);

    if (extF80_isUnsupported(a)) {
        softfloat_raiseFlags(status, softfloat_flag_invalid);
        *r = floatx80_default_nan;
        return 1;
    }

    int aIsNaN = extF80_isNaN(a);
    int bIsNaN = f32_isNaN(b);
    if (aIsNaN | bIsNaN) {
        *r = FPU_handle_NaN32_Func(a, aIsNaN, b, bIsNaN, status);
        return 1;
    }
    return 0;
}

static extFloat80_t
FPU_handle_NaN64_Func(extFloat80_t a, int aIsNaN, float64 b64, int bIsNaN, struct softfloat_status_t *status)
{
    int aIsSignalingNaN = extF80_isSignalingNaN(a);
    int bIsSignalingNaN = f64_isSignalingNaN(b64);

    if (aIsSignalingNaN | bIsSignalingNaN)
        softfloat_raiseFlags(status, softfloat_flag_invalid);

    // propagate QNaN to SNaN
    a = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, 0, 0, status);

    if (aIsNaN & !bIsNaN)
        return a;

    // float64 is NaN so conversion will propagate SNaN to QNaN and raise
    // appropriate exception flags
    extFloat80_t b = f64_to_extF80(b64, status);

    if (aIsSignalingNaN) {
        if (bIsSignalingNaN)
            goto returnLargerSignificand;
        return bIsNaN ? b : a;
    } else if (aIsNaN) {
        if (bIsSignalingNaN)
            return a;
returnLargerSignificand:
        if (a.signif < b.signif)
            return b;
        if (b.signif < a.signif)
            return a;
        return (a.signExp < b.signExp) ? a : b;
    } else {
        return b;
    }
}

int
FPU_handle_NaN64(extFloat80_t a, float64 b, extFloat80_t *r, struct softfloat_status_t *status)
{
/*----------------------------------------------------------------------------
| The pattern for a default generated extended double-precision NaN.
*----------------------------------------------------------------------------*/
    const extFloat80_t floatx80_default_nan =
        packFloatx80(0, floatx80_default_nan_exp, floatx80_default_nan_fraction);

    if (extF80_isUnsupported(a)) {
        softfloat_raiseFlags(status, softfloat_flag_invalid);
        *r = floatx80_default_nan;
        return 1;
    }

    int aIsNaN = extF80_isNaN(a);
    int bIsNaN = f64_isNaN(b);
    if (aIsNaN | bIsNaN) {
        *r = FPU_handle_NaN64_Func(a, aIsNaN, b, bIsNaN, status);
        return 1;
    }
    return 0;
}

struct softfloat_status_t
i387cw_to_softfloat_status_word(uint16_t control_word)
{
    struct softfloat_status_t status;
    int                   precision = control_word & FPU_CW_PC;

    switch (precision) {
        case FPU_PR_32_BITS:
            status.extF80_roundingPrecision = 32;
            break;
        case FPU_PR_64_BITS:
            status.extF80_roundingPrecision = 64;
            break;
        case FPU_PR_80_BITS:
            status.extF80_roundingPrecision = 80;
            break;
        default:
            /* With the precision control bits set to 01 "(reserved)", a
               real CPU behaves as if the precision control bits were
               set to 11 "80 bits" */
            status.extF80_roundingPrecision = 80;
            break;
    }

    status.softfloat_exceptionFlags             = 0; // clear exceptions before execution
    status.softfloat_roundingMode               = (control_word & FPU_CW_RC) >> 10;
    status.softfloat_flush_underflow_to_zero    = 0;
    status.softfloat_underflow_when_exact       = (fpu_type == FPU_8087);
    status.softfloat_suppressException          = 0;
    status.softfloat_exceptionMasks             = control_word & FPU_CW_Exceptions_Mask;
    status.softfloat_denormals_are_zeros        = 0;
    return status;
}

int
FPU_status_word_flags_fpu_compare(int float_relation)
{
    switch (float_relation) {
        case softfloat_relation_unordered:
            return (FPU_SW_C0 | FPU_SW_C2 | FPU_SW_C3);

        case softfloat_relation_greater:
            return 0;

        case softfloat_relation_less:
            return FPU_SW_C0;

        case softfloat_relation_equal:
            return FPU_SW_C3;

        default:
            break;
    }

    return (-1); // should never get here
}

void
FPU_write_eflags_fpu_compare(int float_relation)
{
    /* ZF, PF and CF are written, not ORed in, and OF, SF and AF cleared
       (SDM vol. 2, FCOMI/FCOMIP/FUCOMI/FUCOMIP) */
    cpu_state.flags &= ~(Z_FLAG | P_FLAG | C_FLAG | V_FLAG | N_FLAG | A_FLAG);
    switch (float_relation) {
        case softfloat_relation_unordered:
            cpu_state.flags |= (Z_FLAG | P_FLAG | C_FLAG);
            break;

        case softfloat_relation_greater:
            break;

        case softfloat_relation_less:
            cpu_state.flags |= C_FLAG;
            break;

        case softfloat_relation_equal:
            cpu_state.flags |= Z_FLAG;
            break;

        default:
            break;
    }
}

uint32_t sf_jit_guard;

void
sf_jit_guard_update(void)
{
    sf_jit_guard = (fpu_state.swd & FPU_SW_Summary) | fpu_ignne | (cr0 & 0xc);
}

static uint16_t
FPU_exception_record(uint16_t exceptions, int store)
{
    uint16_t status;
    uint16_t unmasked;

    /* Extract only the bits which we use to set the status word */
    exceptions &= FPU_SW_Exceptions_Mask;
    status = fpu_state.swd;

    unmasked = (exceptions & ~fpu_state.cwd) & FPU_CW_Exceptions_Mask;

    // if IE or DZ exception happen nothing else will be reported
    if (exceptions & (FPU_EX_Invalid | FPU_EX_Zero_Div)) {
        unmasked &= (FPU_EX_Invalid | FPU_EX_Zero_Div);
    }

    /* Set summary bits if exception isn't masked */
    if (unmasked) {
        fpu_state.swd |= (FPU_SW_Summary | FPU_SW_Backward);
        sf_jit_guard = 1;
    }

    if (exceptions & FPU_EX_Invalid) {
        // FPU_EX_Invalid cannot come with any other exception but x87 stack fault
        fpu_state.swd |= exceptions;
        if (exceptions & FPU_SW_Stack_Fault) {
            if (!(exceptions & FPU_SW_C1)) {
                /* This bit distinguishes over- from underflow for a stack fault,
                   and roundup from round-down for precision loss. */
                fpu_state.swd &= ~FPU_SW_C1;
            }
        }
        return unmasked;
    }

    if (exceptions & FPU_EX_Zero_Div) {
        fpu_state.swd |= FPU_EX_Zero_Div;
        return unmasked;
    }

    if (exceptions & FPU_EX_Denormal) {
        fpu_state.swd |= FPU_EX_Denormal;
        if (unmasked & FPU_EX_Denormal) {
            return (unmasked & FPU_EX_Denormal);
        }
    }

    /* Set the corresponding exception bits */
    fpu_state.swd |= exceptions;

    if (exceptions & FPU_EX_Precision) {
        if (!(exceptions & FPU_SW_C1)) {
            /* This bit distinguishes over- from underflow for a stack fault,
                 and roundup from round-down for precision loss. */
            fpu_state.swd &= ~FPU_SW_C1;
        }
    }

    // If #P unmasked exception occurred the result still has to be
    // written to the destination.
    unmasked &= ~FPU_EX_Precision;

    if (unmasked & (FPU_EX_Underflow | FPU_EX_Overflow)) {
        // If unmasked over- or underflow occurs and dest is a memory location:
        //   - the TOS and destination operands remain unchanged
        //   - the inexact-result condition is not reported and C1 flag is cleared
        //   - no result is stored in the memory
        // If the destination is in the register stack, adjusted resulting value
        // is stored in the destination operand.
        if (!store)
            unmasked &= ~(FPU_EX_Underflow | FPU_EX_Overflow);
        else {
            fpu_state.swd &= ~FPU_SW_C1;
            if (!(status & FPU_EX_Precision))
                fpu_state.swd &= ~FPU_EX_Precision;
        }
    }
    return unmasked;
}

/* An exception the instruction raised: its flags, ES and B with an
   unmasked one, and FERR# for it as the processor asserts it
   (x87_ferr_raised). A store whose result is still written (its
   exceptions masked, or only precision unmasked) raises it once the write
   is done (FPU_store_done): a faulting write leaves the status as it was. */
uint16_t
FPU_exception_raise(UNUSED(uint32_t fetchdat), uint16_t exceptions, int store)
{
    const int was_es = fpu_state.swd & FPU_SW_Summary;
    uint16_t  raised = (exceptions & FPU_SW_Exceptions_Mask) & ~fpu_state.cwd & FPU_CW_Exceptions_Mask;
    uint16_t  ret;

    if (exceptions & (FPU_EX_Invalid | FPU_EX_Zero_Div))
        raised &= (FPU_EX_Invalid | FPU_EX_Zero_Div);
    x87_ferr_store_hold(0, 0);
    ret = FPU_exception_record(exceptions, store);
    if (raised) {
        if (store && !ret)
            x87_ferr_store_hold(was_es, raised);
        else
            x87_ferr_raised(was_es, raised, x87_op);
    }
    return ret;
}

void
FPU_stack_overflow(uint32_t fetchdat)
{
/*----------------------------------------------------------------------------
| The pattern for a default generated extended double-precision NaN.
*----------------------------------------------------------------------------*/
    const floatx80 floatx80_default_nan =
        packFloatx80(0, floatx80_default_nan_exp, floatx80_default_nan_fraction);

    /* The masked response */
    if (is_IA_masked()) {
        FPU_push();
        FPU_save_regi(floatx80_default_nan, 0);
    }
    FPU_exception(fetchdat, FPU_EX_Stack_Overflow, 0);
}

void
FPU_stack_underflow(uint32_t fetchdat, int stnr, int pop_stack)
{
/*----------------------------------------------------------------------------
| The pattern for a default generated extended double-precision NaN.
*----------------------------------------------------------------------------*/
    const floatx80 floatx80_default_nan =
        packFloatx80(0, floatx80_default_nan_exp, floatx80_default_nan_fraction);

    /* The masked response */
    if (is_IA_masked()) {
        FPU_save_regi(floatx80_default_nan, stnr);
        if (pop_stack)
            FPU_pop();
    }
    FPU_exception(fetchdat, FPU_EX_Stack_Underflow, 0);
}

/* -----------------------------------------------------------
 * Slimmed down version used to compile against a CPU simulator
 * rather than a kernel (ported by Kevin Lawton)
 * ------------------------------------------------------------ */
int
FPU_tagof(const extFloat80_t reg)
{
    int32_t exp = extF80_exp(reg);
    if (exp == 0) {
        if (!extF80_fraction(reg))
            return X87_TAG_ZERO;

        /* The number is a de-normal or pseudodenormal. */
        return X87_TAG_INVALID;
    }

    if (exp == 0x7fff) {
        /* Is an Infinity, a NaN, or an unsupported data type. */
        return X87_TAG_INVALID;
    }

    if (!(reg.signif & BX_CONST64(0x8000000000000000))) {
        /* Unsupported data type. */
        /* Valid numbers have the ms bit set to 1. */
        return X87_TAG_INVALID;
    }

    return X87_TAG_VALID;
}

uint8_t
pack_FPU_TW(uint16_t twd)
{
    uint8_t tag_byte = 0;

    if ((twd & 0x0003) != 0x0003)
        tag_byte |= 0x01;
    if ((twd & 0x000c) != 0x000c)
        tag_byte |= 0x02;
    if ((twd & 0x0030) != 0x0030)
        tag_byte |= 0x04;
    if ((twd & 0x00c0) != 0x00c0)
        tag_byte |= 0x08;
    if ((twd & 0x0300) != 0x0300)
        tag_byte |= 0x10;
    if ((twd & 0x0c00) != 0x0c00)
        tag_byte |= 0x20;
    if ((twd & 0x3000) != 0x3000)
        tag_byte |= 0x40;
    if ((twd & 0xc000) != 0xc000)
        tag_byte |= 0x80;

    return tag_byte;
}

uint16_t
unpack_FPU_TW(uint16_t tag_byte)
{
    uint32_t twd = 0;

    /*                                 FTW
     *
     * Note that the original format for FTW can be recreated from the stored
     * FTW valid bits and the stored 80-bit FP data (assuming the stored data
     * was not the contents of MMX registers) using the following table:

       | Exponent | Exponent | Fraction | J,M bits | FTW valid | x87 FTW |
       |  all 1s  |  all 0s  |  all 0s  |          |           |         |
       -------------------------------------------------------------------
       |    0     |    0     |    0     |    0x    |     1     | S    10 |
       |    0     |    0     |    0     |    1x    |     1     | V    00 |
       -------------------------------------------------------------------
       |    0     |    0     |    1     |    00    |     1     | S    10 |
       |    0     |    0     |    1     |    10    |     1     | V    00 |
       -------------------------------------------------------------------
       |    0     |    1     |    0     |    0x    |     1     | S    10 |
       |    0     |    1     |    0     |    1x    |     1     | S    10 |
       -------------------------------------------------------------------
       |    0     |    1     |    1     |    00    |     1     | Z    01 |
       |    0     |    1     |    1     |    10    |     1     | S    10 |
       -------------------------------------------------------------------
       |    1     |    0     |    0     |    1x    |     1     | S    10 |
       |    1     |    0     |    0     |    1x    |     1     | S    10 |
       -------------------------------------------------------------------
       |    1     |    0     |    1     |    00    |     1     | S    10 |
       |    1     |    0     |    1     |    10    |     1     | S    10 |
       -------------------------------------------------------------------
       |        all combinations above             |     0     | E    11 |

     *
     * The J-bit is defined to be the 1-bit binary integer to the left of
     * the decimal place in the significand.
     *
     * The M-bit is defined to be the most significant bit of the fractional
     * portion of the significand (i.e., the bit immediately to the right of
     * the decimal place). When the M-bit is the most significant bit of the
     * fractional portion  of the significand, it must be  0 if the fraction
     * is all 0's.
     */

    for (int index = 7; index >= 0; index--, twd <<= 2, tag_byte <<= 1) {
        if (tag_byte & 0x80)
            twd |= FPU_tagof(fpu_state.st_space[index & 7]);
        else
            twd |= X87_TAG_EMPTY;
    }

    return (twd >> 2);
}

#ifdef ENABLE_FPU_X87_LOG
void
x87_dumpregs(void)
{
    if (cpu_state.ismmx) {
        fpu_x87_log("MM0=%016llX\tMM1=%016llX\tMM2=%016llX\tMM3=%016llX\n", cpu_state.MM[0].q, cpu_state.MM[1].q, cpu_state.MM[2].q, cpu_state.MM[3].q);
        fpu_x87_log("MM4=%016llX\tMM5=%016llX\tMM6=%016llX\tMM7=%016llX\n", cpu_state.MM[4].q, cpu_state.MM[5].q, cpu_state.MM[6].q, cpu_state.MM[7].q);
    } else {
        fpu_x87_log("ST(0)=%f\tST(1)=%f\tST(2)=%f\tST(3)=%f\t\n", cpu_state.ST[cpu_state.TOP], cpu_state.ST[(cpu_state.TOP + 1) & 7], cpu_state.ST[(cpu_state.TOP + 2) & 7], cpu_state.ST[(cpu_state.TOP + 3) & 7]);
        fpu_x87_log("ST(4)=%f\tST(5)=%f\tST(6)=%f\tST(7)=%f\t\n", cpu_state.ST[(cpu_state.TOP + 4) & 7], cpu_state.ST[(cpu_state.TOP + 5) & 7], cpu_state.ST[(cpu_state.TOP + 6) & 7], cpu_state.ST[(cpu_state.TOP + 7) & 7]);
    }
    fpu_x87_log("Status = %04X  Control = %04X  Tag = %04X\n", cpu_state.npxs, cpu_state.npxc, x87_gettag());
}
#endif

/* The common divide of x87_legacy_divide without the software arithmetic:
   two operands well inside the double range. The host
   quotient q is rounded once to 53 bits, and r = num - q * den is exact, so
   x - q = r / den places the true quotient x against the grid of each
   precision. An exact quotient is exact at every precision (its odd part is
   no wider than the numerator's), so PE is r != 0 throughout. At 64 bits
   the result is the software divide's double rounding, which differs from
   q only when the 64-bit value lands on a 53-bit midpoint; at 24 bits, only
   when q is a 24-bit midpoint. Those, near-ties and a power-of-two q (whose
   lower neighbours are closer) go to the software divide: 0 is returned.
   C1 is the round-up of the rounding at the control word's precision.
   With a directed RC q and the sign of r give x chopped to 53 bits, and
   that the result: the 64-bit rounding and the one to the register's 53
   bits go the same way, so the two are one.*/
static int
x87_divide_fast(double num, double den, double *res, unsigned *flags)
{
#if defined(FLT_EVAL_METHOD) && (FLT_EVAL_METHOD != 0)
    return 0;
#else
    union { double d; uint64_t u; } a = { .d = num }, b = { .d = den }, q, ulp;
    const unsigned ea = (unsigned) (a.u >> 52) & 0x7ff;
    const unsigned eb = (unsigned) (b.u >> 52) & 0x7ff;
    const int      rc = (cpu_state.npxc >> 10) & 3;
    double         r;
    int            up;

    /* Exact +/-0.0 divided by any normal finite non-zero double is exact +/-0.0
       with zero exceptions at every precision and rounding mode. */
    if (((a.u & UINT64_C(0x7fffffffffffffff)) == 0) && (eb >= 1) && (eb <= 2046)) {
        q.u    = (a.u ^ b.u) & UINT64_C(0x8000000000000000);
        *res   = q.d;
        *flags = 0;
        return 1;
    }
    if ((ea < 553) || (ea > 1493) || (eb < 553) || (eb > 1493))
        return 0;
    q.d = num / den;
    if (!(q.u & UINT64_C(0x000fffffffffffff))) {
        /* Multiplying a normal double by a power of two inside this exponent
           window has zero rounding error, so q * den == num iff the quotient is
           an exact power of two (zero exceptions in any rounding mode). */
        if ((q.d * den) == num) {
            const unsigned pc = cpu_state.npxc & 0x300;
            if ((pc == 0x200) || (pc == 0x300)) {
                *res   = q.d;
                *flags = 0;
                return 1;
            }
            if (pc == 0x000) {
                const unsigned q_exp = (unsigned) ((q.u >> 52) & 0x7ff);
                if ((q_exp >= 897) && (q_exp <= 1149)) {
                    *res   = q.d;
                    *flags = 0;
                    return 1;
                }
            }
        }
        return 0;
    }

    if (rc != 0) {
        const int neg          = (int) (q.u >> 63);
        const int round_up_mag = ((rc + (unsigned) neg) == 2);
        const unsigned pc      = cpu_state.npxc & 0x300;

        if (pc == 0x000) { /* 24 bits */
            const unsigned q_exp = (unsigned) ((q.u >> 52) & 0x7ff);
            union { double d; uint64_t u; } out;
            uint64_t trunc_u;

            if (!(q.u & UINT64_C(0x1fffffff)) || (q_exp < 897) || (q_exp > 1149))
                return 0;
            trunc_u = q.u & ~UINT64_C(0x1fffffff);
            out.u   = round_up_mag ? (trunc_u + UINT64_C(0x20000000)) : trunc_u;
            *res    = out.d;
            *flags  = FPU_SW_Precision | (round_up_mag ? FPU_SW_C1 : 0);
            return 1;
        }
        if (pc != 0x200) /* 64-bit directed rounding goes to software divide */
            return 0;
    }

#    if defined(FP_FAST_FMA) || defined(__FP_FAST_FMA)
    r = fma(-q.d, den, num);
#    else
    {
        /* Dekker's exact product q * den = p + e, by halves of 26 bits */
        const double split = 134217729.0;
        double       t, qh, ql, bh, bl, p, e;

        t  = split * q.d;
        qh = t - (t - q.d);
        ql = q.d - qh;
        t  = split * den;
        bh = t - (t - den);
        bl = den - bh;
        p  = q.d * den;
        e  = ((qh * bh - p) + qh * bl + ql * bh) + ql * bl;
        r  = (num - p) - e;
    }
#    endif
    /* |x| < |q|: q rounded up in magnitude relative to exact x */
    up = (r != 0.0) && (signbit(r) != signbit(num));

    if (rc != X87_ROUNDING_NEAREST) {
        const uint64_t below = (cpu_state.npxc & 0x300) ? 0 : 0x1fffffff;
        int            inexact;

        q.u -= up; /* x chopped to 53 bits */
        inexact = (r != 0.0) || (q.u & below);
        q.u &= ~below;
        up = inexact && (rc == (signbit(q.d) ? X87_ROUNDING_DOWN : X87_ROUNDING_UP));
        if (up)
            q.u += below + 1;
        *res   = q.d;
        *flags = inexact ? (FPU_SW_Precision | (up ? FPU_SW_C1 : 0)) : 0;
        return 1;
    }

    switch (cpu_state.npxc & 0x300) {
        case 0x000: /* 24 bits */
            {
                const float f = (float) q.d;

                if ((r != 0.0) && ((q.u & 0x1fffffff) == 0x10000000))
                    return 0;
                if (!isnormal(f))
                    return 0;
                *res = (double) f;
                if (*res != q.d) {
                    *flags = FPU_SW_Precision | ((fabs(*res) > fabs(q.d)) ? FPU_SW_C1 : 0);
                    return 1;
                }
                break;
            }
        case 0x200: /* 53 bits */
            *res = q.d;
            break;
        case 0x300: /* 64 bits */
            *res = q.d;
            if (r != 0.0) {
                /* x - q in units of the 64-bit grid, which q is on */
                double t, n, d;

                ulp.u = (q.u & UINT64_C(0x7ff0000000000000)) - (UINT64_C(63) << 52);
                t     = (r / den) / ulp.d;
                n     = nearbyint(t);
                d     = fabs(t - n);
                if ((fabs(n) >= 1024.0) || (d < 0x1p-20) || (d > (0.5 - 0x1p-20)))
                    return 0;
                /* the 64-bit rounding went up in magnitude: x and q + n * ulp
                   on the same side of zero, x nearer */
                up = (signbit(t - n) != signbit(q.d));
            }
            break;
        default:
            return 0;
    }
    *flags = (r != 0.0) ? (FPU_SW_Precision | (up ? FPU_SW_C1 : 0)) : 0;
    return 1;
#endif
}

/* The legacy register file is double based, but guest exception classes
   still follow x87 rules. Use the existing software arithmetic rather than
   treating every zero denominator as divide-by-zero. Unmasked exceptions
   suppress the result; delivery waits for the next waiting instruction. */
int
x87_legacy_divide(double *dest, double numerator, double denominator, int empty)
{
    union { double d; uint64_t u; } a = { .d = numerator }, b = { .d = denominator }, result;
    struct softfloat_status_t status = i387cw_to_softfloat_status_word(cpu_state.npxc);
    unsigned fast_flags = 0;
    cpu_state.npxs &= ~FPU_SW_C1;
    if (!empty && x87_divide_fast(numerator, denominator, &result.d, &fast_flags))
        status.softfloat_exceptionFlags = fast_flags;
    else if (empty & 1) {
        cpu_state.npxs |= FPU_SW_Stack_Fault | FPU_SW_Invalid;
        result.u = UINT64_C(0xfff8000000000000);
        status.softfloat_exceptionFlags = FPU_SW_Invalid;
    } else {
        extFloat80_t x = f64_to_extF80(a.u, &status);
        extFloat80_t y = f64_to_extF80(b.u, &status);
        /* A subnormal double is normal in the x87 extended register
           format. DE applies to a denormal memory operand, not to the
           legacy host representation of a register. Preserve SNaN IE. */
        status.softfloat_exceptionFlags &= FPU_SW_Invalid;
        if (empty & 2)
            status.softfloat_exceptionFlags |= FPU_SW_Denormal_Op;
        extFloat80_t q = extF80_div(x, y, &status);
        /* Converting the representation back must not invent guest x87
           exceptions caused solely by the legacy double register file. */
        struct softfloat_status_t conversion = i387cw_to_softfloat_status_word(cpu_state.npxc);
        result.u = extF80_to_f64(q, &conversion);
    }
    unsigned exceptions = status.softfloat_exceptionFlags & (0x3f | FPU_SW_C1);
    if (exceptions & FPU_SW_Invalid)
        exceptions &= FPU_SW_Invalid;
    else if (exceptions & FPU_SW_Zero_Div)
        exceptions = FPU_SW_Zero_Div;
    else if ((exceptions & FPU_SW_Denormal_Op) && !(cpu_state.npxc & FPU_SW_Denormal_Op))
        exceptions = FPU_SW_Denormal_Op;
    cpu_state.npxs |= exceptions;
    unsigned unmasked = exceptions & ~cpu_state.npxc & 0x3f;
    if (unmasked) {
        const int was_es = cpu_state.npxs & FPU_SW_Summary;

        cpu_state.npxs |= 0x8080;
        x87_ferr_raised(was_es, unmasked, x87_op);
        /* Unlike pre-computation faults, unmasked precision still commits
           the rounded arithmetic result (Intel Vol. 1, inexact result). */
        if (unmasked & ~FPU_SW_Precision)
            return 1;
    }
    *dest = result.d;
    return 0;
}

int
x87_legacy_pending(void)
{
    if (!(cpu_state.npxs & FPU_SW_Summary)) {
        fpu_ignne = 0;
        return 0;
    }
    if (cr0 & 0x20) {
        cpu_state.pc = cpu_state.oldpc;
        new_ne = 1;
        return 1;
    }
    if (!fpu_ignne) {
        cpu_state.pc = cpu_state.oldpc;
        x87_ferr_wait();
        return 1;
    }
    return 0;
}

int
x87_legacy_pending_entry(void)
{
    /* The ordinary entry check gives #NM priority over pending #MF. */
    return (cr0 & 0xc) ? 0 : x87_legacy_pending();
}

void
x87_legacy_pending_wait(uint32_t next_pc)
{
    if (!x87_legacy_pending())
        cpu_state.pc = next_pc;
}

/* Packed 16-byte lookup tables so each transcendental lookup touches a single
   cache line instead of two separate arrays. */
typedef struct {
    double a;
    double b;
} x87_pair_t;

/* e2_tab[idx] = { 2^((idx-16)/16) - 1, 2^((idx-16)/16) } */
static const x87_pair_t x87_e2_tab[33] = {
    { -0.5,                  0.5                 },
    { -0.47786310878629307,  0.52213689121370688 },
    { -0.4547461336673711,   0.54525386633262884 },
    { -0.43060568262165416,  0.56939431737834578 },
    { -0.40539644249863943,  0.59460355750136051 },
    { -0.379071093963258,    0.620928906036742   },
    { -0.35158022267449512,  0.64841977732550482 },
    { -0.32287222653155362,  0.67712777346844633 },
    { -0.29289321881345248,  0.70710678118654757 },
    { -0.26158692703025033,  0.73841307296974967 },
    { -0.22889458729602957,  0.77110541270397037 },
    { -0.19475483402537286,  0.80524516597462714 },
    { -0.15910358474628544,  0.8408964152537145  },
    { -0.12187391981335025,  0.87812608018664973 },
    { -0.082995956795328771, 0.91700404320467122 },
    { -0.042396719301426355, 0.9576032806985737  },
    {  0.0,                  1.0                 },
    {  0.044273782427413838, 1.0442737824274138  },
    {  0.090507732665257662, 1.0905077326652577  },
    {  0.13878863475669165,  1.1387886347566916  },
    {  0.18920711500272105,  1.189207115002721   },
    {  0.24185781207348406,  1.241857812073484   },
    {  0.2968395546510097,   1.2968395546510096  },
    {  0.35425554693689271,  1.3542555469368927  },
    {  0.41421356237309503,  1.4142135623730951  },
    {  0.47682614593949929,  1.4768261459394993  },
    {  0.54221082540794074,  1.5422108254079407  },
    {  0.61049033194925428,  1.6104903319492543  },
    {  0.681792830507429,    1.681792830507429   },
    {  0.75625216037329945,  1.7562521603732995  },
    {  0.83400808640934243,  1.8340080864093424  },
    {  0.91520656139714718,  1.9152065613971474  },
    {  1.0,                  2.0                 }
};

/* log2_tab[k] = { 1 / (1 + k/32), log2(1 + k/32) } */
static const x87_pair_t x87_log2_tab[33] = {
    { 1.0,                 0.0                  },
    { 0.96969696969696972, 0.044394119358453436 },
    { 0.94117647058823528, 0.087462841250339401 },
    { 0.91428571428571426, 0.12928301694496647  },
    { 0.88888888888888884, 0.16992500144231237  },
    { 0.86486486486486491, 0.20945336562894978  },
    { 0.84210526315789469, 0.24792751344358549  },
    { 0.82051282051282048, 0.28540221886224837  },
    { 0.80000000000000004, 0.32192809488736235  },
    { 0.78048780487804881, 0.35755200461808367  },
    { 0.76190476190476186, 0.39231742277876031  },
    { 0.7441860465116279,  0.42626475470209796  },
    { 0.72727272727272729, 0.45943161863729726  },
    { 0.71111111111111114, 0.49185309632967472  },
    { 0.69565217391304346, 0.52356195605701283  },
    { 0.68085106382978722, 0.55458885167763738  },
    { 0.66666666666666663, 0.58496250072115619  },
    { 0.65306122448979587, 0.61470984411520824  },
    { 0.64000000000000001, 0.6438561897747247   },
    { 0.62745098039215685, 0.67242534197149562  },
    { 0.61538461538461542, 0.70043971814109218  },
    { 0.60377358490566035, 0.7279204545631992   },
    { 0.59259259259259256, 0.75488750216346856  },
    { 0.58181818181818179, 0.7813597135246596   },
    { 0.5714285714285714,  0.80735492205760406  },
    { 0.56140350877192979, 0.83289001416474162  },
    { 0.55172413793103448, 0.85798099512757209  },
    { 0.5423728813559322,  0.88264304936184124  },
    { 0.53333333333333333, 0.90689059560851848  },
    { 0.52459016393442626, 0.93073733756288624  },
    { 0.5161290322580645,  0.95419631038687525  },
    { 0.50793650793650791, 0.97727992349991644  },
    { 0.5,                 1.0                  }
};

static const double x87_atan_tab[33] = {
    0.0,                 0.031239833430268277, 0.06241880999595735,  0.09347678115858947,
    0.12435499454676144, 0.15499674192394097,  0.18534794999569476,  0.21535769969773805,
    0.24497866312686414, 0.27416745111965879,  0.30288486837497142,  0.3310960767041321,
    0.35877067027057219, 0.38588266939807375,  0.41241044159738732,  0.43833655985795783,
    0.46364760900080609, 0.48833395105640554,  0.51238946031073773,  0.5358112379604637,
    0.55859931534356244, 0.58075635356767041,  0.60228734613496415,  0.6231993299340659,
    0.64350110879328437, 0.66320299270609329,  0.68231655487474807,  0.70085440788445019,
    0.71882999962162453, 0.7362574289814281,   0.75315128096219441,  0.7695264804056583,
    0.78539816339744828
};

#if defined(__GNUC__) || defined(__clang__)
#    define X87_COLD_FN static __attribute__((noinline, cold))
#else
#    define X87_COLD_FN static
#endif

X87_COLD_FN double
x87_f2xm1_slow(double x)
{
    return pow(2.0, x) - 1.0;
}

X87_COLD_FN double
x87_fyl2x_slow(double x, double y)
{
    return y * log2(x);
}

X87_COLD_FN double
x87_fyl2xp1_slow(double x, double y)
{
    return y * (log1p(x) * 1.44269504088896340736);
}

X87_COLD_FN double
x87_fsin_slow(double x)
{
    return sin(x);
}

X87_COLD_FN double
x87_fcos_slow(double x)
{
    return cos(x);
}

X87_COLD_FN double
x87_fptan_slow(double x)
{
    return tan(x);
}

X87_COLD_FN double
x87_fpatan_slow(double y, double x)
{
    return atan2(y, x);
}

X87_COLD_FN double
x87_fscale_slow(double x, double y)
{
    return x * pow(2.0, (double) (int64_t) y);
}

/* Shared bodies so both baseline SSE2 and runtime-dispatched FMA3 variants
   compile from one single definition with zero target-mismatch warnings. */
#define X87_F2XM1_EVAL(x, idx, r)                                                       \
    do {                                                                                \
        const double r2  = (r) * (r);                                                   \
        const double pe  = ((1.5252733804059838e-05 * r2 + 0.0013333558146428441) * r2  \
                            + 0.055504108664821576) * r2 + 0.69314718055994529;         \
        const double po  = ((1.3215486790144305e-06 * r2 + 0.00015403530393381606) * r2 \
                            + 0.0096181291076284769) * r2 + 0.24022650695910069;        \
        const double t   = (r) * (pe + (r) * po);                                       \
        return x87_e2_tab[(idx)].a + x87_e2_tab[(idx)].b * t;                           \
    } while (0)

#define X87_F2XM1_BODY(x)                                                               \
    do {                                                                                \
        if (__builtin_expect(fabs(x) <= 1.0, 1)) {                                      \
            const int    idx = (int) ((x) * 16.0 + 16.5);                               \
            const double r   = (x) - (double) (idx - 16) * 0.0625;                      \
            X87_F2XM1_EVAL(x, idx, r);                                                  \
        }                                                                               \
        return x87_f2xm1_slow(x);                                                       \
    } while (0)

#define X87_FYL2X_BODY(x, y)                                                            \
    do {                                                                                \
        uint64_t u;                                                                     \
        memcpy(&u, &(x), sizeof(u));                                                    \
        if (__builtin_expect((u - 0x0010000000000000ULL) >= 0x7fe0000000000000ULL, 0))  \
            return x87_fyl2x_slow((x), (y));                                            \
        const int      e    = (int) ((u >> 52) & 0x7ffu) - 1023;                        \
        const uint64_t frac = u & 0x000fffffffffffffULL;                                \
        const uint64_t mu   = frac | 0x3ff0000000000000ULL;                             \
        const uint32_t k    = (uint32_t) ((frac + (1ULL << 46)) >> 47);                 \
        double         m;                                                               \
        memcpy(&m, &mu, sizeof(m));                                                     \
        const double r  = (m - (1.0 + (double) k * 0.03125)) * x87_log2_tab[k].a;       \
        const double r2 = r * r;                                                        \
        const double pe = ((0.20609929155556619 * r2 + 0.28853900817779266) * r2        \
                           + 0.48089834696298778) * r2 + 1.4426950408889634;            \
        const double po = ((-0.18033688011112042 * r2 - 0.24044917348149389) * r2       \
                           - 0.36067376022224085) * r2 - 0.72134752044448169;           \
        const double p  = r * (pe + r * po);                                            \
        return (y) * (((double) e + x87_log2_tab[k].b) + p);                            \
    } while (0)

#define X87_FYL2XP1_BODY(x, y)                                                          \
    do {                                                                                \
        if (__builtin_expect(fabs(x) <= 0.015625, 1)) {                                 \
            const double r  = (x);                                                      \
            const double r2 = r * r;                                                    \
            const double pe = ((0.20609929155556619 * r2 + 0.28853900817779266) * r2    \
                               + 0.48089834696298778) * r2 + 1.4426950408889634;        \
            const double po = ((-0.18033688011112042 * r2 - 0.24044917348149389) * r2   \
                               - 0.36067376022224085) * r2 - 0.72134752044448169;       \
            return (y) * (r * (pe + r * po));                                           \
        }                                                                               \
        return x87_fyl2xp1_slow((x), (y));                                              \
    } while (0)

#define X87_SIN_POLY(r, r2, r4)                                                         \
    ((r) + ((r) * (r2))                                                                 \
         * (((-0.16666666666666666 + (r2) * 0.0083333333333333332)                      \
             + (r4) * ((-0.00019841269841269841 + (r2) * 2.7557319223985893e-06)        \
                       + (r4) * ((-2.505210838544172e-08 + (r2) * 1.6059043836821613e-10) \
                                 + (r4) * -7.6471637318198164e-13)))))

#define X87_COS_POLY(r2, r4)                                                            \
    ((1.0 - 0.5 * (r2))                                                                 \
     + (r4) * ((0.041666666666666664 + (r2) * -0.0013888888888888889)                   \
               + (r4) * ((2.4801587301587302e-05 + (r2) * -2.7557319223985888e-07)      \
                         + (r4) * ((2.08767569878681e-09 + (r2) * -1.1470745597729725e-11) \
                                   + (r4) * 4.7794773323873853e-14))))

/* 3-part Cody-Waite reduction by pi/2 (exact for |x| <= 65536, <= 2 ULP). */
#define X87_FSIN_BODY(x)                                                                \
    do {                                                                                \
        if (fabs(x) <= 65536.0) {                                                       \
            const double t  = (x) * 0.63661977236758138;                                \
            const int    k  = (int) (t + ((t >= 0.0) ? 0.5 : -0.5));                    \
            const double kf = (double) k;                                               \
            const double r  = (((x) - kf * 1.5707963267341256)                          \
                               - kf * 6.077100506303966e-11)                            \
                              - kf * 2.0222662487959506e-21;                            \
            const double r2 = r * r;                                                    \
            const double r4 = r2 * r2;                                                  \
            const double v  = (k & 1) ? X87_COS_POLY(r2, r4) : X87_SIN_POLY(r, r2, r4); \
            return (k & 2) ? -v : v;                                                    \
        }                                                                               \
        return x87_fsin_slow(x);                                                        \
    } while (0)

#define X87_FCOS_BODY(x)                                                                \
    do {                                                                                \
        if (fabs(x) <= 65536.0) {                                                       \
            const double t  = (x) * 0.63661977236758138;                                \
            const int    k  = (int) (t + ((t >= 0.0) ? 0.5 : -0.5));                    \
            const double kf = (double) k;                                               \
            const double r  = (((x) - kf * 1.5707963267341256)                          \
                               - kf * 6.077100506303966e-11)                            \
                              - kf * 2.0222662487959506e-21;                            \
            const double r2 = r * r;                                                    \
            const double r4 = r2 * r2;                                                  \
            const int    q  = k & 3;                                                    \
            const double v  = (q & 1) ? X87_SIN_POLY(r, r2, r4) : X87_COS_POLY(r2, r4); \
            return ((q == 1) || (q == 2)) ? -v : v;                                     \
        }                                                                               \
        return x87_fcos_slow(x);                                                        \
    } while (0)

#define X87_FPTAN_BODY(x)                                                               \
    do {                                                                                \
        if (fabs(x) <= 65536.0) {                                                       \
            const double t  = (x) * 0.63661977236758138;                                \
            const int    k  = (int) (t + ((t >= 0.0) ? 0.5 : -0.5));                    \
            const double kf = (double) k;                                               \
            const double r  = (((x) - kf * 1.5707963267341256)                          \
                               - kf * 6.077100506303966e-11)                            \
                              - kf * 2.0222662487959506e-21;                            \
            const double r2 = r * r;                                                    \
            const double r4 = r2 * r2;                                                  \
            const double sp = X87_SIN_POLY(r, r2, r4);                                  \
            const double cp = X87_COS_POLY(r2, r4);                                     \
            if (!(k & 1))                                                               \
                return sp / cp;                                                         \
            if (sp != 0.0)                                                              \
                return -cp / sp;                                                        \
        }                                                                               \
        return x87_fptan_slow(x);                                                       \
    } while (0)

#define X87_FPATAN_BODY(y, x)                                                           \
    do {                                                                                \
        if (isfinite(x) && isfinite(y) && ((x) != 0.0) && ((y) != 0.0)) {               \
            const double ax = fabs(x);                                                  \
            const double ay = fabs(y);                                                  \
            const int    sw = (ay > ax);                                                \
            const double u  = sw ? (ax / ay) : (ay / ax);                               \
            const int    k  = (int) (u * 32.0 + 0.5);                                   \
            const double ck = (double) k * 0.03125;                                     \
            const double t  = (u - ck) / (1.0 + u * ck);                                \
            const double t2 = t * t;                                                    \
            double       a  = x87_atan_tab[k]                                           \
                              + t * (1.0 + t2 * (-0.33333333333333331                   \
                                                 + t2 * (0.2 - t2 * 0.14285714285714285))); \
            if (sw)                                                                     \
                a = 1.5707963267948966 - a;                                             \
            if ((x) < 0.0)                                                              \
                a = 3.1415926535897932 - a;                                             \
            return ((y) < 0.0) ? -a : a;                                                \
        }                                                                               \
        return x87_fpatan_slow((y), (x));                                               \
    } while (0)

double
x87_jit_f2xm1(double x)
{
    X87_F2XM1_BODY(x);
}

double
x87_jit_fyl2x(double x, double y)
{
    X87_FYL2X_BODY(x, y);
}

double
x87_jit_fyl2xp1(double x, double y)
{
    X87_FYL2XP1_BODY(x, y);
}

double
x87_jit_fsin(double x)
{
    X87_FSIN_BODY(x);
}

double
x87_jit_fcos(double x)
{
    X87_FCOS_BODY(x);
}

double
x87_jit_fptan(double x)
{
    X87_FPTAN_BODY(x);
}

double
x87_jit_fpatan(double y, double x)
{
    X87_FPATAN_BODY(y, x);
}

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__amd64__) || defined(_M_X64))
__attribute__((target("fma"))) double
x87_jit_f2xm1_fma(double x)
{
    if (__builtin_expect(fabs(x) <= 1.0, 1)) {
        const __m128d vs  = _mm_mul_sd(_mm_set_sd(x), _mm_set_sd(16.0));
        const __m128d vk  = _mm_round_sd(vs, vs, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
        const int     idx = _mm_cvtsd_si32(vk) + 16;
        const double  r   = x - _mm_cvtsd_f64(vk) * 0.0625;
        X87_F2XM1_EVAL(x, idx, r);
    }
    return x87_f2xm1_slow(x);
}

__attribute__((target("fma"))) double
x87_jit_fyl2x_fma(double x, double y)
{
    X87_FYL2X_BODY(x, y);
}

__attribute__((target("fma"))) double
x87_jit_fyl2xp1_fma(double x, double y)
{
    X87_FYL2XP1_BODY(x, y);
}

__attribute__((target("fma"))) double
x87_jit_fsin_fma(double x)
{
    X87_FSIN_BODY(x);
}

__attribute__((target("fma"))) double
x87_jit_fcos_fma(double x)
{
    X87_FCOS_BODY(x);
}

__attribute__((target("fma"))) double
x87_jit_fptan_fma(double x)
{
    X87_FPTAN_BODY(x);
}

__attribute__((target("fma"))) double
x87_jit_fpatan_fma(double y, double x)
{
    X87_FPATAN_BODY(y, x);
}
#else
double x87_jit_f2xm1_fma(double x) { return x87_jit_f2xm1(x); }
double x87_jit_fyl2x_fma(double x, double y) { return x87_jit_fyl2x(x, y); }
double x87_jit_fyl2xp1_fma(double x, double y) { return x87_jit_fyl2xp1(x, y); }
double x87_jit_fsin_fma(double x) { return x87_jit_fsin(x); }
double x87_jit_fcos_fma(double x) { return x87_jit_fcos(x); }
double x87_jit_fptan_fma(double x) { return x87_jit_fptan(x); }
double x87_jit_fpatan_fma(double y, double x) { return x87_jit_fpatan(y, x); }
#endif

/* Exact power-of-two scaling x * 2^(trunc(y)) without libm pow(). */
double
x87_jit_fscale(double x, double y)
{
    if (x == 0.0)
        return x;
    if (__builtin_expect(fabs(y) <= 1022.0, 1)) {
        const int      n = (int) y;
        const uint64_t u = ((uint64_t) (uint32_t) (n + 1023)) << 52;
        double         s;

        memcpy(&s, &u, sizeof(s));
        return x * s;
    }
    return x87_fscale_slow(x, y);
}
