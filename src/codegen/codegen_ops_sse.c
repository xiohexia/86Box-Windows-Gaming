/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Dynamic recompiler SSE1 instruction handlers.
 *
 *          Copyright 2026 86Box contributors.
 */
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
#include "codegen.h"
#include "codegen_accumulate.h"
#include "codegen_backend.h"
#include "codegen_ir.h"
#include "codegen_ops.h"
#include "codegen_ops_sse.h"
#include "codegen_ops_helpers.h"

#ifdef CODEGEN_BACKEND_HAS_SSE

static inline void
sse_check_align16(ir_data_t *ir)
{
    uop_AND_IMM(ir, IREG_temp0, IREG_eaaddr, 0xf);
    uop_MOV_IMM(ir, IREG_temp1, 0);
    uop_CMP_JNBE(ir, IREG_temp0, IREG_temp1, codegen_gpf_rout);
}

static inline void
sse_load_128(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t *op_pc, int dst_xmm, int aligned, int has_imm)
{
    x86seg *target_seg;

    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, op_pc, op_32, 0);
    if (has_imm)
        codegen_fetch_walk_mark(block, cs + *op_pc + 1, 1);
    if (aligned)
        sse_check_align16(ir);
    codegen_check_seg_read(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 15);
    uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
    uop_ADD_IMM(ir, IREG_ea_tmp, IREG_eaaddr, 8);
    uop_MEM_LOAD_REG(ir, IREG_temp1_Q, ireg_seg_base(target_seg), IREG_ea_tmp);
    uop_SSE_PACK64(ir, dst_xmm, IREG_temp0_Q, IREG_temp1_Q);
}

static inline void
sse_store_128_aligned(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t *op_pc, int src_xmm)
{
    x86seg *target_seg;

    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, op_pc, op_32, 0);
    sse_check_align16(ir);
    codegen_check_seg_write(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 15);
    uop_SSE_LANE1(ir, IREG_temp0_Q, src_xmm, SSE_LANE_EXTRACT_LO64);
    uop_SSE_LANE1(ir, IREG_temp1_Q, src_xmm, SSE_LANE_EXTRACT_HI64);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0_Q);
    uop_ADD_IMM(ir, IREG_ea_tmp, IREG_eaaddr, 8);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_ea_tmp, IREG_temp1_Q);
}

static inline void
sse_load_32(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t *op_pc, int dst_l, int has_imm)
{
    x86seg *target_seg;

    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, op_pc, op_32, 0);
    if (has_imm)
        codegen_fetch_walk_mark(block, cs + *op_pc + 1, 1);
    codegen_check_seg_read(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 3);
    uop_MEM_LOAD_REG(ir, dst_l, ireg_seg_base(target_seg), IREG_eaaddr);
}

static uint32_t
sse_packed_binop(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t binop, int needs_def_mxcsr)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (needs_def_mxcsr && (cpu_cur_status & CPU_STATUS_SSE_NONDEF))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), binop);
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_temp0_X, 1, 0);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_X, binop);
    }
    return op_pc + 1;
}

static uint32_t
sse_packed_unop(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t unop, int needs_def_mxcsr)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (needs_def_mxcsr && (cpu_cur_status & CPU_STATUS_SSE_NONDEF))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_UNOP(ir, IREG_XMM(dest_reg), IREG_XMM(src_reg), unop);
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_temp0_X, 1, 0);
        uop_SSE_UNOP(ir, IREG_XMM(dest_reg), IREG_temp0_X, unop);
    }
    return op_pc + 1;
}

static uint32_t
sse_scalar_binop(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t binop, int needs_def_mxcsr)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (needs_def_mxcsr && (cpu_cur_status & CPU_STATUS_SSE_NONDEF))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), binop);
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 0);
        uop_SSE_LANE1(ir, IREG_temp0_X, IREG_temp0, SSE_LANE_LOAD_LO32_ZERO);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_X, binop);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVUPS_xmm_rm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_MOV(ir, IREG_XMM(dest_reg), IREG_XMM(src_reg));
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_XMM(dest_reg), 0, 0);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVUPS_rm_xmm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int src_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int dest_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_MOV(ir, IREG_XMM(dest_reg), IREG_XMM(src_reg));
    } else {
        x86seg *target_seg;
        int     lin_reg;
        int     skip;

        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_write(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 15);
        if ((target_seg == &cpu_state.seg_ds && codegen_flat_ds && !(cpu_cur_status & CPU_STATUS_NOTFLATDS))
            || (target_seg == &cpu_state.seg_ss && codegen_flat_ss && !(cpu_cur_status & CPU_STATUS_NOTFLATSS))
            || (target_seg == &cpu_state.seg_es && codegen_flat_es && !(cpu_cur_status & CPU_STATUS_NOTFLATES))) {
            lin_reg = IREG_eaaddr;
        } else {
            uop_ADD(ir, IREG_temp2, ireg_seg_base(target_seg), IREG_eaaddr);
            lin_reg = IREG_temp2;
        }
        /* Cold-path upper-byte probe only when address is within 16 bytes of a 4 KB page end. */
        uop_AND_IMM(ir, IREG_temp0, lin_reg, 0xff0);
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        skip = uop_CMP_IMM_JNZ_DEST_COLD(ir, IREG_temp0, 0xff0);
#else
        skip = uop_CMP_IMM_JNZ_DEST(ir, IREG_temp0, 0xff0);
#endif
        uop_ADD_IMM(ir, IREG_temp0, lin_reg, 15);
        uop_LOAD_FUNC_ARG_REG(ir, 0, IREG_temp0);
        uop_CALL_FUNC_RESULT(ir, IREG_temp0, codegen_sse_probe_write_byte);
        codegen_exit_on_one(ir, IREG_temp0);
        uop_set_jump_dest(ir, skip);

        uop_SSE_LANE1(ir, IREG_temp0_Q, IREG_XMM(src_reg), SSE_LANE_EXTRACT_LO64);
        uop_SSE_LANE1(ir, IREG_temp1_Q, IREG_XMM(src_reg), SSE_LANE_EXTRACT_HI64);
        uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0_Q);
        uop_ADD_IMM(ir, IREG_ea_tmp, IREG_eaaddr, 8);
        uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_ea_tmp, IREG_temp1_Q);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVLPS_MOVHLPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_MOVHLPS);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_Q, SSE_LANE_INSERT_LO64);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVLPS_m_xmm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     src_reg = (fetchdat >> 3) & 7;
    x86seg *target_seg;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) == 0xc0) || !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_write(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
    uop_SSE_LANE1(ir, IREG_temp0_Q, IREG_XMM(src_reg), SSE_LANE_EXTRACT_LO64);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0_Q);
    return op_pc + 1;
}

uint32_t
ropSSE_UNPCKLPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_UNPCKLPS, 0);
}

uint32_t
ropSSE_UNPCKHPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_UNPCKHPS, 0);
}

uint32_t
ropSSE_MOVHPS_MOVLHPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_MOVLHPS);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_Q, SSE_LANE_INSERT_HI64);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVHPS_m_xmm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     src_reg = (fetchdat >> 3) & 7;
    x86seg *target_seg;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) == 0xc0) || !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_write(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
    uop_SSE_LANE1(ir, IREG_temp0_Q, IREG_XMM(src_reg), SSE_LANE_EXTRACT_HI64);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0_Q);
    return op_pc + 1;
}

uint32_t
ropSSE_PREFETCH(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    /* Only PREFETCHNTA/T0/T1/T2 with memory operand; other forms are HINT_NOP
       or #UD and handled by interpreter. */
    if (((fetchdat & 0xc0) == 0xc0) || (((fetchdat >> 3) & 7) > 3))
        return 0;

    codegen_mark_code_present(block, cs + op_pc, 1);
    codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    return op_pc + 1;
}

uint32_t
ropSSE_MOVAPS_xmm_rm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_MOV(ir, IREG_XMM(dest_reg), IREG_XMM(src_reg));
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_XMM(dest_reg), 1, 0);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVAPS_rm_xmm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int src_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int dest_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_MOV(ir, IREG_XMM(dest_reg), IREG_XMM(src_reg));
    } else {
        sse_store_128_aligned(block, ir, fetchdat, op_32, &op_pc, IREG_XMM(src_reg));
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVNTPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int src_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) == 0xc0) || !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    sse_store_128_aligned(block, ir, fetchdat, op_32, &op_pc, IREG_XMM(src_reg));
    return op_pc + 1;
}

uint32_t
ropSSE_MOVMSKPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if ((fetchdat & 0xc0) != 0xc0)
        return 0;

    int dest_reg = (fetchdat >> 3) & 7;
    int src_reg  = fetchdat & 7;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    uop_SSE_LANE1(ir, IREG_32(dest_reg), IREG_XMM(src_reg), SSE_LANE_MOVMSKPS);
    return op_pc + 1;
}

uint32_t
ropSSE_SQRTPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_unop(block, ir, fetchdat, op_32, op_pc, SSE_UNOP_SQRTPS, 1);
}

uint32_t
ropSSE_RSQRTPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_unop(block, ir, fetchdat, op_32, op_pc, SSE_UNOP_RSQRTPS, 0);
}

uint32_t
ropSSE_RCPPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_unop(block, ir, fetchdat, op_32, op_pc, SSE_UNOP_RCPPS, 0);
}

uint32_t
ropSSE_ANDPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_ANDPS, 0);
}

uint32_t
ropSSE_ANDNPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_ANDNPS, 0);
}

uint32_t
ropSSE_ORPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_ORPS, 0);
}

uint32_t
ropSSE_XORPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_XORPS, 0);
}

uint32_t
ropSSE_ADDPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_ADDPS, 1);
}

uint32_t
ropSSE_MULPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MULPS, 1);
}

uint32_t
ropSSE_SUBPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_SUBPS, 1);
}

uint32_t
ropSSE_MINPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MINPS, 1);
}

uint32_t
ropSSE_DIVPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_DIVPS, 1);
}

uint32_t
ropSSE_MAXPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_packed_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MAXPS, 1);
}

uint32_t
ropSSE_CMPPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     dest_reg = (fetchdat >> 3) & 7;
    uint8_t imm;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if ((cpu_cur_status & CPU_STATUS_SSE_NONDEF) || (block->flags & CODEBLOCK_NO_IMMEDIATES))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        imm         = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_CMPPS | ((uint32_t) imm << 8));
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_temp0_X, 1, 1);
        imm = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_X, SSE_BINOP_CMPPS | ((uint32_t) imm << 8));
    }
    return op_pc + 2;
}

uint32_t
ropSSE_SHUFPS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     dest_reg = (fetchdat >> 3) & 7;
    uint8_t imm;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (block->flags & CODEBLOCK_NO_IMMEDIATES)
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        imm         = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_SHUFPS | ((uint32_t) imm << 8));
    } else {
        sse_load_128(block, ir, fetchdat, op_32, &op_pc, IREG_temp0_X, 1, 1);
        imm = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_X, SSE_BINOP_SHUFPS | ((uint32_t) imm << 8));
    }
    return op_pc + 2;
}

/* F3 0F scalar single-precision instructions */

uint32_t
ropSSE_MOVSS_xmm_rm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_MOVSS);
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 0);
        uop_SSE_LANE1(ir, IREG_XMM(dest_reg), IREG_temp0, SSE_LANE_LOAD_LO32_ZERO);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_MOVSS_rm_xmm(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int src_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int dest_reg = fetchdat & 7;
        if (dest_reg != src_reg)
            uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_MOVSS);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_write(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 3);
        uop_SSE_LANE1(ir, IREG_temp0, IREG_XMM(src_reg), SSE_LANE_EXTRACT_LO32);
        uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_CVTSI2SS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (cpu_cur_status & CPU_STATUS_SSE_NONDEF)
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_32(src_reg), SSE_LANE_CVTSI2SS);
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 0);
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0, SSE_LANE_CVTSI2SS);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_SQRTSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_SQRTSS, 1);
}

uint32_t
ropSSE_RSQRTSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_RSQRTSS, 0);
}

uint32_t
ropSSE_RCPSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_RCPSS, 0);
}

uint32_t
ropSSE_ADDSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_ADDSS, 1);
}

uint32_t
ropSSE_MULSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MULSS, 1);
}

uint32_t
ropSSE_SUBSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_SUBSS, 1);
}

uint32_t
ropSSE_MINSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MINSS, 1);
}

uint32_t
ropSSE_DIVSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_DIVSS, 1);
}

uint32_t
ropSSE_MAXSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_scalar_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_MAXSS, 1);
}

uint32_t
ropSSE_CMPSS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     dest_reg = (fetchdat >> 3) & 7;
    uint8_t imm;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if ((cpu_cur_status & CPU_STATUS_SSE_NONDEF) || (block->flags & CODEBLOCK_NO_IMMEDIATES))
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        imm         = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_XMM(src_reg), SSE_BINOP_CMPSS | ((uint32_t) imm << 8));
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 1);
        imm = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_LANE1(ir, IREG_temp0_X, IREG_temp0, SSE_LANE_LOAD_LO32_ZERO);
        uop_SSE_BINOP(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_X, SSE_BINOP_CMPSS | ((uint32_t) imm << 8));
    }
    return op_pc + 2;
}

static uint32_t
sse_comiss_common(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, int is_comiss)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (cpu_cur_status & CPU_STATUS_SSE_NONDEF)
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_LANE2(ir, IREG_temp0, IREG_XMM(dest_reg), IREG_XMM(src_reg), is_comiss ? SSE_LANE_COMISS : SSE_LANE_UCOMISS);
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 0);
        uop_SSE_LANE1(ir, IREG_temp0_X, IREG_temp0, SSE_LANE_LOAD_LO32_ZERO);
        uop_SSE_LANE2(ir, IREG_temp0, IREG_XMM(dest_reg), IREG_temp0_X, is_comiss ? SSE_LANE_COMISS : SSE_LANE_UCOMISS);
    }
    uop_AND_IMM(ir, IREG_flags, IREG_flags, (uint16_t) ~(V_FLAG | N_FLAG | A_FLAG | Z_FLAG | P_FLAG | C_FLAG));
    uop_OR(ir, IREG_flags, IREG_flags, IREG_temp0_W);
    codegen_flags_unknown_from(ir);
    codegen_flags_changed = 1;
    return op_pc + 1;
}

uint32_t
ropSSE_UCOMISS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_comiss_common(block, ir, fetchdat, op_32, op_pc, 0);
}

uint32_t
ropSSE_COMISS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_comiss_common(block, ir, fetchdat, op_32, op_pc, 1);
}

static uint32_t
sse_cvtss2si_common(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t lane_op)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (cpu_cur_status & CPU_STATUS_SSE_NONDEF)
        return 0;
    if (((fetchdat & 0xc0) != 0xc0) && !(op_32 & 0x200))
        return 0;

    uop_SSE_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_LANE1(ir, IREG_32(dest_reg), IREG_XMM(src_reg), lane_op);
    } else {
        sse_load_32(block, ir, fetchdat, op_32, &op_pc, IREG_temp0, 0);
        uop_SSE_LANE1(ir, IREG_temp0_X, IREG_temp0, SSE_LANE_LOAD_LO32_ZERO);
        uop_SSE_LANE1(ir, IREG_32(dest_reg), IREG_temp0_X, lane_op);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_CVTTSS2SI(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_cvtss2si_common(block, ir, fetchdat, op_32, op_pc, SSE_LANE_CVTTSS2SI);
}

uint32_t
ropSSE_CVTSS2SI(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_cvtss2si_common(block, ir, fetchdat, op_32, op_pc, SSE_LANE_CVTSS2SI);
}

uint32_t
ropSSE_CVTPI2PS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (cpu_cur_status & CPU_STATUS_SSE_NONDEF)
        return 0;

    uop_SSE_ENTER(ir);
    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_MM(src_reg), SSE_LANE_CVTPI2PS);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_SSE_LANE2(ir, IREG_XMM(dest_reg), IREG_XMM(dest_reg), IREG_temp0_Q, SSE_LANE_CVTPI2PS);
    }
    return op_pc + 1;
}

static uint32_t
sse_cvtps2pi_common(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t lane_op)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if (cpu_cur_status & CPU_STATUS_SSE_NONDEF)
        return 0;

    uop_SSE_ENTER(ir);
    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_LANE1(ir, IREG_MM(dest_reg), IREG_XMM(src_reg), lane_op);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_SSE_LANE1(ir, IREG_MM(dest_reg), IREG_temp0_Q, lane_op);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_CVTTPS2PI(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_cvtps2pi_common(block, ir, fetchdat, op_32, op_pc, SSE_LANE_CVTTPS2PI);
}

uint32_t
ropSSE_CVTPS2PI(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return sse_cvtps2pi_common(block, ir, fetchdat, op_32, op_pc, SSE_LANE_CVTPS2PI);
}

uint32_t
ropSSE_0FAE(codeblock_t *block, UNUSED(ir_data_t *ir), UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    /* Compile SFENCE (0F AE /7 mod=3) as a zero-overhead no-op; leave
       FXSAVE/FXRSTOR/LDMXCSR/STMXCSR in the interpreter. */
    if (!cpu_has_feature(CPU_FEATURE_SSE) || ((fetchdat & 0xf8) != 0xf8))
        return 0;

    codegen_mark_code_present(block, cs + op_pc, 1);
    return op_pc + 1;
}

/* MMX2 integer extensions */

static uint32_t
mmx2_binop(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, uint32_t binop)
{
    int dest_reg = (fetchdat >> 3) & 7;

    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        uop_SSE_BINOP(ir, IREG_MM(dest_reg), IREG_MM(dest_reg), IREG_MM(src_reg), binop);
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_SSE_BINOP(ir, IREG_MM(dest_reg), IREG_MM(dest_reg), IREG_temp0_Q, binop);
    }
    return op_pc + 1;
}

uint32_t
ropSSE_PSHUFW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     dest_reg = (fetchdat >> 3) & 7;
    uint8_t imm;

    if (!cpu_has_feature(CPU_FEATURE_SSE) || (block->flags & CODEBLOCK_NO_IMMEDIATES))
        return 0;

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        imm         = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_UNOP(ir, IREG_MM(dest_reg), IREG_MM(src_reg), SSE_UNOP_PSHUFW | ((uint32_t) imm << 8));
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_fetch_walk_mark(block, cs + op_pc + 1, 1);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
        uop_MEM_LOAD_REG(ir, IREG_temp0_Q, ireg_seg_base(target_seg), IREG_eaaddr);
        imm = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_UNOP(ir, IREG_MM(dest_reg), IREG_temp0_Q, SSE_UNOP_PSHUFW | ((uint32_t) imm << 8));
    }
    return op_pc + 2;
}

uint32_t
ropSSE_PINSRW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     dest_reg = (fetchdat >> 3) & 7;
    uint8_t imm;

    if (!cpu_has_feature(CPU_FEATURE_SSE) || (block->flags & CODEBLOCK_NO_IMMEDIATES))
        return 0;

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    if ((fetchdat & 0xc0) == 0xc0) {
        int src_reg = fetchdat & 7;
        imm         = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_LANE2(ir, IREG_MM(dest_reg), IREG_MM(dest_reg), IREG_32(src_reg), SSE_LANE_PINSRW | ((uint32_t) (imm & 3u) << 8));
    } else {
        x86seg *target_seg;
        uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
        target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
        codegen_fetch_walk_mark(block, cs + op_pc + 1, 1);
        codegen_check_seg_read(block, ir, target_seg);
        CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 1);
        uop_MEM_LOAD_REG(ir, IREG_temp0_W, ireg_seg_base(target_seg), IREG_eaaddr);
        uop_MOVZX(ir, IREG_temp0, IREG_temp0_W);
        imm = fastreadb(cs + op_pc + 1);
        codegen_mark_code_present(block, cs + op_pc + 1, 1);
        uop_SSE_LANE2(ir, IREG_MM(dest_reg), IREG_MM(dest_reg), IREG_temp0, SSE_LANE_PINSRW | ((uint32_t) (imm & 3u) << 8));
    }
    return op_pc + 2;
}

uint32_t
ropSSE_PEXTRW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!cpu_has_feature(CPU_FEATURE_SSE) || (block->flags & CODEBLOCK_NO_IMMEDIATES))
        return 0;
    if ((fetchdat & 0xc0) != 0xc0)
        return 0;

    int     dest_reg = (fetchdat >> 3) & 7;
    int     src_reg  = fetchdat & 7;
    uint8_t imm      = fastreadb(cs + op_pc + 1);

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    codegen_mark_code_present(block, cs + op_pc + 1, 1);
    uop_SSE_LANE1(ir, IREG_32(dest_reg), IREG_MM(src_reg), SSE_LANE_PEXTRW | ((uint32_t) (imm & 3u) << 8));
    return op_pc + 2;
}

uint32_t
ropSSE_PMOVMSKB(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!cpu_has_feature(CPU_FEATURE_SSE))
        return 0;
    if ((fetchdat & 0xc0) != 0xc0)
        return 0;

    int dest_reg = (fetchdat >> 3) & 7;
    int src_reg  = fetchdat & 7;

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    uop_SSE_LANE1(ir, IREG_32(dest_reg), IREG_MM(src_reg), SSE_LANE_PMOVMSKB);
    return op_pc + 1;
}

uint32_t
ropSSE_PMINUB(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PMINUB);
}

uint32_t
ropSSE_PMAXUB(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PMAXUB);
}

uint32_t
ropSSE_PAVGB(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PAVGB);
}

uint32_t
ropSSE_PAVGW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PAVGW);
}

uint32_t
ropSSE_PMULHUW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PMULHUW);
}

uint32_t
ropSSE_MOVNTQ(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    int     src_reg = (fetchdat >> 3) & 7;
    x86seg *target_seg;

    if (!cpu_has_feature(CPU_FEATURE_SSE) || ((fetchdat & 0xc0) == 0xc0))
        return 0;

    uop_MMX_ENTER(ir);
    codegen_mark_code_present(block, cs + op_pc, 1);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_write(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 7);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_MM(src_reg));
    return op_pc + 1;
}

uint32_t
ropSSE_PMINSW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PMINSW);
}

uint32_t
ropSSE_PMAXSW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PMAXSW);
}

uint32_t
ropSSE_PSADBW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return mmx2_binop(block, ir, fetchdat, op_32, op_pc, SSE_BINOP_PSADBW);
}

#else

#    define SSE_STUB(name) \
        uint32_t name(UNUSED(codeblock_t *block), UNUSED(ir_data_t *ir), UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), UNUSED(uint32_t op_pc)) { return 0; }

SSE_STUB(ropSSE_MOVUPS_xmm_rm)
SSE_STUB(ropSSE_MOVUPS_rm_xmm)
SSE_STUB(ropSSE_MOVLPS_MOVHLPS)
SSE_STUB(ropSSE_MOVLPS_m_xmm)
SSE_STUB(ropSSE_UNPCKLPS)
SSE_STUB(ropSSE_UNPCKHPS)
SSE_STUB(ropSSE_MOVHPS_MOVLHPS)
SSE_STUB(ropSSE_MOVHPS_m_xmm)
SSE_STUB(ropSSE_PREFETCH)
SSE_STUB(ropSSE_MOVAPS_xmm_rm)
SSE_STUB(ropSSE_MOVAPS_rm_xmm)
SSE_STUB(ropSSE_MOVNTPS)
SSE_STUB(ropSSE_MOVMSKPS)
SSE_STUB(ropSSE_SQRTPS)
SSE_STUB(ropSSE_RSQRTPS)
SSE_STUB(ropSSE_RCPPS)
SSE_STUB(ropSSE_ANDPS)
SSE_STUB(ropSSE_ANDNPS)
SSE_STUB(ropSSE_ORPS)
SSE_STUB(ropSSE_XORPS)
SSE_STUB(ropSSE_ADDPS)
SSE_STUB(ropSSE_MULPS)
SSE_STUB(ropSSE_SUBPS)
SSE_STUB(ropSSE_MINPS)
SSE_STUB(ropSSE_DIVPS)
SSE_STUB(ropSSE_MAXPS)
SSE_STUB(ropSSE_CMPPS)
SSE_STUB(ropSSE_SHUFPS)
SSE_STUB(ropSSE_MOVSS_xmm_rm)
SSE_STUB(ropSSE_MOVSS_rm_xmm)
SSE_STUB(ropSSE_CVTSI2SS)
SSE_STUB(ropSSE_SQRTSS)
SSE_STUB(ropSSE_RSQRTSS)
SSE_STUB(ropSSE_RCPSS)
SSE_STUB(ropSSE_ADDSS)
SSE_STUB(ropSSE_MULSS)
SSE_STUB(ropSSE_SUBSS)
SSE_STUB(ropSSE_MINSS)
SSE_STUB(ropSSE_DIVSS)
SSE_STUB(ropSSE_MAXSS)
SSE_STUB(ropSSE_CMPSS)
SSE_STUB(ropSSE_UCOMISS)
SSE_STUB(ropSSE_COMISS)
SSE_STUB(ropSSE_CVTTSS2SI)
SSE_STUB(ropSSE_CVTSS2SI)
SSE_STUB(ropSSE_CVTPI2PS)
SSE_STUB(ropSSE_CVTTPS2PI)
SSE_STUB(ropSSE_CVTPS2PI)
SSE_STUB(ropSSE_0FAE)
SSE_STUB(ropSSE_PSHUFW)
SSE_STUB(ropSSE_PINSRW)
SSE_STUB(ropSSE_PEXTRW)
SSE_STUB(ropSSE_PMOVMSKB)
SSE_STUB(ropSSE_PMINUB)
SSE_STUB(ropSSE_PMAXUB)
SSE_STUB(ropSSE_PAVGB)
SSE_STUB(ropSSE_PAVGW)
SSE_STUB(ropSSE_PMULHUW)
SSE_STUB(ropSSE_MOVNTQ)
SSE_STUB(ropSSE_PMINSW)
SSE_STUB(ropSSE_PMAXSW)
SSE_STUB(ropSSE_PSADBW)

#endif
