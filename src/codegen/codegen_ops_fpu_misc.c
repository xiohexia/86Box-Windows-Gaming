#include <stdint.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/plat_unused.h>

#include "x86.h"
#include "x86_flags.h"
#include "x86seg_common.h"
#include "x86seg.h"
#include "386_common.h"
#include "x87_sf.h"
#include "x87.h"
#include "codegen.h"
#include "codegen_accumulate.h"
#include "codegen_ir.h"
#include "codegen_ops.h"
#include "codegen_ops_fpu_misc.h"
#include "codegen_ops_helpers.h"

uint32_t
ropFFREE(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    const int     dest_reg = fetchdat & 7;
    const uint8_t bit      = (uint8_t) (1u << ((cpu_state.TOP + dest_reg) & 7));

    uop_FP_ENTER(ir);
    /*Tagged empty, the content unaffected (80387 PRM 1987, 4.8.13): an
      extended denormal keeps TAG_DENORMAL (x87.h). When the slot is already
      known valid (not TAG_DENORMAL) within this block, store 0 directly and
      record the slot empty so subsequent pushes skip their empty check.*/
    if (codegen_fpu_tag_valid & bit) {
        uop_MOV_IMM(ir, IREG_tag(dest_reg), 0);
        codegen_fpu_tag_valid   &= (uint8_t) ~bit;
        codegen_fpu_tag_not_i64 &= (uint8_t) ~bit;
        codegen_fpu_tag_empty   |= bit;
    } else {
        uop_MOV(ir, IREG_temp0, IREG_tag(dest_reg));
        uop_AND_IMM(ir, IREG_temp0, IREG_temp0, TAG_DENORMAL);
        uop_MOV(ir, IREG_tag(dest_reg), IREG_temp0);
        codegen_fpu_tag_valid   &= (uint8_t) ~bit;
        codegen_fpu_tag_not_i64 &= (uint8_t) ~bit;
        codegen_fpu_tag_empty   &= (uint8_t) ~bit;
    }

    return op_pc;
}

uint32_t
ropFLD(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int src_reg = fetchdat & 7;
    int psrc;

    uop_FP_ENTER(ir);
    codegen_fpu_guard_stack(ir, fetchdat, op_32, op_pc - 1, NULL, FPU_GUARD_ST(src_reg) | FPU_GUARD_PUSH | FPU_GUARD_NO_I64);
    psrc = (cpu_state.TOP + src_reg) & 7;
    uop_MOV(ir, IREG_ST(-1), IREG_ST(src_reg));
    if (codegen_fpu_tag_not_i64 & (1 << psrc)) {
        uop_MOV_IMM(ir, IREG_tag(-1), TAG_VALID);
    } else {
        uop_MOV(ir, IREG_ST_i64(-1), IREG_ST_i64(src_reg));
        uop_MOV(ir, IREG_tag(-1), IREG_tag(src_reg));
    }
    fpu_PUSH(block, ir);

    return op_pc;
}

uint32_t
ropFST(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;
    int p0;

    uop_FP_ENTER(ir);
    codegen_fpu_guard_empty(ir, fetchdat, op_32, op_pc - 1, NULL); /* an empty ST(0) */
    if (!codegen_fpu_c1_clear) {
        uop_AND_IMM(ir, IREG_NPXS, IREG_NPXS, ~FPU_SW_C1); /*no rounding to report*/
        codegen_fpu_c1_clear = 1;
    }
    if (dest_reg != 0) {
        p0 = (cpu_state.TOP + 0) & 7;
        uop_MOV(ir, IREG_ST(dest_reg), IREG_ST(0));
        if (codegen_fpu_tag_not_i64 & (1 << p0)) {
            const uint8_t dbit = (uint8_t) (1u << ((cpu_state.TOP + dest_reg) & 7));
            if (!((codegen_fpu_tag_valid & codegen_fpu_tag_not_i64) & dbit))
                uop_MOV_IMM(ir, IREG_tag(dest_reg), TAG_VALID);
        } else {
            uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_ST_i64(0));
            uop_MOV(ir, IREG_tag(dest_reg), IREG_tag(0));
        }
    }

    return op_pc;
}
uint32_t
ropFSTP(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;
    int p0;

    uop_FP_ENTER(ir);
    codegen_fpu_guard_empty(ir, fetchdat, op_32, op_pc - 1, NULL); /* an empty ST(0) */
    if (!codegen_fpu_c1_clear) {
        uop_AND_IMM(ir, IREG_NPXS, IREG_NPXS, ~FPU_SW_C1); /*no rounding to report*/
        codegen_fpu_c1_clear = 1;
    }
    if (dest_reg != 0) {
        p0 = (cpu_state.TOP + 0) & 7;
        uop_MOV(ir, IREG_ST(dest_reg), IREG_ST(0));
        if (codegen_fpu_tag_not_i64 & (1 << p0)) {
            const uint8_t dbit = (uint8_t) (1u << ((cpu_state.TOP + dest_reg) & 7));
            if (!((codegen_fpu_tag_valid & codegen_fpu_tag_not_i64) & dbit))
                uop_MOV_IMM(ir, IREG_tag(dest_reg), TAG_VALID);
        } else {
            uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_ST_i64(0));
            uop_MOV(ir, IREG_tag(dest_reg), IREG_tag(0));
        }
    }
    fpu_POP(block, ir);

    return op_pc;
}

uint32_t
ropFSTCW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;
    int     ea_reg;

    uop_FP_ENTER_NOWAIT(ir); /* FNSTCW/FNSTSW: no wait, no pending exception taken */
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea_fpu(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, &ea_reg);
    codegen_check_seg_write(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, ea_reg, 1);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), ea_reg, IREG_NPXC);

    return op_pc + 1;
}
/* FLDCW. The loaded word is the control word as it is; a flag it leaves
   unmasked that is set "will result in a floating-point error condition"
   (486 PRM, FLDCW): raised as the interpreter raises it, and the block
   ends. Otherwise ES and B go clear and FERR# is lowered, the host rounding
   follows the new RC, and the next compiled instruction built for the
   control word's classes checks them (codegen_fpu_class_dirty). */
uint32_t
ropFLDCW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;
    int     ea_reg;

#if !(defined __aarch64__ || defined _M_ARM64 || defined __amd64__ || defined _M_X64)
    /*Only the arm64 and x86-64 backends implement UOP_FP_CONTROL_SET*/
    return 0;
#endif
    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea_fpu(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, &ea_reg);
    codegen_check_seg_read(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, ea_reg, 1);
    uop_MEM_LOAD_REG(ir, IREG_temp0_W, ireg_seg_base(target_seg), ea_reg);
    codegen_fpu_guard_cw_unmasks(ir, op_pc + 1, IREG_temp0_W);
    uop_MOV(ir, IREG_NPXC, IREG_temp0_W);
    uop_AND_IMM(ir, IREG_NPXS, IREG_NPXS, ~0x8080); /*ES and B*/
    uop_FP_CONTROL_SET(ir, IREG_NPXC);
    codegen_fpu_class_dirty = 1;

    return op_pc + 1;
}
/* The status word as FSTSW gives it: TOP (bits 13-11) is the stack's own,
   which npxs does not keep up to date. */
static void
fpu_status_word(const codeblock_t *block, ir_data_t *ir, int dest_reg)
{
    uop_AND_IMM(ir, dest_reg, IREG_NPXS, 0xc7ff);
    if (block->flags & CODEBLOCK_STATIC_TOP) {
        const uint16_t top_bits = (uint16_t) ((cpu_state.TOP & 7) << 11);

        if (top_bits)
            uop_OR_IMM(ir, dest_reg, dest_reg, top_bits);
    } else {
        uop_AND_IMM(ir, IREG_temp1, IREG_FPU_TOP, 7);
        uop_SHL_IMM(ir, IREG_temp1, IREG_temp1, 11);
        uop_OR(ir, dest_reg, dest_reg, IREG_temp1_W);
    }
}

uint32_t
ropFSTSW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;
    int     ea_reg;

    uop_FP_ENTER_NOWAIT(ir); /* FNSTCW/FNSTSW: no wait, no pending exception taken */
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea_fpu(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, &ea_reg);
    codegen_check_seg_write(block, ir, target_seg);
    fpu_status_word(block, ir, IREG_temp0_W);
    CHECK_SEG_LIMITS(block, ir, target_seg, ea_reg, 1);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), ea_reg, IREG_temp0_W);

    return op_pc + 1;
}
uint32_t
ropFSTSW_AX(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER_NOWAIT(ir); /* FNSTCW/FNSTSW: no wait, no pending exception taken */
    fpu_status_word(block, ir, IREG_AX);

    return op_pc;
}

uint32_t
ropFXCH(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;
    int p0;
    int pd;
    int n0;
    int nd;

    uop_FP_ENTER(ir);
    codegen_fpu_guard_stack(ir, fetchdat, op_32, op_pc - 1, NULL, FPU_GUARD_ST(0) | FPU_GUARD_ST(dest_reg) | FPU_GUARD_NO_I64);
    if (dest_reg == 0)
        return op_pc;
    p0 = (cpu_state.TOP + 0) & 7;
    pd = (cpu_state.TOP + dest_reg) & 7;
    n0 = (codegen_fpu_tag_not_i64 >> p0) & 1;
    nd = (codegen_fpu_tag_not_i64 >> pd) & 1;
    uop_MOV(ir, IREG_temp0_D, IREG_ST(0));
    uop_MOV(ir, IREG_ST(0), IREG_ST(dest_reg));
    uop_MOV(ir, IREG_ST(dest_reg), IREG_temp0_D);
    if (n0 && nd) {
        /*Both slots are known TAG_VALID without TAG_UINT64: tags match and
          ST_i64 is unused, so skip the 6 extra moves.*/
        codegen_fpu_tag_valid   |= (1 << p0) | (1 << pd);
        codegen_fpu_tag_not_i64 |= (1 << p0) | (1 << pd);
    } else {
        uop_MOV(ir, IREG_temp1_Q, IREG_ST_i64(0));
        uop_MOV(ir, IREG_temp2, IREG_tag(0));
        uop_MOV(ir, IREG_ST_i64(0), IREG_ST_i64(dest_reg));
        uop_MOV(ir, IREG_tag(0), IREG_tag(dest_reg));
        uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_temp1_Q);
        uop_MOV(ir, IREG_tag(dest_reg), IREG_temp2);
        /*Both were valid past the guard, so both still are: the copy through
          temp2 hides that from the tag tracking*/
        codegen_fpu_tag_valid |= (1 << p0) | (1 << pd);
        codegen_fpu_tag_not_i64 = (uint8_t) ((codegen_fpu_tag_not_i64 & ~((1 << p0) | (1 << pd))) | (nd << p0) | (n0 << pd));
    }

    return op_pc;
}
