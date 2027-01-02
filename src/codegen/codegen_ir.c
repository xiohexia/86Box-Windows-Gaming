#include <stdint.h>
#include <string.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/mem_fastmem.h>
#include <86box/plat_unused.h>

#include "codegen.h"
#include "codegen_allocator.h"
#include "codegen_backend.h"
#include "codegen_ir.h"
#include "codegen_accumulate.h"
#include "codegen_reg.h"
#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
#    include "codegen_link.h"
#endif
#include "x86.h"
#include "x87_sf.h"
#include "x87.h"
#include "x86_flags.h"
#include "x86seg_common.h"
#include "x86seg.h"
#include "codegen_ops_helpers.h"
#include "codegen_ops_jit_wrappers.h"

extern int       has_ea;
static ir_data_t ir_block;

static int codegen_unroll_start;
static int codegen_unroll_count;
static int codegen_unroll_first_instruction;
static int codegen_unroll_branch;

extern int codegen_get_loop_timing(int first_instruction);
extern int x87_dyn_fdiv(uint32_t imm);
extern int x87_dyn_fdiv_rc(uint32_t imm);
extern int x87_dyn_ftst_nan(uint32_t imm);
extern int x87_legacy_pending(void);
extern int x87_legacy_pending_entry(void);

#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
/*Per uop, 1 for the inline ES test codegen_generate_call adds in front of a
  no-wait x87 instruction's FERR# call (and its copies in an unrolled loop):
  left out of what decides the unrolling and of the dead-flags pass's joins,
  so that both decide as they did with the bare call. Cleared up to
  uncounted_end as a block starts*/
static uint8_t codegen_uop_uncounted[UOP_NR_MAX];
static int     uncounted_end;

void
codegen_ir_set_uncounted(int c)
{
    codegen_uop_uncounted[c] = 1;
    if (c >= uncounted_end)
        uncounted_end = c + 1;
}

int
codegen_ir_uncounted_since(ir_data_t *ir, int start)
{
    int nr = 0;

    for (int c = start; c < ir->wr_pos; c++)
        nr += codegen_uop_uncounted[c];
    return nr;
}
#endif

ir_data_t *
codegen_ir_init(void)
{
    ir_block.wr_pos       = 0;
    ir_block.nr_jump_uops = 0;
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
    memset(codegen_uop_uncounted, 0, uncounted_end);
    uncounted_end = 0;
#endif

    codegen_unroll_count = 0;
    codegen_accumulate_begin();
    codegen_exit_end_charge_clear();

    return &ir_block;
}

int
codegen_ir_unrolling(void)
{
    return codegen_unroll_count;
}

void
codegen_ir_set_unroll(int count, int start, int first_instruction)
{
    codegen_unroll_count             = count;
    codegen_unroll_start             = start;
    codegen_unroll_first_instruction = first_instruction;
    codegen_unroll_branch            = ir_block.wr_pos;
}

static void
duplicate_uop(ir_data_t *ir, uop_t *uop, int offset)
{
    uop_t *new_uop = uop_alloc_unroll(ir, uop->type);

    if (!ir_reg_is_invalid(uop->src_reg_a))
        new_uop->src_reg_a = codegen_reg_read(uop->src_reg_a.reg);
    if (!ir_reg_is_invalid(uop->src_reg_b))
        new_uop->src_reg_b = codegen_reg_read(uop->src_reg_b.reg);
    if (!ir_reg_is_invalid(uop->src_reg_c))
        new_uop->src_reg_c = codegen_reg_read(uop->src_reg_c.reg);
    if (!ir_reg_is_invalid(uop->dest_reg_a))
        new_uop->dest_reg_a = codegen_reg_write(uop->dest_reg_a.reg, ir->wr_pos - 1);

    new_uop->type      = uop->type;
    new_uop->imm_data  = uop->imm_data;
    new_uop->imm_data2 = uop->imm_data2;
    new_uop->p         = uop->p;
    new_uop->pc        = uop->pc;
    new_uop->mem_off     = uop->mem_off;
    new_uop->mem_seg     = uop->mem_seg;
    new_uop->mem_align16 = uop->mem_align16;
    new_uop->is_a16      = uop->is_a16;
    new_uop->late_limits = uop->late_limits;

    if (uop->jump_dest_uop != -1) {
        new_uop->jump_dest_uop = uop->jump_dest_uop + offset;
    }
}

/*A copy of a flag read compiled in place of a call (codegen_flags_read_t).
  Where the loop starts after the uop that set the flags op it was compiled
  for, the copy runs after the loop's own flag changes and calls the
  function, as the copy of the call would. Otherwise it is the same uop,
  with the call's effects on the counts: its reads uncounted, the registers
  marked as the copy of the call's barrier marks them. Returns the register
  the next uop must test in place of the one it tests (a pair whose copy
  calls func), -1 when the next uop is copied as it is*/
static int
duplicate_flags_read(ir_data_t *ir, uop_t *uop, const codegen_flags_read_t *rd)
{
    if ((rd->producer >= 0) && (rd->producer < codegen_unroll_start)) {
#if defined __aarch64__ || defined _M_ARM64 || defined __amd64__ || defined _M_X64
        const uint32_t type = UOP_CALL_FUNC_RESULT_ORDERED;
#else
        const uint32_t type = UOP_CALL_FUNC_RESULT;
#endif
        const int dest    = rd->pair ? IREG_GET_REG(uop->dest_reg_a.reg) : uop->dest_reg_a.reg;
        uop_t    *new_uop = uop_alloc_unroll(ir, type);

        new_uop->dest_reg_a = codegen_reg_write(dest, ir->wr_pos - 1);
        new_uop->type       = type;
        new_uop->imm_data   = 0;
        new_uop->imm_data2  = uop->imm_data2;
        new_uop->p          = rd->func;
        new_uop->pc         = uop->pc;
#if defined __ARM_EABI__ || defined _ARM_ || defined _M_ARM || defined __aarch64__ || defined _M_ARM64 || defined __loongarch_lp64
        new_uop->is_a16 = 0;
#endif
        return rd->pair ? dest : -1;
    }
    codegen_reg_mark_as_required();
    if (!ir_reg_is_invalid(uop->src_reg_a))
        codegen_reg_read_uncounted(uop->src_reg_a.reg);
    if (!ir_reg_is_invalid(uop->src_reg_b))
        codegen_reg_read_uncounted(uop->src_reg_b.reg);
    duplicate_uop(ir, uop, 0);
    return -1;
}

#ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
/*An order barrier whose C, if any, reads none of the guest's state on the
  way on, and whose only branch leaves the block for a fault: an access, or
  a check that branches to a fault route. Everything else that orders (the
  ordered calls, the REP routine, the SMI and x87 exits, the jumps whose
  join expects memory current) keeps the full flush.*/
static int
codegen_uop_is_lazy(const uop_t *uop)
{
    switch (uop->type & UOP_MASK) {
        case UOP_MEM_LOAD_ABS & UOP_MASK:
        case UOP_MEM_LOAD_REG & UOP_MASK:
        case UOP_MEM_LOAD_REG_EA & UOP_MASK:
        case UOP_MEM_LOAD_SINGLE & UOP_MASK:
        case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
        case UOP_MEM_STORE_ABS & UOP_MASK:
        case UOP_MEM_STORE_REG & UOP_MASK:
        case UOP_MEM_STORE_IMM_8 & UOP_MASK:
        case UOP_MEM_STORE_IMM_16 & UOP_MASK:
        case UOP_MEM_STORE_IMM_32 & UOP_MASK:
        case UOP_MEM_STORE_SINGLE & UOP_MASK:
        case UOP_MEM_STORE_DOUBLE & UOP_MASK:
            return 1;

        case UOP_CMP_JNWITHIN & UOP_MASK:
        case UOP_CMP_JNWITHIN_TOP & UOP_MASK:
        case UOP_CMP_IMM_JZ & UOP_MASK:
        case UOP_CMP_JB & UOP_MASK:
        case UOP_CMP_JNBE & UOP_MASK:
        case UOP_CMN_IMM_JC & UOP_MASK:
            return (uop->p == codegen_gpf_rout) || (uop->p == codegen_ss_rout) || (uop->p == codegen_exit_rout);

#ifdef CODEGEN_BACKEND_HAS_DIV32_UOPS
        case UOP_DIV32 & UOP_MASK:
        case UOP_IDIV32 & UOP_MASK:
            return (uop->p == codegen_de_rout);
#endif

        default:
            return 0;
    }
}
#endif

/*Flags rebuilds whose result nothing can see, left out of the block once it
  is generated and unrolled: the C rebuild calls (with the reload of flags
  and the flags_op write after them) and the inline rebuilds of
  codegen_flags_rebuild_known(). A rebuild writes some bits of flags and,
  unless it only rebuilds CF, sets flags_op to FLAGS_UNKNOWN. It is left out
  when, on every path on from it:
  - (flags_op written) no uop can see flags_op before a later uop writes it;
  - (flags) each bit it wrote is rewritten without being read, or is one the
    flags op written after it computes from flags_res/op1/op2 alone, before
    anything can read that bit. When the flags op changes, the bits the old
    op computed and the new one does not are rewritten first, so such a bit
    never shows the rebuild's value again.
  A memory access, a C call, any exit, the block end and every read of flags
  or flags_op count as reads; an AND, OR or XOR of flags with itself keeps
  the bits in place. A uop an in-block jump may skip only narrows what is
  known. A rebuild between a jump and its destination stays, and so does a
  call that is the first full barrier after a join: the join counts on it.*/
enum {
    FLAGS_SITE_CALL_FULL,
    FLAGS_SITE_CALL_C,
    FLAGS_SITE_CALL_ZPNA,
    FLAGS_SITE_INLINE,
    FLAGS_SITE_READ,
    FLAGS_SITE_SHIFT_CL
};

#define FLAGS_SITE_MAX 1024
static struct {
    int      start;
    int      end;
    int      kind;
    int      valid;
    int      kept;
    int      removed;
    uint16_t written;
    uint8_t  writes_op;
} flags_site[FLAGS_SITE_MAX];
static int     flags_site_nr;
/*Per uop: 1 + the site it belongs to*/
static int16_t flags_site_of[UOP_NR_MAX];
static uint8_t flags_jump_dest[UOP_NR_MAX];
/*Per uop, noted before the dead list removes any: 1 + the op of a MOV_IMM
  of flags_op, -1 for any other write of flags_op, 0 otherwise*/
static int16_t flags_op_write[UOP_NR_MAX];

#define FLAGS_UNROLL_MAX 16
static int flags_unroll_off[FLAGS_UNROLL_MAX];
static int flags_unroll_nr;

/*The bits of flags the op computes from flags_res/op1/op2 alone*/
static uint16_t
flags_op_computes(int op)
{
    switch (op) {
        case FLAGS_ZN8:
        case FLAGS_ZN16:
        case FLAGS_ZN32:
        case FLAGS_ADD8:
        case FLAGS_ADD16:
        case FLAGS_ADD32:
        case FLAGS_SUB8:
        case FLAGS_SUB16:
        case FLAGS_SUB32:
        case FLAGS_SHL8:
        case FLAGS_SHL16:
        case FLAGS_SHL32:
        case FLAGS_SHR8:
        case FLAGS_SHR16:
        case FLAGS_SHR32:
        case FLAGS_SAR8:
        case FLAGS_SAR16:
        case FLAGS_SAR32:
        case FLAGS_ADC8:
        case FLAGS_ADC16:
        case FLAGS_ADC32:
        case FLAGS_SBC8:
        case FLAGS_SBC16:
        case FLAGS_SBC32:
        case FLAGS_SHRD16:
        case FLAGS_SHRD32:
            return 0x8d5;
        case FLAGS_INC8:
        case FLAGS_INC16:
        case FLAGS_INC32:
        case FLAGS_DEC8:
        case FLAGS_DEC16:
        case FLAGS_DEC32:
            return 0x8d5 & ~C_FLAG;
        case FLAGS_ROL8:
        case FLAGS_ROL16:
        case FLAGS_ROL32:
        case FLAGS_ROR8:
        case FLAGS_ROR16:
        case FLAGS_ROR32:
            return C_FLAG | V_FLAG;
        default:
            return 0;
    }
}

static void
codegen_flags_dead_note_ops(ir_data_t *ir)
{
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *uop = &ir->uops[c];

        flags_op_write[c] = 0;
        if (ir_reg_is_invalid(uop->dest_reg_a) || (IREG_GET_REG(uop->dest_reg_a.reg) != IREG_GET_REG(IREG_flags_op)))
            continue;
        if (((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)) && reg_is_native_size(uop->dest_reg_a) && (uop->imm_data <= FLAGS_SHRD32))
            flags_op_write[c] = 1 + (int) uop->imm_data;
        else
            flags_op_write[c] = -1;
    }
}

static int
ir_reg_is(ir_reg_t ir_reg, int reg)
{
    return !ir_reg_is_invalid(ir_reg) && (IREG_GET_REG(ir_reg.reg) == IREG_GET_REG(reg));
}

/*How a uop outside the sites meets flags: 0 not at all, 1 reads flags or
  flags_op, 2 keeps every bit of flags in place, 3 clears the bits of flags
  not in *keep, 4 writes the whole of flags*/
static int
flags_dead_use(const uop_t *uop, uint16_t *keep)
{
    uint32_t t   = uop->type & UOP_MASK;
    int      dst = ir_reg_is(uop->dest_reg_a, IREG_flags);
    int      a   = ir_reg_is(uop->src_reg_a, IREG_flags);
    int      b   = ir_reg_is(uop->src_reg_b, IREG_flags);
    int      c   = ir_reg_is(uop->src_reg_c, IREG_flags);

    /*ADD_DF_STEP reads only D_FLAG (bit 10), never arithmetic flags 0x8d5*/
    if (t == (UOP_ADD_DF_STEP & UOP_MASK))
        return 0;

    if ((t == (UOP_MOV_REG_PTR & UOP_MASK)) || (t == (UOP_MOVZX_REG_PTR_8 & UOP_MASK)) || (t == (UOP_MOVZX_REG_PTR_16 & UOP_MASK))) {
        if ((uop->p == (void *) &cpu_state.flags) || (uop->p == (void *) &cpu_state.flags_op))
            return 1;
    }
    if (ir_reg_is(uop->src_reg_a, IREG_flags_op) || ir_reg_is(uop->src_reg_b, IREG_flags_op) || ir_reg_is(uop->src_reg_c, IREG_flags_op))
        return 1;
    if (!dst && !a && !b && !c)
        return 0;
    if (dst && reg_is_native_size(uop->dest_reg_a) && a && !b && !c) {
        if (t == (UOP_AND_IMM & UOP_MASK)) {
            *keep = (uint16_t) uop->imm_data;
            return 3;
        }
        if ((t == (UOP_OR_IMM & UOP_MASK)) || (t == (UOP_XOR_IMM & UOP_MASK)) || (t == (UOP_OR & UOP_MASK)))
            return 2;
    }
    if (dst && reg_is_native_size(uop->dest_reg_a) && !a && !b && !c)
        return 4;
    return 1;
}

static int
flags_site_left_out(int s)
{
    return !flags_site[s].valid || flags_site[s].removed;
}

/*Whether site s can be left out (section comment above)*/
static int
flags_site_is_dead(ir_data_t *ir, int s)
{
    uint16_t vis    = flags_site[s].written;
    uint16_t shadow = 0;
    int      op     = flags_site[s].writes_op ? FLAGS_UNKNOWN : -1;
    int      pend   = -1;
    /*Until flags_op is written on every path*/
    int      op_pending = (op == FLAGS_UNKNOWN);

    for (int c = flags_site[s].end; c < ir->wr_pos; c++) {
        const uop_t *uop = &ir->uops[c];
        uint32_t     t   = uop->type & UOP_MASK;
        int          new_op;
        int          r;

#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        /*The FERR# test touches no flags state and its branch skips only
          the call: passed over, as the bare call was*/
        if (codegen_uop_uncounted[c])
            continue;
#endif
        if (flags_site_of[c]) {
            int      s2   = flags_site_of[c] - 1;
            int      k2   = flags_site[s2].kind;
            int      at   = flags_site[s2].start;
            uint16_t w    = 0;
            int      sets = 0;

            c = flags_site[s2].end - 1;
            if (!flags_site[s2].valid)
                continue;
            if (k2 == FLAGS_SITE_READ) {
                if (op_pending || (vis & ~shadow & flags_site[s2].written))
                    return 0;
                continue;
            }
            if (k2 == FLAGS_SITE_SHIFT_CL) {
                if (!flags_site_left_out(s2)) {
                    shadow = 0;
                    op     = -1;
                }
                continue;
            }
            if (op_pending) {
                if (flags_site_left_out(s2))
                    continue;
                return 0;
            }
            if (k2 == FLAGS_SITE_INLINE) {
                /*Its bits come from the op it was compiled for*/
                w    = flags_site[s2].written;
                sets = flags_site[s2].writes_op;
            } else if ((op >= 0) && (op != FLAGS_UNKNOWN)) {
                /*Only the bits the op computes are new: the rest are
                  read from flags and written back as they were*/
                w    = flags_op_computes(op) & flags_site[s2].written;
                sets = (k2 != FLAGS_SITE_CALL_C);
            } else {
                /*No op pending, or not known: a call that may change
                  nothing passes the bits on while it is kept*/
                if (!flags_site_left_out(s2) && (vis & ~shadow))
                    return 0;
                sets = (k2 != FLAGS_SITE_CALL_C);
            }
            if (at >= pend)
                vis &= ~w;
            if (sets) {
                if (at >= pend) {
                    shadow = 0;
                    op     = FLAGS_UNKNOWN;
                } else {
                    shadow = 0;
                    op     = (op == FLAGS_UNKNOWN) ? op : -1;
                }
            }
            if (!(vis & ~shadow))
                return 1;
            continue;
        }
        new_op = flags_op_write[c] ? ((flags_op_write[c] > 0) ? (flags_op_write[c] - 1) : -1) : -2;
        if (new_op != -2) {
            uint16_t computes = (new_op < 0) ? 0 : flags_op_computes(new_op);

            if (c >= pend) {
                shadow     = computes;
                op         = new_op;
                op_pending = 0;
            } else {
                shadow &= computes;
                op = (op == new_op) ? op : -1;
            }
            if (!op_pending && !(vis & ~shadow))
                return 1;
            if ((t == UOP_INVALID) || (flags_op_write[c] > 0))
                continue;
        }
        if (t == UOP_INVALID)
            continue;
        {
            uint16_t keep = 0xffff;

            switch (flags_dead_use(uop, &keep)) {
                case 1:
                    if (op_pending || (vis & ~shadow))
                        return 0;
                    break;
                case 3:
                    if (c >= pend)
                        vis &= keep;
                    break;
                case 4:
                    if (c >= pend)
                        vis = 0;
                    break;
                default:
                    break;
            }
            if (!op_pending && !(vis & ~shadow))
                return 1;
        }
        if ((uop->type & UOP_TYPE_JUMP) && (uop->jump_dest_uop >= 0)) {
            if (uop->jump_dest_uop > pend)
                pend = uop->jump_dest_uop;
            continue;
        }
        switch (t) {
            case UOP_LOAD_FUNC_ARG_0 & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_1 & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_2 & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_3 & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_0_IMM & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_1_IMM & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_2_IMM & UOP_MASK:
            case UOP_LOAD_FUNC_ARG_3_IMM & UOP_MASK:
            case UOP_NOP_BARRIER & UOP_MASK:
            case UOP_MEM_LOAD_ABS & UOP_MASK:
            case UOP_MEM_LOAD_REG & UOP_MASK:
            case UOP_MEM_LOAD_REG_EA & UOP_MASK:
            case UOP_MEM_LOAD_SINGLE & UOP_MASK:
            case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
            case UOP_MEM_STORE_ABS & UOP_MASK:
            case UOP_MEM_STORE_REG & UOP_MASK:
            case UOP_MEM_STORE_IMM_8 & UOP_MASK:
            case UOP_MEM_STORE_IMM_16 & UOP_MASK:
            case UOP_MEM_STORE_IMM_32 & UOP_MASK:
            case UOP_MEM_STORE_SINGLE & UOP_MASK:
            case UOP_MEM_STORE_DOUBLE & UOP_MASK:
                r = 0;
                break;
            case UOP_CALL_INSTRUCTION_FUNC & UOP_MASK:
            case UOP_CALL_FUNC & UOP_MASK:
            case UOP_CALL_FUNC_ORDERED & UOP_MASK:
            case UOP_CALL_FUNC_RESULT & UOP_MASK:
            case UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK:
            case UOP_LOAD_SEG & UOP_MASK:
            case UOP_CALL_REP_STRING & UOP_MASK:
                r = 1;
                break;
            default:
                r = !!(uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER));
                break;
        }
        if (r && (op_pending || (vis & ~shadow)))
            return 0;
    }
    return !op_pending && !(vis & ~shadow);
}

static void
flags_site_add(int start, int end, int kind, uint16_t written, int writes_op)
{
    if (flags_site_nr == FLAGS_SITE_MAX)
        return;
    flags_site[flags_site_nr].start     = start;
    flags_site[flags_site_nr].end       = end;
    flags_site[flags_site_nr].kind      = kind;
    flags_site[flags_site_nr].written   = written;
    flags_site[flags_site_nr].writes_op = (uint8_t) (writes_op != 0);
    flags_site_nr++;
}

static void
flags_dead_unread(ir_reg_t ir_reg)
{
    if (!ir_reg_is_invalid(ir_reg))
        reg_version[IREG_GET_REG(ir_reg.reg)][ir_reg.version].refcount--;
}

/*Leaves site s out: every uop goes but the last write of flags, which
  becomes a move from the version before the site, so the uops after it read
  the value they would have read had the site changed nothing. 0, changing
  nothing, when a value the site makes is read after it some other way*/
static int
flags_site_remove(ir_data_t *ir, int s)
{
    int last_flags  = -1;
    int first_flags = -1;
    int before;

    for (int c = flags_site[s].start; c < flags_site[s].end; c++) {
        const uop_t *uop = &ir->uops[c];

        if (ir_reg_is(uop->dest_reg_a, IREG_flags)) {
            if (first_flags < 0)
                first_flags = c;
            if ((uop->type & UOP_MASK) != UOP_INVALID)
                last_flags = c;
        }
        if (((uop->type & UOP_MASK) == UOP_INVALID) || ir_reg_is_invalid(uop->dest_reg_a) || ir_reg_is(uop->dest_reg_a, IREG_flags))
            continue;
        {
            int reads = 0;

            for (int d = c + 1; d < flags_site[s].end; d++) {
                const uop_t *u = &ir->uops[d];

                if ((u->type & UOP_MASK) == UOP_INVALID)
                    continue;
                if (!ir_reg_is_invalid(u->src_reg_a) && (IREG_GET_REG(u->src_reg_a.reg) == IREG_GET_REG(uop->dest_reg_a.reg)) && (u->src_reg_a.version == uop->dest_reg_a.version))
                    reads++;
                if (!ir_reg_is_invalid(u->src_reg_b) && (IREG_GET_REG(u->src_reg_b.reg) == IREG_GET_REG(uop->dest_reg_a.reg)) && (u->src_reg_b.version == uop->dest_reg_a.version))
                    reads++;
                if (!ir_reg_is_invalid(u->src_reg_c) && (IREG_GET_REG(u->src_reg_c.reg) == IREG_GET_REG(uop->dest_reg_a.reg)) && (u->src_reg_c.version == uop->dest_reg_a.version))
                    reads++;
            }
            if (reg_version[IREG_GET_REG(uop->dest_reg_a.reg)][uop->dest_reg_a.version].refcount != reads)
                return 0;
        }
    }
    before = (first_flags < 0) ? -1 : (ir->uops[first_flags].dest_reg_a.version - 1);
    if ((last_flags >= 0) && (reg_version[IREG_GET_REG(IREG_flags)][before].flags & REG_FLAGS_DEAD))
        return 0;

    for (int c = flags_site[s].start; c < flags_site[s].end; c++) {
        uop_t *uop = &ir->uops[c];

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;
        const ir_reg_t old_src_a = uop->src_reg_a;
        flags_dead_unread(uop->src_reg_a);
        flags_dead_unread(uop->src_reg_b);
        flags_dead_unread(uop->src_reg_c);
        if (c == last_flags) {
            uop->type              = UOP_MOV;
            uop->src_reg_a.reg     = uop->dest_reg_a.reg;
            uop->src_reg_a.version = before;
            uop->src_reg_b         = invalid_ir_reg;
            uop->src_reg_c         = invalid_ir_reg;
            reg_version[IREG_GET_REG(IREG_flags)][before].refcount++;
        } else {
            uop->type = UOP_INVALID;
            /*When a dead UOP_SHIFT_CL_FLAGS drops the only use of its saved
              pre-shift operand copy (uop_MOV temp0, dest), remove that MOV too*/
            if ((flags_site[s].kind == FLAGS_SITE_SHIFT_CL) && !ir_reg_is_invalid(old_src_a) && old_src_a.version) {
                const int r0 = IREG_GET_REG(old_src_a.reg);
                const int v0 = old_src_a.version;
                if (codegen_reg_is_temp(r0) && (reg_version[r0][v0].refcount == 0) && (reg_version[r0][v0].uncounted == 0)) {
                    const int pu_idx = reg_version[r0][v0].parent_uop;
                    if ((pu_idx < c) && ((ir->uops[pu_idx].type & UOP_MASK) == (UOP_MOV & UOP_MASK))) {
                        flags_dead_unread(ir->uops[pu_idx].src_reg_a);
                        ir->uops[pu_idx].type = UOP_INVALID;
                        reg_version[r0][v0].flags |= REG_FLAGS_DEAD;
                    }
                }
            }
        }
    }
    return 1;
}

/*After the dead list: find the sites, judge them from the last back (so a
  later site's fate is known), and leave the dead ones out*/
static void
codegen_flags_dead_pass(ir_data_t *ir, int unroll_start, int unroll_end)
{
    const codegen_flags_inline_t *inl;
    int                           nr_inl   = codegen_flags_inline_sites(&inl);
    const codegen_flags_read_t   *rd;
    int                           nr_rd    = codegen_flags_read_sites(&rd);
    int                           maxdest  = -1;
    int                           join     = 0;
    int                           si       = 0;

    flags_site_nr = 0;
    memset(flags_site_of, 0, sizeof(int16_t) * ir->wr_pos);
    memset(flags_jump_dest, 0, ir->wr_pos);

    /*The inline sites by first uop, the unrolled copies included*/
    for (int i = 0; i < nr_inl; i++) {
        if (inl[i].end > ir->wr_pos)
            continue;
        flags_site_of[inl[i].start] = i + 1;
        if ((inl[i].start >= unroll_start) && (inl[i].end <= unroll_end)) {
            for (int k = 0; k < flags_unroll_nr; k++) {
                if ((inl[i].end + flags_unroll_off[k]) <= ir->wr_pos)
                    flags_site_of[inl[i].start + flags_unroll_off[k]] = i + 1;
            }
        }
    }
    /*The flag reads compiled in place of calls, as negative indexes: each is
      the read its call was, in the copies too*/
    for (int i = 0; i < nr_rd; i++) {
        if (rd[i].uop >= ir->wr_pos)
            continue;
        flags_site_of[rd[i].uop] = -(i + 1);
        if ((rd[i].uop >= unroll_start) && (rd[i].uop < unroll_end)) {
            for (int k = 0; k < flags_unroll_nr; k++) {
                if ((rd[i].uop + flags_unroll_off[k]) < ir->wr_pos)
                    flags_site_of[rd[i].uop + flags_unroll_off[k]] = -(i + 1);
            }
        }
    }
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *uop = &ir->uops[c];
        uint32_t     t   = uop->type & UOP_MASK;

        if (flags_site_of[c] < 0) {
            flags_site_add(c, c + 1, FLAGS_SITE_READ, rd[-flags_site_of[c] - 1].read, 0);
            continue;
        }
        if (flags_site_of[c]) {
            const codegen_flags_inline_t *site = &inl[flags_site_of[c] - 1];
            int                           end  = c + site->end - site->start;

            flags_site_add(c, end, FLAGS_SITE_INLINE, site->written, site->writes_op);
            c = end - 1;
            continue;
        }
        if ((t == (UOP_CALL_FUNC & UOP_MASK)) || (t == (UOP_CALL_FUNC_ORDERED & UOP_MASK))) {
            int kind;
            int end = c + 1;

            /*SAHF's jit_flags_rebuild_v rebuilds only OF, but SAHF writes
              bits 0-7 next with nothing between that reads or can fault:
              the same site as the full rebuild*/
            if ((uop->p == (void *) jit_flags_rebuild) || (uop->p == (void *) jit_flags_rebuild_v))
                kind = FLAGS_SITE_CALL_FULL;
            else if (codegen_flags_is_rebuild_c(uop->p))
                kind = FLAGS_SITE_CALL_C;
            else if (codegen_flags_is_rebuild_zpna(uop->p))
                kind = FLAGS_SITE_CALL_ZPNA;
            else
                continue;
            /*The reload of flags and the flags_op write after the call*/
            if ((end < ir->wr_pos) && ((ir->uops[end].type & UOP_MASK) == (UOP_MOVZX_REG_PTR_16 & UOP_MASK)) &&
                ir_reg_is(ir->uops[end].dest_reg_a, IREG_flags) && (ir->uops[end].p == (void *) &cpu_state.flags))
                end++;
            if ((end < ir->wr_pos) && (flags_op_write[end] == 1 + FLAGS_UNKNOWN))
                end++;
            flags_site_add(c, end, kind,
                           (kind == FLAGS_SITE_CALL_FULL) ? 0x8d5 : (kind == FLAGS_SITE_CALL_C) ? C_FLAG : (0x8d5 & ~(C_FLAG | V_FLAG)),
                           kind != FLAGS_SITE_CALL_C);
            c = end - 1;
        } else if ((t == (UOP_CALL_FUNC_RESULT & UOP_MASK)) || (t == (UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK))) {
            uint16_t bit;

            if (uop->p == (void *) jit_CF_SET)
                bit = C_FLAG;
            else if (uop->p == (void *) jit_VF_SET)
                bit = V_FLAG;
            else if (uop->p == (void *) jit_ZF_SET)
                bit = Z_FLAG;
            else if (uop->p == (void *) jit_NF_SET)
                bit = N_FLAG;
            else if (uop->p == (void *) jit_PF_SET)
                bit = P_FLAG;
            else if (uop->p == (void *) jit_CF_OR_ZF_SET)
                bit = C_FLAG | Z_FLAG;
            else if (uop->p == (void *) jit_L_SET)
                bit = N_FLAG | V_FLAG;
            else if (uop->p == (void *) jit_LE_SET)
                bit = Z_FLAG | N_FLAG | V_FLAG;
            else
                continue;
            flags_site_add(c, c + 1, FLAGS_SITE_READ, bit, 0);
        } else if (t == (UOP_SHIFT_CL_FLAGS & UOP_MASK)) {
            flags_site_add(c, c + 1, FLAGS_SITE_SHIFT_CL, 0, 1);
        }
    }

    memset(flags_site_of, 0, sizeof(int16_t) * ir->wr_pos);
    for (int s = 0; s < flags_site_nr; s++) {
        flags_site[s].valid   = 0;
        flags_site[s].removed = 0;
        for (int c = flags_site[s].start; c < flags_site[s].end; c++) {
            flags_site_of[c] = s + 1;
            if ((ir->uops[c].type & UOP_MASK) != UOP_INVALID)
                flags_site[s].valid = 1;
        }
        /*A read stays a read when the dead list has taken its uop: the call
          it stands for is a barrier, which the dead list keeps*/
        if (flags_site[s].kind == FLAGS_SITE_READ)
            flags_site[s].valid = 1;
    }

    /*Sites a jump may skip, and calls that would close a join*/
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *uop = &ir->uops[c];

        if (flags_jump_dest[c])
            join = 1;
        while ((si < flags_site_nr) && (flags_site[si].start == c)) {
            flags_site[si].kept = (maxdest > c) || (join && (uop->type & UOP_TYPE_BARRIER));
            si++;
        }
        if (((uop->type & UOP_MASK) != UOP_INVALID) && (uop->type & UOP_TYPE_BARRIER))
            join = 0;
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        /*The FERR# test's branch skips only the call, which no flags site
          sits in, and its destination counts on no later call (the
          allocator is as it was at the branch there): passed over, as the
          bare call was*/
        if (codegen_uop_uncounted[c])
            continue;
#endif
        if ((uop->type & UOP_TYPE_JUMP) && (uop->jump_dest_uop >= 0)) {
            if (uop->jump_dest_uop > maxdest)
                maxdest = uop->jump_dest_uop;
            if (uop->jump_dest_uop < ir->wr_pos)
                flags_jump_dest[uop->jump_dest_uop] = 1;
        }
    }

    for (int s = flags_site_nr - 1; s >= 0; s--) {
        if (!flags_site[s].valid || flags_site[s].kept || (flags_site[s].kind == FLAGS_SITE_READ))
            continue;
        if (flags_site_is_dead(ir, s))
            flags_site[s].removed = flags_site_remove(ir, s);
    }

    /*Forward CF-materialized pass: after dead-site removal, track whether CF
      in cpu_state.flags is already current along every incoming edge. Removes
      duplicate jit_flags_rebuild_c sites in unrolled INC/DEC loops.*/
    {
        static uint8_t flags_cf_in[UOP_NR_MAX];

        memset(flags_cf_in, 0xff, (size_t) ir->wr_pos);
        flags_cf_in[0] = 0;
        for (int c = 0; c < ir->wr_pos; c++) {
            const uop_t   *uop = &ir->uops[c];
            const uint32_t t   = uop->type & UOP_MASK;
            uint8_t        cf  = (flags_cf_in[c] == 0xff) ? 0 : flags_cf_in[c];

            if (flags_site_of[c]) {
                const int s = flags_site_of[c] - 1;

                if ((flags_site[s].start == c) && flags_site[s].valid && !flags_site[s].removed) {
                    const int k = flags_site[s].kind;

                    if ((k == FLAGS_SITE_CALL_C) && cf && !flags_site[s].kept) {
                        flags_site[s].removed = flags_site_remove(ir, s);
                    } else if ((k == FLAGS_SITE_CALL_FULL) || (k == FLAGS_SITE_CALL_C)
                               || ((k == FLAGS_SITE_INLINE) && (flags_site[s].written & C_FLAG))) {
                        cf = 1;
                    } else if (k == FLAGS_SITE_SHIFT_CL) {
                        cf = 0;
                    }
                }
                const int end = flags_site[s].end;
                if (end < ir->wr_pos)
                    flags_cf_in[end] &= cf;
                c = end - 1;
                continue;
            }
            if (t == UOP_INVALID) {
                if ((c + 1) < ir->wr_pos)
                    flags_cf_in[c + 1] &= cf;
                continue;
            }
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
            if (codegen_uop_uncounted[c]) {
                if ((uop->type & UOP_TYPE_JUMP) && (uop->jump_dest_uop > c) && (uop->jump_dest_uop < ir->wr_pos))
                    flags_cf_in[uop->jump_dest_uop] &= cf;
                if ((c + 1) < ir->wr_pos)
                    flags_cf_in[c + 1] &= cf;
                continue;
            }
#endif
            if (flags_op_write[c] != 0) {
                if (flags_op_write[c] > 0) {
                    const int op = flags_op_write[c] - 1;
                    if (op == FLAGS_UNKNOWN)
                        cf = 1;
                    else if (flags_op_computes(op) & C_FLAG)
                        cf = 0;
                } else {
                    cf = 0;
                }
            } else if ((t == (UOP_CALL_FUNC & UOP_MASK)) || (t == (UOP_CALL_FUNC_ORDERED & UOP_MASK))
                       || (t == (UOP_CALL_FUNC_RESULT & UOP_MASK)) || (t == (UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK))
                       || (t == (UOP_CALL_INSTRUCTION_FUNC & UOP_MASK)) || (t == (UOP_CALL_REP_STRING & UOP_MASK))
                       || (t == (UOP_SHIFT_CL_FLAGS & UOP_MASK))) {
                cf = 0;
            }
            if ((uop->type & UOP_TYPE_JUMP) && (uop->jump_dest_uop > c) && (uop->jump_dest_uop < ir->wr_pos))
                flags_cf_in[uop->jump_dest_uop] &= cf;
            if (((c + 1) < ir->wr_pos) && (t != (UOP_JMP & UOP_MASK)) && (t != (UOP_JMP_DEST & UOP_MASK)))
                flags_cf_in[c + 1] &= cf;
        }
    }
}

#ifdef CODEGEN_BACKEND_HAS_LATE_LIMITS
static struct {
    void *routine;
    void *late[LATE_NR];
} late_routines[LATE_ROUTINES];

void
codegen_late_routines_init(codeblock_t *block, void *const routines[LATE_ROUTINES])
{
    for (int c = 0; c < LATE_ROUTINES; c++) {
        const int size = ((c % 6) == 1) ? 2 : 4;

        late_routines[c].routine           = routines[c];
        late_routines[c].late[LATE_DS]     = codegen_build_late_routine(block, routines[c], LATE_DS, size);
        late_routines[c].late[LATE_SS]     = codegen_build_late_routine(block, routines[c], LATE_SS, size);
        late_routines[c].late[LATE_SS_TOP] = codegen_build_late_routine(block, routines[c], LATE_SS_TOP, size);
    }
}

void *
codegen_mem_late_rout(void *routine, const uop_t *uop)
{
    const int is_ds = (uop->src_reg_a.reg == IREG_DS_base) || (ir_reg_is_invalid(uop->src_reg_a) && (uop->mem_seg == 1));
    const int kind  = is_ds ? LATE_DS : ((uop->late_limits & LATE_LIMIT_TOP) ? LATE_SS_TOP : LATE_SS);

    if (!uop->late_limits)
        return NULL;
    for (int c = 0; c < LATE_ROUTINES; c++) {
        if (late_routines[c].routine == routine)
            return late_routines[c].late[kind];
    }
    fatal("codegen_mem_late_rout - unknown routine %p\n", routine);
    return NULL;
}

int
codegen_is_late_routine(const void *p)
{
    for (int c = 0; c < LATE_ROUTINES * LATE_NR; c++) {
        if (late_routines[c / LATE_NR].late[c % LATE_NR] == p)
            return 1;
    }
    return 0;
}

/*Whether the access can make test's limit test on its slow path: the
  operand the test was made for, leaving with the same cycles*/
static int
codegen_limits_fit(const uop_t *test, const uop_t *access)
{
    uint32_t offset = access->imm_data;
    int      size;

    switch (access->type & UOP_MASK) {
        case UOP_MEM_LOAD_REG & UOP_MASK:
        case UOP_MEM_LOAD_SINGLE & UOP_MASK:
        case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
            size = IREG_GET_SIZE(access->dest_reg_a.reg);
            break;
        case UOP_MEM_STORE_REG & UOP_MASK:
        case UOP_MEM_STORE_SINGLE & UOP_MASK:
        case UOP_MEM_STORE_DOUBLE & UOP_MASK:
            size = IREG_GET_SIZE(access->src_reg_c.reg);
            break;
        case UOP_MEM_STORE_IMM_8 & UOP_MASK:
            size   = IREG_SIZE_B;
            offset = 0;
            break;
        case UOP_MEM_STORE_IMM_16 & UOP_MASK:
            size   = IREG_SIZE_W;
            offset = 0;
            break;
        case UOP_MEM_STORE_IMM_32 & UOP_MASK:
            size   = IREG_SIZE_L;
            offset = 0;
            break;
        default:
            return 0;
    }
    /*A push or pop of a word or a dword: imm is its size - 1*/
    if ((test->late_limits & LATE_LIMIT_TOP) && (size != ((test->imm_data == 3) ? IREG_SIZE_L : IREG_SIZE_W)))
        return 0;
    /*16-byte XMM loads/stores are not in late_routines[]*/
    if ((size == IREG_SIZE_X) && (((access->type & UOP_MASK) == (UOP_MEM_LOAD_REG & UOP_MASK)) || ((access->type & UOP_MASK) == (UOP_MEM_STORE_REG & UOP_MASK))))
        return 0;
    {
        const int want_ss = (test->p == codegen_ss_rout);
        const int seg_ok  = (access->src_reg_a.reg == (want_ss ? IREG_SS_base : IREG_DS_base))
                         || (ir_reg_is_invalid(access->src_reg_a) && (access->mem_seg == (want_ss ? 2 : 1)));

        return !offset && !access->is_a16 && seg_ok &&
               (access->src_reg_b.reg == test->src_reg_a.reg) && (access->src_reg_b.version == test->src_reg_a.version) &&
               (access->imm_data2 == test->imm_data2);
    }
}

static void
codegen_mark_jump_dests(const ir_data_t *ir)
{
    memset(flags_jump_dest, 0, (size_t) ir->wr_pos);
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *uop = &ir->uops[c];

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        if (codegen_uop_uncounted[c])
            continue;
#endif
        if ((uop->type & UOP_TYPE_JUMP) && (uop->jump_dest_uop >= 0) && (uop->jump_dest_uop < ir->wr_pos))
            flags_jump_dest[uop->jump_dest_uop] = 1;
    }
}

/*Limit tests that need not be made before their access, left out: the
  access makes them on its slow path (codegen_mem_late_rout), which every
  operand they fail for takes. One past 4 GB is misaligned, as the base is 0;
  one below the low limit is on a page the _hi tables never hold. Done once
  the block is generated, as the timing model and the unrolling count uops.
  What comes between the two only makes temporaries*/
static void
codegen_late_limits_pass(ir_data_t *ir)
{
    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t *test = &ir->uops[c];

        if (((test->type & UOP_MASK) == UOP_INVALID) || !test->late_limits)
            continue;
        for (int d = c + 1; (d < ir->wr_pos) && !flags_jump_dest[d]; d++) {
            uop_t *uop = &ir->uops[d];

            if ((uop->type & UOP_MASK) == UOP_INVALID)
                continue;
            if (codegen_limits_fit(test, uop)) {
                uop->late_limits = test->late_limits;
                if (uop->late_limits & LATE_LIMIT_LOW)
                    mem_lookup_hi_start();
                flags_dead_unread(test->src_reg_a);
                flags_dead_unread(test->src_reg_b);
                test->type = UOP_INVALID;
                c          = d;
                break;
            }
            if ((uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP)) || ir_reg_is_invalid(uop->dest_reg_a) || !codegen_reg_is_temp(uop->dest_reg_a.reg))
                break;
        }
    }
}
#endif

#if defined(CODEGEN_BACKEND_HAS_COLD_REGION) && !defined(RELEASE_BUILD)
/*Per uop, while a block is compiled: COLD_IN for the uops of a cold region,
  COLD_DEST for a region's destination*/
enum {
    COLD_IN   = 1,
    COLD_DEST = 2
};
static uint8_t cold_mark[UOP_NR_MAX + 1];

/*A cold region (UOP_TYPE_COLD) as the allocator needs it: its branches stay
  inside it, no other branch reaches its destination, it holds no other
  region and ends in an unconditional jump out of the block; no uop past it
  reads a register version written inside it, which the path that skips it
  never made*/
static void
codegen_cold_check(ir_data_t *ir, const uop_t *uop, int c, int region_start, int region_dest)
{
    const ir_reg_t *src[3] = { &uop->src_reg_a, &uop->src_reg_b, &uop->src_reg_c };

    if ((uop->type & UOP_TYPE_COLD) && (region_dest != -1))
        fatal("cold region at %i: uop %i opens another\n", region_start, c);
    if ((uop->type & UOP_TYPE_COLD) && ((uop->jump_dest_uop <= (c + 1)) || (uop->jump_dest_uop > ir->wr_pos)))
        fatal("cold region at %i: destination %i\n", c, uop->jump_dest_uop);
    if ((uop->type & UOP_TYPE_COLD) && (uop->jump_dest_uop < ir->wr_pos) && (ir->uops[uop->jump_dest_uop].type & UOP_TYPE_JUMP_DEST))
        fatal("cold region at %i: destination %i has another branch\n", c, uop->jump_dest_uop);
    if ((uop->type & UOP_TYPE_JUMP) && !(uop->type & UOP_TYPE_COLD) && (uop->jump_dest_uop >= 0)) {
        if ((uop->jump_dest_uop <= ir->wr_pos) && (cold_mark[uop->jump_dest_uop] & COLD_DEST))
            fatal("cold region: uop %i branches to destination %i\n", c, uop->jump_dest_uop);
        if ((region_dest != -1) && ((uop->jump_dest_uop <= c) || (uop->jump_dest_uop >= region_dest)))
            fatal("cold region at %i: uop %i branches out of it to %i\n", region_start, c, uop->jump_dest_uop);
    }
    if (region_dest != -1)
        return;
    for (int i = 0; i < 3; i++) {
        if (!ir_reg_is_invalid(*src[i]) && src[i]->version && (cold_mark[reg_version[IREG_GET_REG(src[i]->reg)][src[i]->version].parent_uop] & COLD_IN))
            fatal("cold region: uop %i reads %02x.%i, written inside one\n", c, src[i]->reg, src[i]->version);
    }
}
#endif

#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
/*Whether the cold region the branch at c opens goes on at its destination:
  one that leaves the block ends in an unconditional jump*/
static int
codegen_cold_rejoins(const ir_data_t *ir, int c)
{
    for (int d = ir->uops[c].jump_dest_uop - 1; d > c; d--) {
        if ((ir->uops[d].type & UOP_MASK) != UOP_INVALID)
            return (ir->uops[d].type & UOP_MASK) != (UOP_JMP & UOP_MASK);
    }
    return 0;
}

/*Before the branch over a region that goes on: the registers it writes
  leave the allocator (codegen_reg_cold_drop)*/
static void
codegen_cold_drop_written(ir_data_t *ir, codeblock_t *block, int c)
{
    for (int d = c + 1; d < ir->uops[c].jump_dest_uop; d++) {
        if (((ir->uops[d].type & UOP_MASK) != UOP_INVALID) && !ir_reg_is_invalid(ir->uops[d].dest_reg_a))
            codegen_reg_cold_drop(block, IREG_GET_REG(ir->uops[d].dest_reg_a.reg));
    }
}

/*Forward constant-tag pass after loop unrolling: eliminates provably-never-taken
  cold x87 stack overflow/underflow guards (e.g. Copies 1..3 of unrolled x87
  loops where Copy 0 already popped the same tag slots to TAG_EMPTY).*/
static void
codegen_known_tag_pass(ir_data_t *ir)
{
    static uint8_t jdest_cnt[UOP_NR_MAX];
    int16_t        tag_val[8];
    int32_t        temp_val[4];
    uint8_t        tag_empty_mask = 0;
    int            cold_skip_dest = -1;

    memset(jdest_cnt, 0, (size_t) ir->wr_pos);
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *u = &ir->uops[c];

        if ((u->type & UOP_MASK) == UOP_INVALID)
            continue;
        if ((u->type & UOP_TYPE_JUMP) && (u->jump_dest_uop >= 0) && (u->jump_dest_uop < ir->wr_pos)) {
            if (jdest_cnt[u->jump_dest_uop] < 255)
                jdest_cnt[u->jump_dest_uop]++;
        }
    }

    for (int i = 0; i < 8; i++)
        tag_val[i] = -1;
    for (int i = 0; i < 4; i++)
        temp_val[i] = -1;

    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t         *uop = &ir->uops[c];
        const uint32_t t   = uop->type & UOP_MASK;

        if (jdest_cnt[c] > 0) {
            if ((c == cold_skip_dest) && (jdest_cnt[c] == 1)) {
                /*Destination reachable solely via the preceding non-rejoining
                  cold guard's jump: hot tag state flows straight through.*/
                cold_skip_dest = -1;
            } else {
                for (int i = 0; i < 8; i++)
                    tag_val[i] = -1;
                for (int i = 0; i < 4; i++)
                    temp_val[i] = -1;
                tag_empty_mask = 0;
                cold_skip_dest = -1;
            }
        }
        if (t == UOP_INVALID)
            continue;

        if ((uop->type & UOP_TYPE_COLD) && (uop->type & UOP_TYPE_JUMP)
            && (uop->jump_dest_uop > c) && (uop->jump_dest_uop <= ir->wr_pos)
            && !codegen_cold_rejoins(ir, c)) {
            const int dest = uop->jump_dest_uop;
            int       skip_cold = 0;
            int       guard_tag = -1;

            if ((t == (UOP_TEST_IMM_JZ_DEST_COLD & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)) {
                const int sr = IREG_GET_REG(uop->src_reg_a.reg);

                if ((sr >= IREG_tag0) && (sr <= IREG_tag7)) {
                    const int k = sr - IREG_tag0;

                    guard_tag = k;
                    if ((tag_val[k] >= 0) && (((uint32_t) tag_val[k] & uop->imm_data) == 0))
                        skip_cold = 1;
                    else if ((uop->imm_data == (TAG_VALID | TAG_DENORMAL)) && (tag_empty_mask & (1u << k)))
                        skip_cold = 1;
                } else if ((sr >= IREG_temp0) && (sr <= IREG_temp3)) {
                    const int ti = sr - IREG_temp0;

                    if ((temp_val[ti] >= 0) && (((uint32_t) temp_val[ti] & uop->imm_data) == 0))
                        skip_cold = 1;
                }
            } else if ((t == (UOP_CMP_IMM_JZ_DEST_COLD & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)) {
                const int sr = IREG_GET_REG(uop->src_reg_a.reg);

                if ((sr >= IREG_temp0) && (sr <= IREG_temp3)) {
                    const int ti = sr - IREG_temp0;

                    if ((temp_val[ti] >= 0) && ((uint32_t) temp_val[ti] == uop->imm_data))
                        skip_cold = 1;
                }
            }

            if (skip_cold) {
                int ok = 1;

                for (int k = c + 1; k < dest; k++) {
                    if (jdest_cnt[k]) {
                        ok = 0;
                        break;
                    }
                }
                if (ok) {
                    for (int k = c; k < dest; k++) {
                        const uop_t *ku = &ir->uops[k];

                        if (((ku->type & UOP_MASK) == UOP_INVALID) || ir_reg_is_invalid(ku->dest_reg_a))
                            continue;
                        const int r = IREG_GET_REG(ku->dest_reg_a.reg);
                        const int v = ku->dest_reg_a.version;

                        if (reg_version[r][v].uncounted) {
                            ok = 0;
                            break;
                        }
                        int reads = 0;
                        for (int d = k + 1; d < dest; d++) {
                            const uop_t *du = &ir->uops[d];

                            if ((du->type & UOP_MASK) == UOP_INVALID)
                                continue;
                            if (!ir_reg_is_invalid(du->src_reg_a) && (IREG_GET_REG(du->src_reg_a.reg) == r) && (du->src_reg_a.version == v))
                                reads++;
                            if (!ir_reg_is_invalid(du->src_reg_b) && (IREG_GET_REG(du->src_reg_b.reg) == r) && (du->src_reg_b.version == v))
                                reads++;
                            if (!ir_reg_is_invalid(du->src_reg_c) && (IREG_GET_REG(du->src_reg_c.reg) == r) && (du->src_reg_c.version == v))
                                reads++;
                        }
                        if (reg_version[r][v].refcount != reads) {
                            ok = 0;
                            break;
                        }
                    }
                }

                if (ok) {
                    for (int k = c; k < dest; k++) {
                        uop_t *ku = &ir->uops[k];

                        if ((ku->type & UOP_MASK) == UOP_INVALID)
                            continue;
                        flags_dead_unread(ku->src_reg_a);
                        flags_dead_unread(ku->src_reg_b);
                        flags_dead_unread(ku->src_reg_c);
                        if ((ku->type & UOP_TYPE_JUMP) && (ku->jump_dest_uop >= 0) && (ku->jump_dest_uop < ir->wr_pos)) {
                            if (jdest_cnt[ku->jump_dest_uop] > 0) {
                                jdest_cnt[ku->jump_dest_uop]--;
                                if (jdest_cnt[ku->jump_dest_uop] == 0)
                                    ir->uops[ku->jump_dest_uop].type &= ~UOP_TYPE_JUMP_DEST;
                            }
                        }
                        if (!ir_reg_is_invalid(ku->dest_reg_a))
                            reg_version[IREG_GET_REG(ku->dest_reg_a.reg)][ku->dest_reg_a.version].flags |= REG_FLAGS_DEAD;
                        ku->type = UOP_INVALID;
                    }
                    c = dest - 1;
                    continue;
                }
            }

            /*Guard kept: skip the non-rejoining cold body so its writes do not
              corrupt hot tag state; record proven empty bit if applicable.*/
            if ((guard_tag >= 0) && (uop->imm_data == (TAG_VALID | TAG_DENORMAL)))
                tag_empty_mask |= (uint8_t) (1u << guard_tag);
            cold_skip_dest = (dest < ir->wr_pos) ? dest : -1;
            c              = dest - 1;
            continue;
        }

        /*Non-rejoining exit branch (e.g. unrolled loop-exit stub before
          codegen_cold_jcc_promote): if its last uop is UOP_JMP and no other
          jump targets dest (jdest_cnt[dest] == 1), dest is reachable solely
          by taking this branch, so hot tag state flows straight across.*/
        if ((uop->type & UOP_TYPE_JUMP) && !(uop->type & UOP_TYPE_COLD)
            && (uop->jump_dest_uop > c) && (uop->jump_dest_uop < ir->wr_pos)
            && (jdest_cnt[uop->jump_dest_uop] == 1) && !codegen_cold_rejoins(ir, c)) {
            cold_skip_dest = uop->jump_dest_uop;
            c              = uop->jump_dest_uop - 1;
            continue;
        }

        if ((uop->type & UOP_TYPE_BARRIER)
            || (t == (UOP_CALL_FUNC & UOP_MASK))
            || ((t == (UOP_CALL_FUNC_ORDERED & UOP_MASK)) && !codegen_flags_is_helper(uop->p))
            || (t == (UOP_CALL_FUNC_RESULT & UOP_MASK))
            || ((t == (UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK)) && !codegen_flags_is_helper(uop->p))
            || (t == (UOP_CALL_INSTRUCTION_FUNC & UOP_MASK)) || (t == (UOP_FPU_CALL & UOP_MASK))
            || (t == (UOP_MMX_ENTER & UOP_MASK)) || (t == (UOP_EMMS & UOP_MASK))
            || (t == (UOP_CALL_REP_STRING & UOP_MASK)) || (t == (UOP_LOAD_SEG & UOP_MASK))) {
            for (int i = 0; i < 8; i++)
                tag_val[i] = -1;
            for (int i = 0; i < 4; i++)
                temp_val[i] = -1;
            tag_empty_mask = 0;
            continue;
        }

        if (!ir_reg_is_invalid(uop->dest_reg_a)) {
            const int dr = IREG_GET_REG(uop->dest_reg_a.reg);

            if ((dr >= IREG_tag0) && (dr <= IREG_tag7)) {
                const int k = dr - IREG_tag0;

                if (t == (UOP_MOV_IMM & UOP_MASK)) {
                    const uint8_t v = (uint8_t) (uop->imm_data & 0xffu);
                    tag_val[k]      = (int16_t) v;
                    if ((v & (TAG_VALID | TAG_DENORMAL)) == 0)
                        tag_empty_mask |= (uint8_t) (1u << k);
                    else
                        tag_empty_mask &= (uint8_t) ~(1u << k);
                } else if ((t == (UOP_MOV & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)) {
                    const int sr = IREG_GET_REG(uop->src_reg_a.reg);

                    if ((sr >= IREG_tag0) && (sr <= IREG_tag7)) {
                        const int j = sr - IREG_tag0;
                        tag_val[k]  = tag_val[j];
                        if (tag_empty_mask & (1u << j))
                            tag_empty_mask |= (uint8_t) (1u << k);
                        else
                            tag_empty_mask &= (uint8_t) ~(1u << k);
                    } else {
                        tag_val[k] = -1;
                        tag_empty_mask &= (uint8_t) ~(1u << k);
                    }
                } else {
                    tag_val[k] = -1;
                    tag_empty_mask &= (uint8_t) ~(1u << k);
                }
            } else if ((dr >= IREG_temp0) && (dr <= IREG_temp3)) {
                const int ti = dr - IREG_temp0;

                if ((t == (UOP_MOVZX & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)
                    && (IREG_GET_REG(uop->src_reg_a.reg) >= IREG_tag0) && (IREG_GET_REG(uop->src_reg_a.reg) <= IREG_tag7)
                    && (tag_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_tag0] >= 0)) {
                    temp_val[ti] = tag_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_tag0];
                } else if ((t == (UOP_XOR_IMM & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)
                           && (IREG_GET_REG(uop->src_reg_a.reg) >= IREG_temp0) && (IREG_GET_REG(uop->src_reg_a.reg) <= IREG_temp3)
                           && (temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0] >= 0)) {
                    temp_val[ti] = (int32_t) ((uint32_t) temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0] ^ uop->imm_data) & 0xff;
                } else if ((t == (UOP_AND_IMM & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a)
                           && (IREG_GET_REG(uop->src_reg_a.reg) >= IREG_temp0) && (IREG_GET_REG(uop->src_reg_a.reg) <= IREG_temp3)
                           && (temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0] >= 0)) {
                    temp_val[ti] = (int32_t) ((uint32_t) temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0] & uop->imm_data) & 0xff;
                } else if ((t == (UOP_OR & UOP_MASK)) && !ir_reg_is_invalid(uop->src_reg_a) && !ir_reg_is_invalid(uop->src_reg_b)
                           && (IREG_GET_REG(uop->src_reg_a.reg) >= IREG_temp0) && (IREG_GET_REG(uop->src_reg_a.reg) <= IREG_temp3)
                           && (IREG_GET_REG(uop->src_reg_b.reg) >= IREG_temp0) && (IREG_GET_REG(uop->src_reg_b.reg) <= IREG_temp3)
                           && (temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0] >= 0)
                           && (temp_val[IREG_GET_REG(uop->src_reg_b.reg) - IREG_temp0] >= 0)) {
                    temp_val[ti] = (int32_t) ((uint32_t) temp_val[IREG_GET_REG(uop->src_reg_a.reg) - IREG_temp0]
                                              | (uint32_t) temp_val[IREG_GET_REG(uop->src_reg_b.reg) - IREG_temp0]) & 0xff;
                } else {
                    temp_val[ti] = -1;
                }
            }
        }
    }
}
#endif

#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
#    define COLD_DEFER_MAX 64
#    define COLD_REF_MAX   64

static int
codegen_cold_jcc_eligible(uint32_t t)
{
    switch (t) {
        case UOP_CMP_JB_DEST & UOP_MASK:
        case UOP_CMP_JNB_DEST & UOP_MASK:
        case UOP_CMP_JBE_DEST & UOP_MASK:
        case UOP_CMP_JNBE_DEST & UOP_MASK:
        case UOP_CMP_JL_DEST & UOP_MASK:
        case UOP_CMP_JNL_DEST & UOP_MASK:
        case UOP_CMP_JLE_DEST & UOP_MASK:
        case UOP_CMP_JNLE_DEST & UOP_MASK:
        case UOP_CMP_JO_DEST & UOP_MASK:
        case UOP_CMP_JNO_DEST & UOP_MASK:
        case UOP_CMP_JZ_DEST & UOP_MASK:
        case UOP_CMP_JNZ_DEST & UOP_MASK:
        case UOP_CMP_IMM_JZ_DEST & UOP_MASK:
        case UOP_CMP_IMM_JNZ_DEST & UOP_MASK:
        case UOP_TEST_JS_DEST & UOP_MASK:
        case UOP_TEST_JNS_DEST & UOP_MASK:
        case UOP_TEST_JP_DEST & UOP_MASK:
        case UOP_TEST_JNP_DEST & UOP_MASK:
            return 1;
        default:
            return 0;
    }
}

/* Promote mid-block conditional branch exits (MOV_IMM IREG_pc + JMP exit_rout)
   to out-of-line UOP_TYPE_COLD regions so the hot fallthrough path stays
   straight-line without flushing dirty registers, flags, or pc/oldpc/cycles. */
static void
codegen_cold_jcc_promote(ir_data_t *ir)
{
    uint8_t dest_cnt[UOP_NR_MAX + 1];
    int     cur_cold_end = -1;

    memset(dest_cnt, 0, (size_t) (ir->wr_pos + 1));
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *u = &ir->uops[c];

        if (((u->type & UOP_MASK) != UOP_INVALID) && (u->type & UOP_TYPE_JUMP)
            && (u->jump_dest_uop >= 0) && (u->jump_dest_uop <= ir->wr_pos)) {
            if (dest_cnt[u->jump_dest_uop] < 255)
                dest_cnt[u->jump_dest_uop]++;
        }
    }

    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t         *u = &ir->uops[c];
        const uint32_t t = u->type & UOP_MASK;

        if (t == UOP_INVALID)
            continue;
        if (c < cur_cold_end)
            continue;
        if (u->type & UOP_TYPE_COLD) {
            cur_cold_end = u->jump_dest_uop;
            continue;
        }
        if (!codegen_cold_jcc_eligible(t))
            continue;

        const int end = u->jump_dest_uop;
        if ((end <= (c + 1)) || (end >= ir->wr_pos) || (dest_cnt[end] != 1))
            continue;

        int ok      = 1;
        int has_jmp = 0;
        for (int k = c + 1; k < end; k++) {
            const uop_t   *ku = &ir->uops[k];
            const uint32_t kt = ku->type & UOP_MASK;

            if (dest_cnt[k] != 0) {
                ok = 0;
                break;
            }
            if (kt == UOP_INVALID)
                continue;
            if (has_jmp) {
                ok = 0;
                break;
            }
            if ((kt == (UOP_MOV_IMM & UOP_MASK)) && ir_reg_is(ku->dest_reg_a, IREG_pc)
                && (reg_version[IREG_GET_REG(ku->dest_reg_a.reg)][ku->dest_reg_a.version].refcount == 0)) {
                continue;
            }
            if ((kt == (UOP_JMP & UOP_MASK)) && (ku->p == codegen_exit_rout)) {
                has_jmp = 1;
                continue;
            }
            ok = 0;
            break;
        }
        if (ok && has_jmp) {
            u->type      = (u->type & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
            cur_cold_end = end;
        }
    }
}

/* Fold mid-block UOP_ADD_IMM(IREG_cycles, IREG_cycles, d1) into a later
   UOP_ADD_IMM(IREG_cycles, IREG_cycles, d2) across straight-line hot code and
   promoted non-rejoining OOL cold exits. Each bypassed cold exit (and any
   intervening faulting memory/FPU uop) receives +d1 in imm_data2 so cycle
   accounting remains exact on every exit and fault path while eliminating
   repeated _cycles loads, adds, stores, and register spills on the hot path. */
static int
codegen_uop_cycles_patchable(uint32_t t)
{
    switch (t) {
        case UOP_MEM_LOAD_REG & UOP_MASK:
        case UOP_MEM_LOAD_ABS & UOP_MASK:
        case UOP_MEM_LOAD_SINGLE & UOP_MASK:
        case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
        case UOP_MEM_STORE_REG & UOP_MASK:
        case UOP_MEM_STORE_ABS & UOP_MASK:
        case UOP_MEM_STORE_SINGLE & UOP_MASK:
        case UOP_MEM_STORE_DOUBLE & UOP_MASK:
        case UOP_MEM_STORE_IMM_8 & UOP_MASK:
        case UOP_MEM_STORE_IMM_16 & UOP_MASK:
        case UOP_MEM_STORE_IMM_32 & UOP_MASK:
        case UOP_FP_ENTER & UOP_MASK:
        case UOP_MMX_ENTER & UOP_MASK:
        case UOP_SSE_ENTER & UOP_MASK:
        case UOP_CMP_JNWITHIN & UOP_MASK:
        case UOP_CMP_JNWITHIN_TOP & UOP_MASK:
            return 1;
        default:
            return 0;
    }
}

static void
codegen_cycles_fold_pass(ir_data_t *ir)
{
    int patch_uops[64];

    for (int i = 0; i < ir->wr_pos; i++) {
        uop_t         *u1 = &ir->uops[i];
        const uint32_t t1 = u1->type & UOP_MASK;

        if ((t1 != (UOP_ADD_IMM & UOP_MASK))
            || !ir_reg_is(u1->dest_reg_a, IREG_cycles)
            || !ir_reg_is(u1->src_reg_a, IREG_cycles)
            || (reg_version[IREG_GET_REG(IREG_cycles)][u1->dest_reg_a.version].refcount != 1))
            continue;

        int nr_patch = 0;
        int folded   = 0;

        for (int c = i + 1; c < ir->wr_pos; c++) {
            uop_t         *u = &ir->uops[c];
            const uint32_t t = u->type & UOP_MASK;

            if (t == UOP_INVALID)
                continue;
            if (u->type & (UOP_TYPE_JUMP_DEST | UOP_TYPE_BARRIER))
                break;
            if ((u->type & UOP_TYPE_COLD) && (u->jump_dest_uop > c) && (u->jump_dest_uop <= ir->wr_pos)
                && !codegen_cold_rejoins(ir, c)) {
                int jmp_idx = -1;
                int cold_ok = 1;

                for (int k = c + 1; k < u->jump_dest_uop; k++) {
                    const uop_t   *ku = &ir->uops[k];
                    const uint32_t kt = ku->type & UOP_MASK;

                    if (kt == UOP_INVALID)
                        continue;
                    if (ir_reg_is(ku->dest_reg_a, IREG_cycles)
                        || ir_reg_is(ku->src_reg_a, IREG_cycles)
                        || ir_reg_is(ku->src_reg_b, IREG_cycles)
                        || ir_reg_is(ku->src_reg_c, IREG_cycles)) {
                        cold_ok = 0;
                        break;
                    }
                    if ((kt == (UOP_JMP & UOP_MASK)) && (ku->p == codegen_exit_rout)) {
                        if (jmp_idx != -1) {
                            cold_ok = 0;
                            break;
                        }
                        jmp_idx = k;
                    } else if ((kt != (UOP_MOV_IMM & UOP_MASK)) || !ir_reg_is(ku->dest_reg_a, IREG_pc)) {
                        cold_ok = 0;
                        break;
                    }
                }
                if (!cold_ok || (jmp_idx < 0) || (nr_patch >= 64))
                    break;
                patch_uops[nr_patch++] = jmp_idx;
                c                      = u->jump_dest_uop - 1;
                continue;
            }
            if (u->type & UOP_TYPE_JUMP)
                break;

            if ((t == (UOP_ADD_IMM & UOP_MASK))
                && ir_reg_is(u->dest_reg_a, IREG_cycles)
                && ir_reg_is(u->src_reg_a, IREG_cycles)
                && (u->src_reg_a.version == u1->dest_reg_a.version)) {
                const int32_t d1 = (int32_t) u1->imm_data;

                for (int p = 0; p < nr_patch; p++)
                    ir->uops[patch_uops[p]].imm_data2 += (int) d1;
                u->imm_data  = (uint32_t) ((int32_t) u->imm_data + d1);
                u->src_reg_a = u1->src_reg_a;
                reg_version[IREG_GET_REG(IREG_cycles)][u1->dest_reg_a.version].refcount = 0;
                u1->type     = UOP_INVALID;
                folded       = 1;
                break;
            }

            if (ir_reg_is(u->dest_reg_a, IREG_cycles)
                || ir_reg_is(u->src_reg_a, IREG_cycles)
                || ir_reg_is(u->src_reg_b, IREG_cycles)
                || ir_reg_is(u->src_reg_c, IREG_cycles))
                break;

            if (u->type & UOP_TYPE_ORDER_BARRIER) {
                if (!codegen_uop_cycles_patchable(t) || (nr_patch >= 64))
                    break;
                patch_uops[nr_patch++] = c;
            }
        }
        (void) folded;
    }
}

#if defined(__amd64__) || defined(_M_X64)
static int
cold_flag_is_flag_reg(ir_reg_t r)
{
    if (ir_reg_is_invalid(r))
        return 0;
    const int reg = IREG_GET_REG(r.reg);

    return (reg == IREG_GET_REG(IREG_flags_res))
        || (reg == IREG_GET_REG(IREG_flags_op))
        || (reg == IREG_GET_REG(IREG_flags_op1))
        || (reg == IREG_GET_REG(IREG_flags_op2));
}

static int
cold_flag_uop_reads_mask(const uop_t *u, int m_res, int m_op, int m_op1, int m_op2)
{
    const uint32_t t = u->type & UOP_MASK;

    if ((t == (UOP_MOV_REG_PTR & UOP_MASK)) || (t == (UOP_MOVZX_REG_PTR_8 & UOP_MASK)) || (t == (UOP_MOVZX_REG_PTR_16 & UOP_MASK))) {
        if ((u->p == (void *) &cpu_state.flags)
            || (m_op && (u->p == (void *) &cpu_state.flags_op))
            || (m_res && (u->p == (void *) &cpu_state.flags_res))
            || (m_op1 && (u->p == (void *) &cpu_state.flags_op1))
            || (m_op2 && (u->p == (void *) &cpu_state.flags_op2)))
            return 1;
    }
    if ((t == (UOP_CALL_FUNC & UOP_MASK)) || (t == (UOP_CALL_FUNC_ORDERED & UOP_MASK))
        || (t == (UOP_CALL_FUNC_RESULT & UOP_MASK)) || (t == (UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK))
        || (t == (UOP_CALL_INSTRUCTION_FUNC & UOP_MASK)) || (t == (UOP_SHIFT_CL_FLAGS & UOP_MASK)))
        return 1;
    const ir_reg_t srcs[3] = { u->src_reg_a, u->src_reg_b, u->src_reg_c };
    for (int i = 0; i < 3; i++) {
        if (ir_reg_is_invalid(srcs[i]))
            continue;
        const int r = IREG_GET_REG(srcs[i].reg);
        if ((((t != (UOP_ADD_DF_STEP & UOP_MASK)) && (r == IREG_GET_REG(IREG_flags))))
            || (m_res && (r == IREG_GET_REG(IREG_flags_res)))
            || (m_op && (r == IREG_GET_REG(IREG_flags_op)))
            || (m_op1 && (r == IREG_GET_REG(IREG_flags_op1)))
            || (m_op2 && (r == IREG_GET_REG(IREG_flags_op2))))
            return 1;
    }
    return 0;
}

static int
cold_flag_op_kills_op12(uint32_t op)
{
    return (op == FLAGS_ZN8) || (op == FLAGS_ZN16) || (op == FLAGS_ZN32) || (op == FLAGS_UNKNOWN);
}

static int
cold_flag_op_is_full(uint32_t op)
{
    return (op <= FLAGS_SHRD32)
        && !((op >= FLAGS_ROL8) && (op <= FLAGS_ROR32));
}

static int
cold_flag_same_reg_ver(ir_reg_t a, ir_reg_t b)
{
    return !ir_reg_is_invalid(a) && !ir_reg_is_invalid(b)
        && (IREG_GET_REG(a.reg) == IREG_GET_REG(b.reg)) && (a.version == b.version);
}

static int
cold_flag_size_ok(ir_reg_t r)
{
    const int sz = IREG_GET_SIZE(r.reg);

    return (sz == IREG_SIZE_L) || (sz == IREG_SIZE_W) || (sz == IREG_SIZE_B) || (sz == IREG_SIZE_BH);
}

static int
cold_flag_sizes_pair_ok(ir_reg_t a, ir_reg_t b)
{
    const int sa = IREG_GET_SIZE(a.reg);
    const int sb = IREG_GET_SIZE(b.reg);

    if ((sa == IREG_SIZE_L) && (sb == IREG_SIZE_L))
        return 1;
    if ((sa == IREG_SIZE_W) && (sb == IREG_SIZE_W))
        return 1;
    if (((sa == IREG_SIZE_B) || (sa == IREG_SIZE_BH)) && ((sb == IREG_SIZE_B) || (sb == IREG_SIZE_BH)))
        return 1;
    return 0;
}

static int
cold_flag_cmp_jcc_cc(uint32_t t)
{
    switch (t) {
        case UOP_CMP_JO_DEST & UOP_MASK:   return UOP_CC_O;
        case UOP_CMP_JNO_DEST & UOP_MASK:  return UOP_CC_NO;
        case UOP_CMP_JB_DEST & UOP_MASK:   return UOP_CC_B;
        case UOP_CMP_JNB_DEST & UOP_MASK:  return UOP_CC_NB;
        case UOP_CMP_JZ_DEST & UOP_MASK:   return UOP_CC_Z;
        case UOP_CMP_JNZ_DEST & UOP_MASK:  return UOP_CC_NZ;
        case UOP_CMP_JBE_DEST & UOP_MASK:  return UOP_CC_BE;
        case UOP_CMP_JNBE_DEST & UOP_MASK: return UOP_CC_NBE;
        case UOP_CMP_JL_DEST & UOP_MASK:   return UOP_CC_L;
        case UOP_CMP_JNL_DEST & UOP_MASK:  return UOP_CC_NL;
        case UOP_CMP_JLE_DEST & UOP_MASK:  return UOP_CC_LE;
        case UOP_CMP_JNLE_DEST & UOP_MASK: return UOP_CC_NLE;
        default:                           return -1;
    }
}

/* Sink TEST/CMP flag-materialization uops into promoted non-rejoining OOL cold
   Jcc exits when the flags are overwritten on the hot fallthrough path.
   Rewrites the hot branch to test/compare the source operand(s) directly (e.g.
   `test bh, 4; jne cold`, `cmp bl, 1; jne cold`, `cmp eax, 10; jae cold`)
   while keeping the original flag writes intact inside the cold exit stub. */
static void
codegen_cold_flag_sink_pass(ir_data_t *ir)
{
    uint8_t dest_cnt[UOP_NR_MAX + 1];

    memset(dest_cnt, 0, (size_t) (ir->wr_pos + 1));
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *u = &ir->uops[c];

        if (((u->type & UOP_MASK) != UOP_INVALID) && (u->type & UOP_TYPE_JUMP)
            && (u->jump_dest_uop >= 0) && (u->jump_dest_uop <= ir->wr_pos)) {
            if ((u->type & UOP_TYPE_COLD) && (u->jump_dest_uop > c) && !codegen_cold_rejoins(ir, c))
                continue;
            if (dest_cnt[u->jump_dest_uop] < 255)
                dest_cnt[u->jump_dest_uop]++;
        }
    }

    for (int j = ir->wr_pos - 1; j >= 1; j--) {
        uop_t         *u = &ir->uops[j];
        const uint32_t t = u->type & UOP_MASK;

        if (!(u->type & UOP_TYPE_COLD) || (dest_cnt[j] != 0))
            continue;
        if ((u->jump_dest_uop <= j) || (u->jump_dest_uop > ir->wr_pos) || codegen_cold_rejoins(ir, j))
            continue;

        const int is_cmp_imm0 = ((t == (UOP_CMP_IMM_JZ_DEST & UOP_MASK)) || (t == (UOP_CMP_IMM_JNZ_DEST & UOP_MASK)))
                             && (u->imm_data == 0) && ir_reg_is(u->src_reg_a, IREG_flags_res);
        const int cmp_cc      = cold_flag_cmp_jcc_cc(t);
        const int is_cmp_pair = (cmp_cc >= 0) && ir_reg_is(u->src_reg_a, IREG_flags_op1)
                             && ir_reg_is(u->src_reg_b, IREG_flags_op2)
                             && (IREG_GET_SIZE(u->src_reg_a.reg) == IREG_GET_SIZE(u->src_reg_b.reg));

        if (!is_cmp_imm0 && !is_cmp_pair)
            continue;
        if (is_cmp_imm0 && (reg_version[IREG_GET_REG(IREG_flags_res)][u->src_reg_a.version].refcount != 1))
            continue;

        /* Collect contiguous pure native-32-bit flag-producing uops [s..j-1],
           recording up to one intervening dead-refcount MOV_IMM(IREG_pc) that
           codegen.c appends at the end of the TEST/CMP instruction. */
        int s           = j;
        int seen_fop    = 0;
        int nr_active   = 0;
        int res_idx     = -1;
        int op1_idx     = -1;
        int op2_idx     = -1;
        int pc_imm_idx  = -1;

        for (int k = j - 1; (k >= 0) && (nr_active < 8); k--) {
            if (dest_cnt[k + 1] != 0)
                break;
            const uop_t   *ku = &ir->uops[k];
            const uint32_t kt = ku->type & UOP_MASK;

            if (kt == UOP_INVALID)
                continue;
            if (ku->type & (UOP_TYPE_JUMP | UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_COLD))
                break;
            if ((kt == (UOP_MOV_IMM & UOP_MASK)) && ir_reg_is(ku->dest_reg_a, IREG_pc)
                && reg_is_native_size(ku->dest_reg_a)
                && (reg_version[IREG_GET_REG(IREG_pc)][ku->dest_reg_a.version].refcount == 0)) {
                if ((pc_imm_idx >= 0) || (res_idx >= 0) || (op1_idx >= 0) || (op2_idx >= 0) || seen_fop)
                    break;
                pc_imm_idx = k;
                continue;
            }
            if (!cold_flag_is_flag_reg(ku->dest_reg_a) || !reg_is_native_size(ku->dest_reg_a))
                break;
            if ((kt != (UOP_MOV_IMM & UOP_MASK)) && (kt != (UOP_MOV & UOP_MASK))
                && (kt != (UOP_MOVZX & UOP_MASK)) && (kt != (UOP_AND_IMM & UOP_MASK))
                && (kt != (UOP_AND & UOP_MASK)) && (kt != (UOP_SUB_IMM & UOP_MASK))
                && (kt != (UOP_SUB & UOP_MASK)))
                break;
            if (ir_reg_is(ku->dest_reg_a, IREG_flags_op)) {
                if (seen_fop)
                    break;
                seen_fop = 1;
            }
            if (is_cmp_imm0 && (res_idx < 0) && cold_flag_same_reg_ver(ku->dest_reg_a, u->src_reg_a))
                res_idx = k;
            if (is_cmp_pair) {
                if ((op1_idx < 0) && cold_flag_same_reg_ver(ku->dest_reg_a, u->src_reg_a))
                    op1_idx = k;
                if ((op2_idx < 0) && cold_flag_same_reg_ver(ku->dest_reg_a, u->src_reg_b))
                    op2_idx = k;
            }
            s = k;
            nr_active++;
        }

        if ((s >= j) || (is_cmp_imm0 && (res_idx < 0)) || (is_cmp_pair && ((op1_idx < 0) || (op2_idx < 0))))
            continue;

        /* Match the flag-result computation to a direct branch. */
        const int is_jz      = (t == (UOP_CMP_IMM_JZ_DEST & UOP_MASK));
        uint32_t  new_type   = UOP_INVALID;
        ir_reg_t  new_src_a  = invalid_ir_reg;
        ir_reg_t  new_src_b  = invalid_ir_reg;
        uint32_t  new_imm    = 0;
        int       new_imm2   = u->imm_data2;

        if (is_cmp_pair) {
            const int      cmp_sz = IREG_GET_SIZE(u->src_reg_a.reg);
            const uop_t   *u1     = &ir->uops[op1_idx];
            const uint32_t t1     = u1->type & UOP_MASK;
            const uop_t   *u2     = &ir->uops[op2_idx];
            const uint32_t t2     = u2->type & UOP_MASK;
            ir_reg_t       sa     = invalid_ir_reg;

            if ((cmp_sz == IREG_SIZE_L) && (t1 == (UOP_MOV & UOP_MASK)) && (IREG_GET_SIZE(u1->src_reg_a.reg) == IREG_SIZE_L))
                sa = u1->src_reg_a;
            else if ((cmp_sz == IREG_SIZE_W) && (t1 == (UOP_MOVZX & UOP_MASK)) && (IREG_GET_SIZE(u1->src_reg_a.reg) == IREG_SIZE_W))
                sa = u1->src_reg_a;
            else if ((cmp_sz == IREG_SIZE_B) && (t1 == (UOP_MOVZX & UOP_MASK))
                     && ((IREG_GET_SIZE(u1->src_reg_a.reg) == IREG_SIZE_B) || (IREG_GET_SIZE(u1->src_reg_a.reg) == IREG_SIZE_BH)))
                sa = u1->src_reg_a;

            if (!ir_reg_is_invalid(sa)) {
                if (t2 == (UOP_MOV_IMM & UOP_MASK)) {
                    const int imm_ok = (cmp_sz == IREG_SIZE_L) ? 1
                                     : (cmp_sz == IREG_SIZE_W) ? (u2->imm_data <= 0xffffu)
                                                               : (u2->imm_data <= 0xffu);
                    if (imm_ok) {
                        new_type  = UOP_CMP_IMM_JCC_DEST_COLD;
                        new_src_a = sa;
                        new_imm   = u2->imm_data;
                        new_imm2  = cmp_cc;
                    }
                } else {
                    ir_reg_t sb = invalid_ir_reg;

                    if ((cmp_sz == IREG_SIZE_L) && (t2 == (UOP_MOV & UOP_MASK)) && (IREG_GET_SIZE(u2->src_reg_a.reg) == IREG_SIZE_L))
                        sb = u2->src_reg_a;
                    else if ((cmp_sz == IREG_SIZE_W) && (t2 == (UOP_MOVZX & UOP_MASK)) && (IREG_GET_SIZE(u2->src_reg_a.reg) == IREG_SIZE_W))
                        sb = u2->src_reg_a;
                    else if ((cmp_sz == IREG_SIZE_B) && (t2 == (UOP_MOVZX & UOP_MASK))
                             && ((IREG_GET_SIZE(u2->src_reg_a.reg) == IREG_SIZE_B) || (IREG_GET_SIZE(u2->src_reg_a.reg) == IREG_SIZE_BH)))
                        sb = u2->src_reg_a;

                    if (!ir_reg_is_invalid(sb) && cold_flag_sizes_pair_ok(sa, sb)) {
                        new_type  = (u->type & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                        new_src_a = sa;
                        new_src_b = sb;
                    }
                }
            }
        } else {
            const uop_t   *ru = &ir->uops[res_idx];
            const uint32_t rt = ru->type & UOP_MASK;

            /* Unwrap trailing AND_IMM(flags_res, flags_res, 0xff/0xffff) from 8/16-bit SUB/CMP */
            if ((rt == (UOP_AND_IMM & UOP_MASK)) && ((ru->imm_data == 0xffu) || (ru->imm_data == 0xffffu))
                && ir_reg_is(ru->src_reg_a, IREG_flags_res)) {
                int sub_idx = -1;
                for (int k = res_idx - 1; k >= s; k--) {
                    if (((ir->uops[k].type & UOP_MASK) != UOP_INVALID)
                        && cold_flag_same_reg_ver(ir->uops[k].dest_reg_a, ru->src_reg_a)) {
                        sub_idx = k;
                        break;
                    }
                }
                if (sub_idx >= 0) {
                    const uop_t   *su      = &ir->uops[sub_idx];
                    const uint32_t st      = su->type & UOP_MASK;
                    const int      want_sz = (ru->imm_data == 0xffu) ? IREG_SIZE_B : IREG_SIZE_W;

                    if ((st == (UOP_SUB_IMM & UOP_MASK)) && (su->imm_data <= ru->imm_data)
                        && ir_reg_is(su->src_reg_a, IREG_flags_op1)) {
                        /* Trace flags_op1 = MOVZX(src_B/W) */
                        for (int k = sub_idx - 1; k >= s; k--) {
                            const uop_t *mu = &ir->uops[k];
                            if (((mu->type & UOP_MASK) == (UOP_MOVZX & UOP_MASK))
                                && cold_flag_same_reg_ver(mu->dest_reg_a, su->src_reg_a)
                                && ((want_sz == IREG_SIZE_B)
                                    ? ((IREG_GET_SIZE(mu->src_reg_a.reg) == IREG_SIZE_B) || (IREG_GET_SIZE(mu->src_reg_a.reg) == IREG_SIZE_BH))
                                    : (IREG_GET_SIZE(mu->src_reg_a.reg) == IREG_SIZE_W))) {
                                new_type  = ((is_jz ? UOP_CMP_IMM_JZ_DEST : UOP_CMP_IMM_JNZ_DEST) & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                                new_src_a = mu->src_reg_a;
                                new_imm   = su->imm_data;
                                break;
                            }
                        }
                    } else if ((st == (UOP_SUB & UOP_MASK)) && ir_reg_is(su->src_reg_a, IREG_flags_op1)
                               && ir_reg_is(su->src_reg_b, IREG_flags_op2)) {
                        ir_reg_t sa = invalid_ir_reg;
                        ir_reg_t sb = invalid_ir_reg;
                        for (int k = sub_idx - 1; k >= s; k--) {
                            const uop_t *mu = &ir->uops[k];
                            if ((mu->type & UOP_MASK) != (UOP_MOVZX & UOP_MASK))
                                continue;
                            if (cold_flag_same_reg_ver(mu->dest_reg_a, su->src_reg_a))
                                sa = mu->src_reg_a;
                            else if (cold_flag_same_reg_ver(mu->dest_reg_a, su->src_reg_b))
                                sb = mu->src_reg_a;
                        }
                        if (!ir_reg_is_invalid(sa) && !ir_reg_is_invalid(sb) && cold_flag_sizes_pair_ok(sa, sb)
                            && ((want_sz == IREG_SIZE_B)
                                ? ((IREG_GET_SIZE(sa.reg) == IREG_SIZE_B) || (IREG_GET_SIZE(sa.reg) == IREG_SIZE_BH))
                                : (IREG_GET_SIZE(sa.reg) == IREG_SIZE_W))) {
                            new_type  = ((is_jz ? UOP_CMP_JZ_DEST : UOP_CMP_JNZ_DEST) & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                            new_src_a = sa;
                            new_src_b = sb;
                        }
                    }
                }
            } else if ((rt == (UOP_MOV & UOP_MASK)) || (rt == (UOP_MOVZX & UOP_MASK))) {
                if (cold_flag_size_ok(ru->src_reg_a)) {
                    new_type  = ((is_jz ? UOP_CMP_IMM_JZ_DEST : UOP_CMP_IMM_JNZ_DEST) & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                    new_src_a = ru->src_reg_a;
                    new_imm   = 0;
                }
            } else if (rt == (UOP_AND_IMM & UOP_MASK)) {
                ir_reg_t src = ru->src_reg_a;
                if (ir_reg_is(src, IREG_flags_res)) {
                    /* Trace MOVZX(flags_res, src_B/W) + AND_IMM(flags_res, flags_res, imm) */
                    src = invalid_ir_reg;
                    for (int k = res_idx - 1; k >= s; k--) {
                        const uop_t *mu = &ir->uops[k];
                        if (((mu->type & UOP_MASK) == (UOP_MOVZX & UOP_MASK))
                            && cold_flag_same_reg_ver(mu->dest_reg_a, ru->src_reg_a)
                            && cold_flag_size_ok(mu->src_reg_a)) {
                            const int msz = IREG_GET_SIZE(mu->src_reg_a.reg);
                            if (((msz == IREG_SIZE_B) || (msz == IREG_SIZE_BH)) ? (ru->imm_data <= 0xffu)
                                                                                 : (msz == IREG_SIZE_W) ? (ru->imm_data <= 0xffffu) : 1)
                                src = mu->src_reg_a;
                            break;
                        }
                    }
                }
                if (!ir_reg_is_invalid(src) && cold_flag_size_ok(src)) {
                    new_type  = is_jz ? UOP_TEST_IMM_JZ_DEST_COLD : UOP_TEST_IMM_JNZ_DEST_COLD;
                    new_src_a = src;
                    new_imm   = ru->imm_data;
                }
            } else if (rt == (UOP_AND & UOP_MASK)) {
                if (cold_flag_sizes_pair_ok(ru->src_reg_a, ru->src_reg_b)) {
                    new_type  = is_jz ? UOP_TEST_JZ_DEST_COLD : UOP_TEST_JNZ_DEST_COLD;
                    new_src_a = ru->src_reg_a;
                    new_src_b = ru->src_reg_b;
                }
            } else if (rt == (UOP_SUB_IMM & UOP_MASK)) {
                if (cold_flag_size_ok(ru->src_reg_a)) {
                    new_type  = ((is_jz ? UOP_CMP_IMM_JZ_DEST : UOP_CMP_IMM_JNZ_DEST) & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                    new_src_a = ru->src_reg_a;
                    new_imm   = ru->imm_data;
                }
            } else if (rt == (UOP_SUB & UOP_MASK)) {
                if (cold_flag_sizes_pair_ok(ru->src_reg_a, ru->src_reg_b)) {
                    new_type  = ((is_jz ? UOP_CMP_JZ_DEST : UOP_CMP_JNZ_DEST) & ~UOP_TYPE_ORDER_BARRIER) | UOP_TYPE_COLD;
                    new_src_a = ru->src_reg_a;
                    new_src_b = ru->src_reg_b;
                }
            }
        }

        if (new_type == UOP_INVALID)
            continue;

        /* Ensure new_src_a / new_src_b are NOT written in [s..j-1] and have refcount headroom. */
        if (cold_flag_is_flag_reg(new_src_a) || cold_flag_is_flag_reg(new_src_b))
            continue;
        if (reg_version[IREG_GET_REG(new_src_a.reg)][new_src_a.version].refcount >= 255)
            continue;
        if (!ir_reg_is_invalid(new_src_b)
            && (reg_version[IREG_GET_REG(new_src_b.reg)][new_src_b.version].refcount >= 255))
            continue;

        /* Verify every version written in [s..j-1] is only read within [s..j]. */
        int refs_ok  = 1;
        int need_res = 0;
        int need_op  = 0;
        int need_op1 = 0;
        int need_op2 = 0;

        for (int k = s; k < j; k++) {
            const uop_t *ku = &ir->uops[k];
            if ((k == pc_imm_idx) || ((ku->type & UOP_MASK) == UOP_INVALID))
                continue;
            const int dr = IREG_GET_REG(ku->dest_reg_a.reg);
            if (dr == IREG_GET_REG(IREG_flags_res))
                need_res = 1;
            else if (dr == IREG_GET_REG(IREG_flags_op))
                need_op = 1;
            else if (dr == IREG_GET_REG(IREG_flags_op1))
                need_op1 = 1;
            else if (dr == IREG_GET_REG(IREG_flags_op2))
                need_op2 = 1;

            int internal_reads = 0;
            for (int m = k + 1; m <= j; m++) {
                const uop_t *mu = &ir->uops[m];
                if ((mu->type & UOP_MASK) == UOP_INVALID)
                    continue;
                if (cold_flag_same_reg_ver(mu->src_reg_a, ku->dest_reg_a))
                    internal_reads++;
                if (cold_flag_same_reg_ver(mu->src_reg_b, ku->dest_reg_a))
                    internal_reads++;
                if (cold_flag_same_reg_ver(mu->src_reg_c, ku->dest_reg_a))
                    internal_reads++;
            }
            if (reg_version[dr][ku->dest_reg_a.version].refcount != internal_reads) {
                refs_ok = 0;
                break;
            }
        }
        if (!refs_ok)
            continue;

        /* Verify all written flag regs are overwritten on the hot path (and on
           any intervening skipped cold exits!) before any read, barrier, or exit. */
        int dead = 0;
        for (int f = u->jump_dest_uop; f < ir->wr_pos; f++) {
            if (dest_cnt[f] != 0)
                break;
            const uop_t   *fu = &ir->uops[f];
            const uint32_t ft = fu->type & UOP_MASK;

            if (ft == UOP_INVALID)
                continue;
            if ((fu->type & UOP_TYPE_COLD) && (fu->jump_dest_uop > f) && (fu->jump_dest_uop <= ir->wr_pos)
                && !codegen_cold_rejoins(ir, f)) {
                if (cold_flag_uop_reads_mask(fu, need_res, need_op, need_op1, need_op2))
                    break;
                /* If any flag reg we're sinking is still live, the skipped cold
                   exit must itself overwrite those flag regs before exiting! */
                int c_res = need_res, c_op = need_op, c_op1 = need_op1, c_op2 = need_op2;
                int c_ok  = 1;
                for (int ck = f + 1; ck < fu->jump_dest_uop; ck++) {
                    const uop_t   *cku = &ir->uops[ck];
                    const uint32_t ckt = cku->type & UOP_MASK;
                    if (ckt == UOP_INVALID)
                        continue;
                    if ((c_res || c_op || c_op1 || c_op2) && cold_flag_uop_reads_mask(cku, c_res, c_op, c_op1, c_op2)) {
                        c_ok = 0;
                        break;
                    }
                    if (!ir_reg_is_invalid(cku->dest_reg_a) && reg_is_native_size(cku->dest_reg_a)) {
                        if (ir_reg_is(cku->dest_reg_a, IREG_flags_res))
                            c_res = 0;
                        else if (ir_reg_is(cku->dest_reg_a, IREG_flags_op) && (ckt == (UOP_MOV_IMM & UOP_MASK))
                                 && cold_flag_op_is_full(cku->imm_data)) {
                            c_op = 0;
                            if (cold_flag_op_kills_op12(cku->imm_data))
                                c_op1 = c_op2 = 0;
                        } else if (ir_reg_is(cku->dest_reg_a, IREG_flags_op1))
                            c_op1 = 0;
                        else if (ir_reg_is(cku->dest_reg_a, IREG_flags_op2))
                            c_op2 = 0;
                    }
                }
                if (!c_ok || c_res || c_op || c_op1 || c_op2)
                    break;
                f = fu->jump_dest_uop - 1;
                continue;
            }
            if (fu->type & (UOP_TYPE_JUMP | UOP_TYPE_BARRIER))
                break;
            if (cold_flag_uop_reads_mask(fu, need_res, need_op, need_op1, need_op2))
                break;
            if (!ir_reg_is_invalid(fu->dest_reg_a)) {
                if (ir_reg_is(fu->dest_reg_a, IREG_flags_res)) {
                    if (!reg_is_native_size(fu->dest_reg_a))
                        break;
                    need_res = 0;
                } else if (ir_reg_is(fu->dest_reg_a, IREG_flags_op)) {
                    if (!reg_is_native_size(fu->dest_reg_a) || (ft != (UOP_MOV_IMM & UOP_MASK))
                        || !cold_flag_op_is_full(fu->imm_data))
                        break;
                    need_op = 0;
                    if (cold_flag_op_kills_op12(fu->imm_data))
                        need_op1 = need_op2 = 0;
                } else if (ir_reg_is(fu->dest_reg_a, IREG_flags_op1)) {
                    if (!reg_is_native_size(fu->dest_reg_a))
                        break;
                    need_op1 = 0;
                } else if (ir_reg_is(fu->dest_reg_a, IREG_flags_op2)) {
                    if (!reg_is_native_size(fu->dest_reg_a))
                        break;
                    need_op2 = 0;
                }
            }
            if (!need_res && !need_op && !need_op1 && !need_op2) {
                dead = 1;
                break;
            }
        }
        if (!dead)
            continue;

        /* Rewrite branch and reorder [s..j]: place any hoisted MOV_IMM(IREG_pc)
           first (stays on hot path, deferred at zero cost), then the branch,
           then the sunk flag uops inside the cold body. */
        uop_t br = ir->uops[j];
        reg_version[IREG_GET_REG(br.src_reg_a.reg)][br.src_reg_a.version].refcount--;
        if (!ir_reg_is_invalid(br.src_reg_b))
            reg_version[IREG_GET_REG(br.src_reg_b.reg)][br.src_reg_b.version].refcount--;
        br.type      = new_type;
        br.src_reg_a = new_src_a;
        br.src_reg_b = new_src_b;
        br.imm_data  = new_imm;
        br.imm_data2 = new_imm2;
        reg_version[IREG_GET_REG(new_src_a.reg)][new_src_a.version].refcount++;
        if (!ir_reg_is_invalid(new_src_b))
            reg_version[IREG_GET_REG(new_src_b.reg)][new_src_b.version].refcount++;

        if (pc_imm_idx >= 0) {
            uop_t pc_uop = ir->uops[pc_imm_idx];
            for (int k = pc_imm_idx - 1; k >= s; k--)
                ir->uops[k + 1] = ir->uops[k];
            ir->uops[s] = pc_uop;
            for (int k = j - 1; k >= (s + 1); k--)
                ir->uops[k + 1] = ir->uops[k];
            ir->uops[s + 1] = br;
        } else {
            for (int k = j - 1; k >= s; k--)
                ir->uops[k + 1] = ir->uops[k];
            ir->uops[s] = br;
        }
        for (int k = s; k <= j; k++) {
            if (((ir->uops[k].type & UOP_MASK) != UOP_INVALID) && !ir_reg_is_invalid(ir->uops[k].dest_reg_a)) {
                const int dr = IREG_GET_REG(ir->uops[k].dest_reg_a.reg);
                const int dv = ir->uops[k].dest_reg_a.version;
                reg_version[dr][dv].parent_uop = k;
            }
        }
    }
}
#endif

typedef struct cold_ref_save_t {
    uint8_t  reg;
    uint8_t  ver;
    uint16_t refcount;
} cold_ref_save_t;

#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
static int
codegen_direct_scan_uop(const uop_t *u, int *env_dirty, int *ras_flags_dirty, int *indirect_dirty, int *ibtc_unsafe)
{
    const uint32_t t = u->type & UOP_MASK;

    if (t == (UOP_CALL_INSTRUCTION_FUNC & UOP_MASK)) {
        if ((u->p != (const void *) x87_dyn_fdiv)
            && (u->p != (const void *) x87_dyn_fdiv_rc)
            && (u->p != (const void *) x87_dyn_ftst_nan)
            && (u->p != (const void *) dynarec_fetch_walk))
            *ibtc_unsafe = 1;
        return 0;
    }
    if ((t == (UOP_CALL_FUNC_ORDERED & UOP_MASK))
        || (t == (UOP_CALL_FUNC & UOP_MASK))
        || (t == (UOP_CALL_FUNC_RESULT & UOP_MASK))) {
        if (!codegen_flags_is_helper(u->p)
            && (u->p != (const void *) fpu_postamble)
            && (u->p != (const void *) x87_legacy_pending_entry)
            && (u->p != (const void *) x87_legacy_pending)
            && (u->p != (const void *) dynarec_fetch_walk)) {
            if (t != (UOP_CALL_FUNC_ORDERED & UOP_MASK))
                *indirect_dirty = 1;
            *ibtc_unsafe = 1;
        }
        return 0;
    }
    if (t == (UOP_LOAD_SEG & UOP_MASK)) {
        *env_dirty = 1;
        return 0;
    }
    if (!ir_reg_is_invalid(u->dest_reg_a)) {
        if (ir_reg_is(u->dest_reg_a, IREG_CS_base) || ir_reg_is(u->dest_reg_a, IREG_CS_seg)) {
            *env_dirty      = 1;
            *indirect_dirty = 1;
            return 0;
        }
        if (ir_reg_is(u->dest_reg_a, IREG_flags)) {
            if (((t == (UOP_MOV & UOP_MASK)) && !ir_reg_is(u->src_reg_a, IREG_flags))
                || ((t == (UOP_OR_IMM & UOP_MASK)) && (u->imm_data & (T_FLAG | I_FLAG)))
                || ((t == (UOP_AND_IMM & UOP_MASK)) && ((~u->imm_data) & (T_FLAG | I_FLAG)))
                || ((t == (UOP_XOR_IMM & UOP_MASK)) && (u->imm_data & (T_FLAG | I_FLAG)))) {
                *env_dirty       = 1;
                *ras_flags_dirty = 1;
                *ibtc_unsafe     = 1;
                return 1;
            }
        } else if (ir_reg_is(u->dest_reg_a, IREG_eflags)) {
            if (!((t == (UOP_AND_IMM & UOP_MASK)) && ((u->imm_data & 0xffffu) == ((uint16_t) ~RF_FLAG)))) {
                *env_dirty       = 1;
                *ras_flags_dirty = 1;
                *ibtc_unsafe     = 1;
                return 1;
            }
        }
    }
    return 0;
}
#endif

typedef struct cold_defer_t {
    int                      start;
    int                      end;
    int                      rejoin;
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    int                      env_dirty;
    int                      ibtc_unsafe;
    int                      cycles_decreased;
#endif
    uint32_t                *patch1;
    uint32_t                *patch2;
    void                    *rejoin_addr;
    codegen_reg_cold_state_t reg_state;
    int                      nr_refs;
    cold_ref_save_t          refs[COLD_REF_MAX];
} cold_defer_t;

static cold_defer_t cold_defers[COLD_DEFER_MAX];
static int          nr_cold_defers;
static ir_data_t   *cold_defer_ir;

static int
cold_defer_add_ref(cold_defer_t *d, ir_reg_t r)
{
    uint8_t reg;
    uint8_t ver;

    if (ir_reg_is_invalid(r))
        return 1;
    reg = (uint8_t) IREG_GET_REG(r.reg);
    ver = r.version;
    for (int i = 0; i < d->nr_refs; i++) {
        if ((d->refs[i].reg == reg) && (d->refs[i].ver == ver))
            return 1;
    }
    if (d->nr_refs >= COLD_REF_MAX)
        return 0;
    d->refs[d->nr_refs].reg      = reg;
    d->refs[d->nr_refs].ver      = ver;
    d->refs[d->nr_refs].refcount = reg_version[reg][ver].refcount;
    d->nr_refs++;
    return 1;
}

static int
cold_defer_try(ir_data_t *ir, codeblock_t *block, int c, int rejoin
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
               ,
               int env_dirty, int ibtc_unsafe, int cycles_decreased
#endif
)
{
    const uop_t  *uop   = &ir->uops[c];
    const int     start = c + 1;
    const int     end   = uop->jump_dest_uop;
    cold_defer_t *d;

    if (nr_cold_defers >= COLD_DEFER_MAX)
        return 0;
    d          = &cold_defers[nr_cold_defers];
    d->nr_refs = 0;
    codegen_reg_cold_save(&d->reg_state);

    for (int s = 0; s < CODEGEN_HOST_REGS; s++) {
        if (!cold_defer_add_ref(d, d->reg_state.regs[s]))
            return 0;
    }
    for (int s = 0; s < CODEGEN_HOST_FP_REGS; s++) {
        if (!cold_defer_add_ref(d, d->reg_state.fp_regs[s]))
            return 0;
    }
    for (int k = start; k < end; k++) {
        const uop_t *ku = &ir->uops[k];

        if ((ku->type & UOP_MASK) == UOP_INVALID)
            continue;
        if (ku->type & UOP_TYPE_PARAMS_REGS) {
            if (!cold_defer_add_ref(d, ku->src_reg_a)
                || !cold_defer_add_ref(d, ku->src_reg_b)
                || !cold_defer_add_ref(d, ku->src_reg_c))
                return 0;
        }
    }

    /* Decrement refcounts for reads inside the cold region now so the hot
       path past `end` sees the exact same refcounts as inline compilation. */
    for (int k = start; k < end; k++) {
        const uop_t *ku = &ir->uops[k];

        if (((ku->type & UOP_MASK) == UOP_INVALID) || !(ku->type & UOP_TYPE_PARAMS_REGS))
            continue;
        if (!ir_reg_is_invalid(ku->src_reg_a)) {
            uint16_t *rc = &reg_version[IREG_GET_REG(ku->src_reg_a.reg)][ku->src_reg_a.version].refcount;
            if (*rc > 0)
                (*rc)--;
        }
        if (!ir_reg_is_invalid(ku->src_reg_b)) {
            uint16_t *rc = &reg_version[IREG_GET_REG(ku->src_reg_b.reg)][ku->src_reg_b.version].refcount;
            if (*rc > 0)
                (*rc)--;
        }
        if (!ir_reg_is_invalid(ku->src_reg_c)) {
            uint16_t *rc = &reg_version[IREG_GET_REG(ku->src_reg_c.reg)][ku->src_reg_c.version].refcount;
            if (*rc > 0)
                (*rc)--;
        }
    }

    codegen_cold_branch_emit(block, uop, &d->patch1, &d->patch2);
    d->start       = start;
    d->end         = end;
    d->rejoin      = rejoin;
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    d->env_dirty        = env_dirty;
    d->ibtc_unsafe      = ibtc_unsafe;
    d->cycles_decreased = cycles_decreased;
#endif
    d->rejoin_addr = codegen_cold_cur_addr();
    nr_cold_defers++;
    return 1;
}

void
codegen_ir_emit_cold_regions(codeblock_t *block)
{
    ir_data_t *ir = cold_defer_ir;

    for (int i = 0; i < nr_cold_defers; i++) {
        cold_defer_t *d = &cold_defers[i];

        codegen_cold_patch(block, d->patch1);
        if (d->patch2)
            codegen_cold_patch(block, d->patch2);

        for (int r = 0; r < d->nr_refs; r++)
            reg_version[d->refs[r].reg][d->refs[r].ver].refcount = d->refs[r].refcount;
        codegen_reg_cold_load(&d->reg_state);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        int      cold_pc_known    = 0;
        uint32_t cold_pc_val      = 0;
        int      cold_cyc_dec     = d->cycles_decreased;
        int      cold_env_dirty   = d->env_dirty;
        int      cold_ibtc_unsafe = d->ibtc_unsafe;
        int      cold_dummy_ras   = 0;
        int      cold_dummy_ind   = 0;
#    endif

        for (int c = d->start; c < d->end; c++) {
            uop_t *uop = &ir->uops[c];

            if (uop->type & UOP_TYPE_BARRIER) {
                codegen_backend_mxcsr_flush(block);
                codegen_reg_flush_invalidate(ir, block);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                cold_pc_known = 0;
#    endif
            }
#    ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
            else if (uop->type & UOP_TYPE_JUMP_DEST) {
                codegen_backend_mxcsr_flush(block);
                codegen_reg_flush(ir, block);
            }
#    endif
            if (uop->type & UOP_TYPE_JUMP_DEST) {
                uop_t *uop_dest = uop;

                codegen_backend_mxcsr_flush(block);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                cold_pc_known = 0;
#    endif
                while (uop_dest->jump_list_next != -1) {
                    uop_dest = &ir->uops[uop_dest->jump_list_next];
                    codegen_set_jump_dest(block, uop_dest->p);
                }
            }
            if ((uop->type & UOP_MASK) == UOP_INVALID)
                continue;
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            codegen_direct_scan_uop(uop, &cold_env_dirty, &cold_dummy_ras, &cold_dummy_ind, &cold_ibtc_unsafe);
            if (!ir_reg_is_invalid(uop->dest_reg_a)) {
                if (ir_reg_is(uop->dest_reg_a, IREG_pc)) {
                    if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)) {
                        cold_pc_known = 1;
                        cold_pc_val   = (uint32_t) uop->imm_data;
                    } else {
                        cold_pc_known = 0;
                    }
                } else if (ir_reg_is(uop->dest_reg_a, IREG_cycles)) {
                    if ((((uop->type & UOP_MASK) == (UOP_ADD_IMM & UOP_MASK)) && ((int32_t) uop->imm_data < 0))
                        || (((uop->type & UOP_MASK) == (UOP_SUB_IMM & UOP_MASK)) && ((int32_t) uop->imm_data > 0)))
                        cold_cyc_dec = 1;
                }
            }
#    endif
            if (!codegen_backend_mxcsr_uop_preserves(uop))
                codegen_backend_mxcsr_flush(block);

#    ifdef CODEGEN_BACKEND_HAS_MOV_IMM
            if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)
                && reg_is_native_size(uop->dest_reg_a)
                && codegen_reg_can_write_imm(block, uop->dest_reg_a)
                && (reg_version[IREG_GET_REG(uop->dest_reg_a.reg)][uop->dest_reg_a.version].refcount <= 0)
#        ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
                && codegen_reg_try_drop_for_imm(uop->dest_reg_a)) {
                codegen_reg_defer_imm(block, uop->dest_reg_a, uop->imm_data);
#        else
                && !codegen_reg_is_loaded(uop->dest_reg_a)) {
                codegen_reg_write_imm(block, uop->dest_reg_a, uop->imm_data);
#        endif
            } else
#    endif
                if ((uop->type & UOP_MASK) == (UOP_MOV & UOP_MASK)
                    && (reg_version[IREG_GET_REG(uop->src_reg_a.reg)][uop->src_reg_a.version].refcount <= 1)
                    && reg_is_native_size(uop->src_reg_a)
                    && reg_is_native_size(uop->dest_reg_a)
                    && (ireg_is_byte_accessed(IREG_GET_REG(uop->src_reg_a.reg))
                        || !ireg_is_byte_accessed(IREG_GET_REG(uop->dest_reg_a.reg)))) {
                codegen_reg_alloc_register(invalid_ir_reg, uop->src_reg_a, invalid_ir_reg, invalid_ir_reg);
                uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
                codegen_reg_rename(block, uop->src_reg_a, uop->dest_reg_a, 0);
                if (uop->type & UOP_TYPE_ORDER_BARRIER)
                    codegen_reg_flush(ir, block);
            } else {
                if (uop->type & UOP_TYPE_PARAMS_REGS) {
                    codegen_reg_alloc_register(uop->dest_reg_a, uop->src_reg_a, uop->src_reg_b, uop->src_reg_c);
                    if (uop->src_reg_a.reg != IREG_INVALID)
                        uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
                    if (uop->src_reg_b.reg != IREG_INVALID)
                        uop->src_reg_b_real = codegen_reg_alloc_read_reg(block, uop->src_reg_b, NULL);
                    if (uop->src_reg_c.reg != IREG_INVALID)
                        uop->src_reg_c_real = codegen_reg_alloc_read_reg(block, uop->src_reg_c, NULL);
                }
                if (uop->type & UOP_TYPE_ORDER_BARRIER) {
#    ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
                    if (codegen_uop_is_lazy(uop))
                        codegen_reg_flush_lazy(ir, block);
                    else
#    endif
                        codegen_reg_flush(ir, block);
                }
                if (uop->type & UOP_TYPE_PARAMS_REGS) {
                    if (uop->dest_reg_a.reg != IREG_INVALID)
                        uop->dest_reg_a_real = codegen_reg_alloc_write_reg(block, uop->dest_reg_a);
                }
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                if (((uop->type & UOP_MASK) == (UOP_JMP & UOP_MASK)) && (uop->p == codegen_exit_rout)) {
                    const int cyc_ok = (cold_cyc_dec || (uop->imm_data2 < 0));
                    const int mode   = (!cold_env_dirty && cold_pc_known && cyc_ok) ? 1
                                     : (!cold_ibtc_unsafe && cyc_ok)                ? 3
                                                                                    : 0;
                    codegen_direct_exit_set(mode, cold_pc_val);
                }
#    endif
                uop_handlers[uop->type & UOP_MASK](block, uop);
#    ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
                codegen_lazy_site = NULL;
#    endif
                if (uop->type & UOP_TYPE_ORDER_BARRIER)
                    codegen_reg_drop_cycles();
            }

            if (uop->type & UOP_TYPE_JUMP) {
                uop_t *uop_dest = &ir->uops[uop->jump_dest_uop];

                while (uop_dest->jump_list_next != -1)
                    uop_dest = &ir->uops[uop_dest->jump_list_next];
                uop_dest->jump_list_next = c;
                ir->uops[uop->jump_dest_uop].type |= UOP_TYPE_JUMP_DEST;
            }
        }

        codegen_backend_mxcsr_flush(block);
        if (d->rejoin) {
            codegen_reg_cold_rejoin(block);
            codegen_cold_emit_jmp(block, d->rejoin_addr);
        }
    }
    nr_cold_defers = 0;
}
#endif

#if (defined __amd64__ || defined _M_X64) && defined CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
/* Post-dead-list memory peephole pass on x86-64:
   Fold single-use (or 2-use RMW) volatile IREG_ea_tmp ADD_IMM/SUB_IMM offsets
   directly into MEM_LOAD / MEM_STORE imm_data, and convert aligned MOV_IMM
   addresses into MEM_LOAD_ABS / MEM_STORE_ABS. Runs after
   codegen_late_limits_pass() so fused wide0 limit tests have already released
   their IREG_ea_tmp reference. */
static uint8_t mem_peep_jump_dest[UOP_NR_MAX + 1];

static int
mem_peep_uop_size(const uop_t *m, uint32_t mt)
{
    int reg_size;

    switch (mt) {
        case UOP_MEM_LOAD_REG & UOP_MASK:
            reg_size = IREG_GET_SIZE(m->dest_reg_a.reg);
            if ((reg_size == IREG_SIZE_B) || (reg_size == IREG_SIZE_BH))
                return 1;
            if (reg_size == IREG_SIZE_W)
                return 2;
            if (reg_size == IREG_SIZE_L)
                return 4;
            if (reg_size == IREG_SIZE_Q)
                return 8;
            if (reg_size == IREG_SIZE_X)
                return 16;
            return 0;
        case UOP_MEM_STORE_REG & UOP_MASK:
            reg_size = IREG_GET_SIZE(m->src_reg_c.reg);
            if ((reg_size == IREG_SIZE_B) || (reg_size == IREG_SIZE_BH))
                return 1;
            if (reg_size == IREG_SIZE_W)
                return 2;
            if (reg_size == IREG_SIZE_L)
                return 4;
            if (reg_size == IREG_SIZE_Q)
                return 8;
            if (reg_size == IREG_SIZE_X)
                return 16;
            return 0;
        case UOP_MEM_LOAD_SINGLE & UOP_MASK:
        case UOP_MEM_STORE_SINGLE & UOP_MASK:
        case UOP_MEM_STORE_IMM_32 & UOP_MASK:
            return 4;
        case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
        case UOP_MEM_STORE_DOUBLE & UOP_MASK:
            return 8;
        case UOP_MEM_STORE_IMM_8 & UOP_MASK:
            return 1;
        case UOP_MEM_STORE_IMM_16 & UOP_MASK:
            return 2;
        default:
            return 0;
    }
}

static void
codegen_mem_peephole_pass(ir_data_t *ir)
{
    memset(mem_peep_jump_dest, 0, (size_t) (ir->wr_pos + 1));
    for (int j = 0; j < ir->nr_jump_uops; j++) {
        const uop_t *ju = &ir->uops[ir->jump_uops[j]];

        if (((ju->type & UOP_MASK) != UOP_INVALID) && (ju->jump_dest_uop >= 0) && (ju->jump_dest_uop <= ir->wr_pos))
            mem_peep_jump_dest[ju->jump_dest_uop] = 1;
    }

    /* Fold single-use / 2-use-RMW volatile IREG_ea_tmp ADD_IMM/SUB_IMM/MOV_IMM */
    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t         *a  = &ir->uops[c];
        const uint32_t at = a->type & UOP_MASK;
        int            rc;
        int            d;
        int            base_reg = -1;
        uop_t         *m;
        uint32_t       mt;

        if ((at != (UOP_ADD_IMM & UOP_MASK)) && (at != (UOP_SUB_IMM & UOP_MASK)) && (at != (UOP_MOV_IMM & UOP_MASK)))
            continue;
        if (ir_reg_is_invalid(a->dest_reg_a) || (IREG_GET_REG(a->dest_reg_a.reg) != IREG_ea_tmp) || (IREG_GET_SIZE(a->dest_reg_a.reg) != IREG_SIZE_L))
            continue;

        rc = reg_version[IREG_GET_REG(a->dest_reg_a.reg)][a->dest_reg_a.version].refcount;
        if (rc == 0) {
            flags_dead_unread(a->src_reg_a);
            a->type = UOP_INVALID;
            continue;
        }
        if (rc == 2) {
            /* Fold 2-use MOV_IMM or ADD_IMM/SUB_IMM address into RMW
               MEM_LOAD_REG + MEM_STORE_REG (e.g. INC/DEC/ADD/SUB/AND/OR/XOR). */
            int d1 = -1;
            int d2 = -1;

            if (at != (UOP_MOV_IMM & UOP_MASK)) {
                if (ir_reg_is_invalid(a->src_reg_a) || (IREG_GET_SIZE(a->src_reg_a.reg) != IREG_SIZE_L))
                    continue;
                base_reg = IREG_GET_REG(a->src_reg_a.reg);
                if (reg_version[base_reg][a->src_reg_a.version].refcount >= 255)
                    continue;
            }

            for (int k = c + 1; (k < ir->wr_pos) && ((k - c) <= 24); k++) {
                const uop_t   *ku = &ir->uops[k];
                const uint32_t kt = ku->type & UOP_MASK;

                if (mem_peep_jump_dest[k])
                    break;
                if (kt == UOP_INVALID)
                    continue;
                if (((!ir_reg_is_invalid(ku->src_reg_a)) && (ku->src_reg_a.reg == a->dest_reg_a.reg) && (ku->src_reg_a.version == a->dest_reg_a.version))
                    || ((!ir_reg_is_invalid(ku->src_reg_b)) && (ku->src_reg_b.reg == a->dest_reg_a.reg) && (ku->src_reg_b.version == a->dest_reg_a.version))
                    || ((!ir_reg_is_invalid(ku->src_reg_c)) && (ku->src_reg_c.reg == a->dest_reg_a.reg) && (ku->src_reg_c.version == a->dest_reg_a.version))) {
                    if (d1 < 0)
                        d1 = k;
                    else {
                        d2 = k;
                        break;
                    }
                    if (!ir_reg_is_invalid(ku->dest_reg_a) && (base_reg >= 0) && (IREG_GET_REG(ku->dest_reg_a.reg) == base_reg)) {
                        d1 = -1;
                        break;
                    }
                    continue;
                }
                if (ku->type & (UOP_TYPE_JUMP | UOP_TYPE_BARRIER | UOP_TYPE_COLD))
                    break;
                if (!ir_reg_is_invalid(ku->dest_reg_a)) {
                    const int dr = IREG_GET_REG(ku->dest_reg_a.reg);

                    if ((dr == IREG_ea_tmp) || ((base_reg >= 0) && (dr == base_reg)))
                        break;
                }
            }
            if ((d1 >= 0) && (d2 >= 0)) {
                uop_t         *m1  = &ir->uops[d1];
                uop_t         *m2  = &ir->uops[d2];
                const uint32_t mt1 = m1->type & UOP_MASK;
                const uint32_t mt2 = m2->type & UOP_MASK;

                if ((mt1 == (UOP_MEM_LOAD_REG & UOP_MASK)) && (mt2 == (UOP_MEM_STORE_REG & UOP_MASK))
                    && ir_reg_is_invalid(m1->src_reg_a) && !m1->is_a16 && (m1->imm_data == 0)
                    && (m1->src_reg_b.reg == a->dest_reg_a.reg) && (m1->src_reg_b.version == a->dest_reg_a.version)
                    && ir_reg_is_invalid(m2->src_reg_a) && !m2->is_a16 && (m2->imm_data == 0)
                    && (m2->src_reg_b.reg == a->dest_reg_a.reg) && (m2->src_reg_b.version == a->dest_reg_a.version)) {
                    if (at == (UOP_MOV_IMM & UOP_MASK)) {
                        const int sz1 = mem_peep_uop_size(m1, mt1);
                        const int sz2 = mem_peep_uop_size(m2, mt2);

                        if (!(m1->late_limits & LATE_LIMIT_TOP) && !(m2->late_limits & LATE_LIMIT_TOP)
                            && ((sz1 == 1) || (sz1 == 2) || (sz1 == 4)) && ((sz2 == 1) || (sz2 == 2) || (sz2 == 4))
                            && ((a->imm_data & (uint32_t) (sz1 - 1)) == 0) && ((a->imm_data & (uint32_t) (sz2 - 1)) == 0)) {
                            m1->type      = UOP_MEM_LOAD_ABS;
                            m1->src_reg_b = invalid_ir_reg;
                            m1->imm_data  = a->imm_data;
                            if ((m1->late_limits == LATE_LIMIT_LOW) && (m1->imm_data >= (LOOKUP_HI_FIRST << 12)))
                                m1->late_limits = 0;

                            m2->type      = UOP_MEM_STORE_ABS;
                            m2->src_reg_b = m2->src_reg_c;
                            m2->src_reg_c = invalid_ir_reg;
                            m2->imm_data  = a->imm_data;
                            if ((m2->late_limits == LATE_LIMIT_LOW) && (m2->imm_data >= (LOOKUP_HI_FIRST << 12)))
                                m2->late_limits = 0;

                            flags_dead_unread(a->dest_reg_a);
                            flags_dead_unread(a->dest_reg_a);
                            a->type = UOP_INVALID;
                        }
                    } else {
                        const uint32_t disp = (at == (UOP_SUB_IMM & UOP_MASK)) ? (uint32_t) (-(int32_t) a->imm_data) : a->imm_data;

                        m1->src_reg_b = a->src_reg_a;
                        m1->imm_data  = disp;
                        m2->src_reg_b = a->src_reg_a;
                        m2->imm_data  = disp;
                        reg_version[base_reg][a->src_reg_a.version].refcount++;
                        flags_dead_unread(a->dest_reg_a);
                        flags_dead_unread(a->dest_reg_a);
                        a->type = UOP_INVALID;
                    }
                }
            }
            continue;
        }
        if (rc != 1)
            continue;

        if (at != (UOP_MOV_IMM & UOP_MASK)) {
            if (ir_reg_is_invalid(a->src_reg_a) || (IREG_GET_SIZE(a->src_reg_a.reg) != IREG_SIZE_L))
                continue;
            base_reg = IREG_GET_REG(a->src_reg_a.reg);
        }

        /* Scan forward past non-clobbering, non-barrier uops (such as
           IREG_cycles / IREG_oldpc / MOV_INT_DOUBLE) to the single consumer. */
        d = -1;
        for (int k = c + 1; (k < ir->wr_pos) && ((k - c) <= 16); k++) {
            const uop_t   *ku = &ir->uops[k];
            const uint32_t kt = ku->type & UOP_MASK;

            if (mem_peep_jump_dest[k])
                break;
            if (kt == UOP_INVALID)
                continue;
            if (((!ir_reg_is_invalid(ku->src_reg_a)) && (ku->src_reg_a.reg == a->dest_reg_a.reg) && (ku->src_reg_a.version == a->dest_reg_a.version))
                || ((!ir_reg_is_invalid(ku->src_reg_b)) && (ku->src_reg_b.reg == a->dest_reg_a.reg) && (ku->src_reg_b.version == a->dest_reg_a.version))
                || ((!ir_reg_is_invalid(ku->src_reg_c)) && (ku->src_reg_c.reg == a->dest_reg_a.reg) && (ku->src_reg_c.version == a->dest_reg_a.version))) {
                d = k;
                break;
            }
            if (ku->type & (UOP_TYPE_JUMP | UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_COLD))
                break;
            if (!ir_reg_is_invalid(ku->dest_reg_a)) {
                const int dr = IREG_GET_REG(ku->dest_reg_a.reg);

                if ((dr == IREG_ea_tmp) || ((base_reg >= 0) && (dr == base_reg)))
                    break;
            }
        }
        if (d < 0)
            continue;
        m  = &ir->uops[d];
        mt = m->type & UOP_MASK;
        if (!ir_reg_is_invalid(m->src_reg_a) || m->is_a16)
            continue;
        if ((m->src_reg_b.reg != a->dest_reg_a.reg) || (m->src_reg_b.version != a->dest_reg_a.version))
            continue;

        if (at == (UOP_MOV_IMM & UOP_MASK)) {
            if (m->late_limits & LATE_LIMIT_TOP)
                continue;
            if ((mt == (UOP_MEM_LOAD_REG & UOP_MASK)) || (mt == (UOP_MEM_STORE_REG & UOP_MASK))) {
                int sz;

                if (m->imm_data != 0)
                    continue;
                sz = mem_peep_uop_size(m, mt);
                if ((sz != 1) && (sz != 2) && (sz != 4))
                    continue;
                if ((a->imm_data & (uint32_t) (sz - 1)) != 0)
                    continue;

                if (mt == (UOP_MEM_LOAD_REG & UOP_MASK)) {
                    m->type      = UOP_MEM_LOAD_ABS;
                    m->src_reg_b = invalid_ir_reg;
                } else {
                    m->type      = UOP_MEM_STORE_ABS;
                    m->src_reg_b = m->src_reg_c;
                    m->src_reg_c = invalid_ir_reg;
                }
                m->imm_data = a->imm_data;
                if ((m->late_limits == LATE_LIMIT_LOW) && (m->imm_data >= (LOOKUP_HI_FIRST << 12)))
                    m->late_limits = 0;
                flags_dead_unread(a->dest_reg_a);
                a->type = UOP_INVALID;
            } else if ((mt == (UOP_MEM_LOAD_SINGLE & UOP_MASK)) || (mt == (UOP_MEM_STORE_SINGLE & UOP_MASK))
                       || (mt == (UOP_MEM_LOAD_DOUBLE & UOP_MASK)) || (mt == (UOP_MEM_STORE_DOUBLE & UOP_MASK))) {
                const int is_dbl = (mt == (UOP_MEM_LOAD_DOUBLE & UOP_MASK)) || (mt == (UOP_MEM_STORE_DOUBLE & UOP_MASK));

                if (m->imm_data != 0)
                    continue;
                if (is_dbl ? ((a->imm_data & 0xfffu) > 0xff8u) : ((a->imm_data & 3u) != 0))
                    continue;
                m->src_reg_b = invalid_ir_reg;
                m->imm_data  = a->imm_data;
                if ((m->late_limits == LATE_LIMIT_LOW) && (m->imm_data >= (LOOKUP_HI_FIRST << 12)))
                    m->late_limits = 0;
                flags_dead_unread(a->dest_reg_a);
                a->type = UOP_INVALID;
            }
        } else {
            const uint32_t disp = (at == (UOP_SUB_IMM & UOP_MASK)) ? (uint32_t) (-(int32_t) a->imm_data) : a->imm_data;

            if ((mt == (UOP_MEM_LOAD_REG & UOP_MASK)) || (mt == (UOP_MEM_LOAD_SINGLE & UOP_MASK)) || (mt == (UOP_MEM_LOAD_DOUBLE & UOP_MASK))
                || (mt == (UOP_MEM_STORE_REG & UOP_MASK)) || (mt == (UOP_MEM_STORE_SINGLE & UOP_MASK)) || (mt == (UOP_MEM_STORE_DOUBLE & UOP_MASK))) {
                if (m->imm_data != 0)
                    continue;
                m->src_reg_b = a->src_reg_a;
                m->imm_data  = disp;
                flags_dead_unread(a->dest_reg_a);
                a->type = UOP_INVALID;
            } else if ((mt == (UOP_MEM_STORE_IMM_8 & UOP_MASK)) || (mt == (UOP_MEM_STORE_IMM_16 & UOP_MASK)) || (mt == (UOP_MEM_STORE_IMM_32 & UOP_MASK))) {
                if (m->mem_off != 0)
                    continue;
                m->src_reg_b = a->src_reg_a;
                m->mem_off   = (int32_t) disp;
                flags_dead_unread(a->dest_reg_a);
                a->type = UOP_INVALID;
            }
        }
    }
}

/* Intra-block L0 TLB cache pass (x86-64): within each straight-line hot span
   (skipping non-rejoining OOL cold bodies), select chains of same-direction
   8/16/32-bit flat loads or stores sharing a base register (propagated across
   32-bit MOV and small ADD_IMM/SUB_IMM steps) with aligned offset deltas.
   The producer caches (page_nr, lookup2[page]) in (R8D, R9); consumers test
   (addr >> 12) == R8D and access [R9 + addr] directly. Interleaved non-L0
   loads and R8-safe stores preserve (R8D, R9) on their hot path and only
   invalidate R8D = -1 in their cold OOL slow stub (MEM_L0_CLOBBER_SLOW). */
static int
mem_l0_uop_safe_no_r8r9(uint32_t t)
{
    switch (t) {
        case UOP_INVALID:
        case UOP_MOV & UOP_MASK:
        case UOP_MOV_IMM & UOP_MASK:
        case UOP_MOVZX & UOP_MASK:
        case UOP_MOVSX & UOP_MASK:
        case UOP_ADD & UOP_MASK:
        case UOP_ADD_IMM & UOP_MASK:
        case UOP_ADD_LSHIFT & UOP_MASK:
        case UOP_SUB & UOP_MASK:
        case UOP_SUB_IMM & UOP_MASK:
        case UOP_AND & UOP_MASK:
        case UOP_AND_IMM & UOP_MASK:
        case UOP_OR & UOP_MASK:
        case UOP_OR_IMM & UOP_MASK:
        case UOP_XOR & UOP_MASK:
        case UOP_XOR_IMM & UOP_MASK:
        case UOP_ANDN & UOP_MASK:
        case UOP_SHL & UOP_MASK:
        case UOP_SHL_IMM & UOP_MASK:
        case UOP_SHR & UOP_MASK:
        case UOP_SHR_IMM & UOP_MASK:
        case UOP_SAR & UOP_MASK:
        case UOP_SAR_IMM & UOP_MASK:
        case UOP_ROL & UOP_MASK:
        case UOP_ROL_IMM & UOP_MASK:
        case UOP_ROR & UOP_MASK:
        case UOP_ROR_IMM & UOP_MASK:
        case UOP_CMP_SET & UOP_MASK:
        case UOP_TEST_SET & UOP_MASK:
        case UOP_BSWAP & UOP_MASK:
        case UOP_BSF & UOP_MASK:
        case UOP_BSR & UOP_MASK:
        case UOP_IMUL & UOP_MASK:
        case UOP_IMUL_OV & UOP_MASK:
        case UOP_MUL_HI & UOP_MASK:
        case UOP_IMUL_HI & UOP_MASK:
        case UOP_SHIFT_CL_FLAGS & UOP_MASK:
        case UOP_ADD_DF_STEP & UOP_MASK:
        case UOP_STORE_P_IMM & UOP_MASK:
        case UOP_STORE_P_IMM_8 & UOP_MASK:
        case UOP_STORE_P_IMM_16 & UOP_MASK:
        case UOP_MOV_PTR & UOP_MASK:
        case UOP_FADD & UOP_MASK:
        case UOP_FSUB & UOP_MASK:
        case UOP_FMUL & UOP_MASK:
        case UOP_FDIV & UOP_MASK:
        case UOP_FCOM & UOP_MASK:
        case UOP_FTST & UOP_MASK:
        case UOP_FSQRT & UOP_MASK:
        case UOP_FABS & UOP_MASK:
        case UOP_FCHS & UOP_MASK:
        case UOP_FROUND_S & UOP_MASK:
        case UOP_FRNDINT & UOP_MASK:
        case UOP_FP_ENTER & UOP_MASK:
        case UOP_MMX_ENTER & UOP_MASK:
        case UOP_MOV_DOUBLE_INT & UOP_MASK:
        case UOP_MOV_INT_DOUBLE & UOP_MASK:
#ifdef CODEGEN_BACKEND_HAS_SSE
        case UOP_SSE_ENTER & UOP_MASK:
        case UOP_SSE_BINOP & UOP_MASK:
        case UOP_SSE_UNOP & UOP_MASK:
        case UOP_SSE_PACK64 & UOP_MASK:
        case UOP_SSE_LANE & UOP_MASK:
#endif
            return 1;
        default:
            return 0;
    }
}

typedef struct mem_l0_op_t {
    uint16_t uop_idx;
    uint16_t group;
    int32_t  eff_off;       /* disp + reg_delta (exact when range_ok) */
    uint8_t  dir;           /* 1 = load, 2 = store */
    uint8_t  sz;            /* 1, 2, 4, 8, 16 */
    uint8_t  eff_mod;       /* eff_off & 15 */
    uint8_t  eligible;      /* can PRODUCE / CONSUME */
    uint8_t  r8_safe_nonl0; /* preserves R8/R9 on hot path when non-L0 */
    uint8_t  range_ok;      /* exact small signed eff_off valid for RANGE mode */
    uint8_t  late_low;      /* requires readlookup2_hi/writelookup2_hi (>= 0x10000) */
} mem_l0_op_t;

#define MEM_L0_SPAN_MAX 64

static inline int
mem_l0_compatible(const mem_l0_op_t *p, const mem_l0_op_t *q)
{
    /* A store producer (dir == 2) validates writelookup2[_hi][page], which mem.c
       only populates for symmetric readable+writable RAM pages, so it can
       serve both store and load consumers on the same base register group.
       If the consumer needs LATE_LIMIT_LOW (_hi table, pages >= 16), the
       producer must also have probed the _hi table so pages 0..15 never hit.
       Cap known offset deltas at +-256 bytes so far-apart struct fields
       don't straddle 4 KB page boundaries and trap to mem_load/store_long. */
    if (!p->eligible || !q->eligible)
        return 0;
    if (q->late_low && !p->late_low)
        return 0;
    if (p->range_ok && q->range_ok) {
        const int32_t d = q->eff_off - p->eff_off;
        if ((d < -256) || (d > 256))
            return 0;
    }
    return ((p->dir == q->dir) || (p->dir == 2)) && (p->group == q->group) && (q->sz <= p->sz)
        && (((uint32_t) (q->eff_mod - p->eff_mod) & (uint32_t) (q->sz - 1)) == 0u);
}

static void
mem_l0_assign_span(ir_data_t *ir, const mem_l0_op_t *ops, int nr)
{
    int     dp[MEM_L0_SPAN_MAX + 1];
    int8_t  choice_end[MEM_L0_SPAN_MAX];
    int16_t choice_min_delta[MEM_L0_SPAN_MAX];
    uint16_t choice_span[MEM_L0_SPAN_MAX];
    uint8_t choice_is_range[MEM_L0_SPAN_MAX];

    if (nr < 2)
        return;

    dp[nr] = 0;
    for (int i = nr - 1; i >= 0; i--) {
        int      best_score     = dp[i + 1];
        int      best_end       = -1;
        int16_t  best_min_delta = 0;
        uint16_t best_span      = 0;
        uint8_t  best_is_range  = 0;

        if (ops[i].eligible) {
            int     hits      = 0;
            int32_t min_delta = 0;
            int32_t max_end   = (int32_t) ops[i].sz;
            int     r_ok      = ops[i].range_ok;

            for (int e = i + 1; e < nr; e++) {
                if (mem_l0_compatible(&ops[i], &ops[e])) {
                    hits++;
                    if (r_ok) {
                        if (!ops[e].range_ok) {
                            r_ok = 0;
                        } else {
                            const int32_t delta = ops[e].eff_off - ops[i].eff_off;

                            if (delta < min_delta)
                                min_delta = delta;
                            if ((delta + (int32_t) ops[e].sz) > max_end)
                                max_end = delta + (int32_t) ops[e].sz;
                        }
                    }
                    const int32_t max_span = (hits >= 2) ? 512 : 256;
                    const int     is_range = r_ok && (min_delta >= -max_span) && (max_end <= max_span)
                        && ((max_end - min_delta) <= max_span);
                    const int     score    = (hits * (is_range ? 5 : 4) - 2) + dp[e + 1];

                    if (score > best_score) {
                        best_score     = score;
                        best_end       = e;
                        best_min_delta = (int16_t) min_delta;
                        best_span      = (uint16_t) (max_end - min_delta);
                        best_is_range  = (uint8_t) is_range;
                    }
                } else if (!ops[e].r8_safe_nonl0) {
                    break;
                }
            }
        }
        dp[i]               = best_score;
        choice_end[i]       = (int8_t) best_end;
        choice_min_delta[i] = best_min_delta;
        choice_span[i]      = best_span;
        choice_is_range[i]  = best_is_range;
    }

    for (int i = 0; i < nr;) {
        const int end = choice_end[i];

        if (end < 0) {
            i++;
            continue;
        }
        const int is_range = choice_is_range[i];
        uop_t    *u_prod   = &ir->uops[ops[i].uop_idx];

        if (is_range) {
            u_prod->mem_l0_tlb  = MEM_L0_RANGE_PRODUCE;
            u_prod->mem_l0_off  = (int16_t) (-choice_min_delta[i]);
            u_prod->mem_l0_span = choice_span[i];
        } else {
            u_prod->mem_l0_tlb = MEM_L0_PRODUCE;
        }

        for (int j = i + 1; j <= end; j++) {
            uop_t *uj = &ir->uops[ops[j].uop_idx];

            if (mem_l0_compatible(&ops[i], &ops[j])) {
                if (is_range) {
                    uj->mem_l0_tlb = MEM_L0_RANGE_CONSUME;
                    uj->mem_l0_off = (int16_t) (ops[j].eff_off - ops[i].eff_off);
                } else {
                    uj->mem_l0_tlb = MEM_L0_CONSUME;
                }
            } else {
                uj->mem_l0_tlb = MEM_L0_CLOBBER_SLOW;
            }
        }
        i = end + 1;
    }
}

static void
mem_l0_reset_regs(uint16_t *reg_group, int32_t *reg_delta, uint8_t *reg_delta_ok, uint16_t *next_group)
{
    for (int r = 0; r < IREG_COUNT; r++) {
        reg_group[r]    = (uint16_t) r;
        reg_delta[r]    = 0;
        reg_delta_ok[r] = 1;
    }
    *next_group = IREG_COUNT;
}

static void
codegen_mem_l0_tlb_pass(ir_data_t *ir, const codeblock_t *block)
{
    mem_l0_op_t ops[MEM_L0_SPAN_MAX];
    int         nr_ops = 0;
    uint16_t    reg_group[IREG_COUNT];
    int32_t     reg_delta[IREG_COUNT];
    uint8_t     reg_delta_ok[IREG_COUNT];
    uint16_t    next_group = IREG_COUNT;

    memset(mem_peep_jump_dest, 0, (size_t) ir->wr_pos);
    for (int c = 0; c < ir->wr_pos; c++) {
        const uop_t *u = &ir->uops[c];

        ir->uops[c].mem_l0_tlb  = MEM_L0_NONE;
        ir->uops[c].mem_l0_off  = 0;
        ir->uops[c].mem_l0_span = 0;
        if (((u->type & UOP_MASK) != UOP_INVALID) && (u->type & UOP_TYPE_JUMP)
            && (u->jump_dest_uop >= 0) && (u->jump_dest_uop < ir->wr_pos)) {
#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
            /* Non-rejoining OOL cold branches never branch back into the hot
               path at jump_dest_uop; skip marking their fallthrough as a join. */
            if ((u->type & UOP_TYPE_COLD) && (u->jump_dest_uop > c) && !codegen_cold_rejoins(ir, c))
                continue;
#endif
            mem_peep_jump_dest[u->jump_dest_uop] = 1;
        }
    }

    mem_l0_reset_regs(reg_group, reg_delta, reg_delta_ok, &next_group);

    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t         *u = &ir->uops[c];
        const uint32_t t = u->type & UOP_MASK;

        if (mem_peep_jump_dest[c]) {
            if (nr_ops >= 2)
                mem_l0_assign_span(ir, ops, nr_ops);
            nr_ops = 0;
            mem_l0_reset_regs(reg_group, reg_delta, reg_delta_ok, &next_group);
        }
        if (t == UOP_INVALID)
            continue;
#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
        if ((u->type & UOP_TYPE_COLD) && (u->jump_dest_uop > c) && (u->jump_dest_uop <= ir->wr_pos)
            && !codegen_cold_rejoins(ir, c)) {
            /* Non-rejoining OOL cold branch (e.g. FPU tag guard or promoted
               mid-block Jcc exit): hot fallthrough only executes CMP/TEST/COMISD
               + Jcc (never clobbers R8/R9), so skip the cold body. */
            c = u->jump_dest_uop - 1;
            continue;
        }
#endif
        if (u->type & (UOP_TYPE_JUMP | UOP_TYPE_BARRIER | UOP_TYPE_COLD)) {
            if (nr_ops >= 2)
                mem_l0_assign_span(ir, ops, nr_ops);
            nr_ops = 0;
            mem_l0_reset_regs(reg_group, reg_delta, reg_delta_ok, &next_group);
            continue;
        }

        const int is_load_reg = (t == (UOP_MEM_LOAD_REG & UOP_MASK)) || (t == (UOP_MEM_LOAD_SINGLE & UOP_MASK))
                             || (t == (UOP_MEM_LOAD_DOUBLE & UOP_MASK));
        const int is_load_abs = (t == (UOP_MEM_LOAD_ABS & UOP_MASK));
        const int is_store_imm = (t == (UOP_MEM_STORE_IMM_8 & UOP_MASK))
                              || (t == (UOP_MEM_STORE_IMM_16 & UOP_MASK))
                              || (t == (UOP_MEM_STORE_IMM_32 & UOP_MASK));
        const int is_store_reg = (t == (UOP_MEM_STORE_REG & UOP_MASK)) || (t == (UOP_MEM_STORE_SINGLE & UOP_MASK))
                              || (t == (UOP_MEM_STORE_DOUBLE & UOP_MASK)) || is_store_imm;
        const int is_store_abs = (t == (UOP_MEM_STORE_ABS & UOP_MASK));

        if (is_load_reg || is_load_abs || is_store_reg || is_store_abs) {
            if (nr_ops == MEM_L0_SPAN_MAX) {
                mem_l0_assign_span(ir, ops, nr_ops);
                nr_ops = 0;
                mem_l0_reset_regs(reg_group, reg_delta, reg_delta_ok, &next_group);
            }
            mem_l0_op_t   *op   = &ops[nr_ops++];
            const int      dir  = (is_store_reg || is_store_abs) ? 2 : 1;
            const int      sz   = mem_peep_uop_size(u, t);
            const uint32_t disp = is_store_imm ? (uint32_t) u->mem_off : u->imm_data;

            op->uop_idx  = (uint16_t) c;
            op->dir      = (uint8_t) dir;
            op->sz       = (uint8_t) sz;
            op->group    = 0;
            op->eff_off  = 0;
            op->eff_mod  = 0;
            op->eligible = 0;
            op->range_ok = 0;
            op->late_low = (u->late_limits & LATE_LIMIT_LOW) ? 1 : 0;

            if (dir == 1) {
                op->r8_safe_nonl0 = 1;
            } else if (t == (UOP_MEM_STORE_REG & UOP_MASK)) {
                op->r8_safe_nonl0 = (IREG_GET_SIZE(u->src_reg_c.reg) != IREG_SIZE_BH) ? 1 : 0;
            } else if (is_store_imm) {
                op->r8_safe_nonl0 = (ir_reg_is_invalid(u->src_reg_a) && (u->mem_off == 0)) ? 1 : 0;
            } else {
                /* MEM_STORE_SINGLE / MEM_STORE_DOUBLE / MEM_STORE_ABS */
                op->r8_safe_nonl0 = 1;
            }

            if ((is_load_reg || is_store_reg)
                && !(is_load_reg && codegen_uop_fastmem_read_ok(block, u))
                && !(is_store_reg && codegen_uop_fastmem_write_ok(block, u))
                && ir_reg_is_invalid(u->src_reg_a) && !u->is_a16
                && !ir_reg_is_invalid(u->src_reg_b) && (IREG_GET_SIZE(u->src_reg_b.reg) == IREG_SIZE_L)
                && ((sz == 1) || (sz == 2) || (sz == 4) || ((sz == 16) && u->mem_align16))) {
                int bh_conflict = 0;

                if (sz == 1) {
                    if ((t == (UOP_MEM_LOAD_REG & UOP_MASK)) && (IREG_GET_SIZE(u->dest_reg_a.reg) == IREG_SIZE_BH))
                        bh_conflict = 1;
                    else if ((t == (UOP_MEM_STORE_REG & UOP_MASK)) && (IREG_GET_SIZE(u->src_reg_c.reg) == IREG_SIZE_BH))
                        bh_conflict = 1;
                }
                if (!bh_conflict) {
                    const int     breg  = IREG_GET_REG(u->src_reg_b.reg);
                    const int32_t sdisp = (int32_t) disp;

                    op->eligible = 1;
                    op->group    = reg_group[breg];
                    op->eff_mod  = (uint8_t) ((disp + (uint32_t) reg_delta[breg]) & 15u);
                    if (reg_delta_ok[breg] && (sdisp >= -2048) && (sdisp <= 2048)) {
                        op->eff_off  = sdisp + reg_delta[breg];
                        op->range_ok = 1;
                    }
                }
            }

            if (!ir_reg_is_invalid(u->dest_reg_a)) {
                const int dreg = IREG_GET_REG(u->dest_reg_a.reg);

                reg_group[dreg]    = ++next_group;
                reg_delta[dreg]    = 0;
                reg_delta_ok[dreg] = 1;
            }
            continue;
        }

        if (!mem_l0_uop_safe_no_r8r9(t)) {
            if (nr_ops >= 2)
                mem_l0_assign_span(ir, ops, nr_ops);
            nr_ops = 0;
            mem_l0_reset_regs(reg_group, reg_delta, reg_delta_ok, &next_group);
            continue;
        }

        if (!ir_reg_is_invalid(u->dest_reg_a)) {
            const int dreg = IREG_GET_REG(u->dest_reg_a.reg);

            if ((t == (UOP_MOV & UOP_MASK))
                && (IREG_GET_SIZE(u->dest_reg_a.reg) == IREG_SIZE_L)
                && !ir_reg_is_invalid(u->src_reg_a)
                && (IREG_GET_SIZE(u->src_reg_a.reg) == IREG_SIZE_L)) {
                const int sreg = IREG_GET_REG(u->src_reg_a.reg);

                reg_group[dreg]    = reg_group[sreg];
                reg_delta[dreg]    = reg_delta[sreg];
                reg_delta_ok[dreg] = reg_delta_ok[sreg];
            } else if (((t == (UOP_ADD_IMM & UOP_MASK)) || (t == (UOP_SUB_IMM & UOP_MASK)))
                       && (IREG_GET_SIZE(u->dest_reg_a.reg) == IREG_SIZE_L)
                       && !ir_reg_is_invalid(u->src_reg_a)
                       && (IREG_GET_SIZE(u->src_reg_a.reg) == IREG_SIZE_L)
                       && ((int32_t) u->imm_data >= -2048) && ((int32_t) u->imm_data <= 2048)) {
                const int     sreg = IREG_GET_REG(u->src_reg_a.reg);
                const int32_t step = (t == (UOP_SUB_IMM & UOP_MASK)) ? (-(int32_t) u->imm_data) : (int32_t) u->imm_data;
                const int32_t nd   = reg_delta[sreg] + step;

                reg_group[dreg] = reg_group[sreg];
                if (reg_delta_ok[sreg] && (nd >= -2048) && (nd <= 2048)) {
                    reg_delta[dreg]    = nd;
                    reg_delta_ok[dreg] = 1;
                } else {
                    reg_delta[dreg]    = (int32_t) ((uint32_t) nd & 15u);
                    reg_delta_ok[dreg] = 0;
                }
            } else {
                reg_group[dreg]    = ++next_group;
                reg_delta[dreg]    = 0;
                reg_delta_ok[dreg] = 1;
            }
        }
    }

    if (nr_ops >= 2)
        mem_l0_assign_span(ir, ops, nr_ops);
}
#endif

#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
/*Whether cpu_state.pc is a constant after this uop: only as the last thing
  that may write it was a constant, on the one path that comes here*/
static void
link_pc_track(const uop_t *uop)
{
    if (uop->type & UOP_TYPE_BARRIER)
        codegen_link_pc_known = 0;
    if ((uop->type & UOP_TYPE_PARAMS_REGS) && !ir_reg_is_invalid(uop->dest_reg_a) && (IREG_GET_REG(uop->dest_reg_a.reg) == IREG_pc)) {
        codegen_link_pc_known = ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)) && (uop->dest_reg_a.reg == IREG_pc);
        codegen_link_pc       = uop->imm_data;
    }
    if ((uop->type & UOP_TYPE_PARAMS_IMM) && !(uop->type & UOP_TYPE_PARAMS_REGS) && (uop->p == &cpu_state.pc))
        codegen_link_pc_known = 0;
}
#endif

#ifdef CODEGEN_BACKEND_HAS_FPU_F32
static int16_t fpu_f32_region_delta[UOP_NR_MAX + 1];
static uint8_t fpu_f32_in_branch[UOP_NR_MAX];

static inline int
fpu_f32_is_d(ir_reg_t r)
{
    return !ir_reg_is_invalid(r) && (IREG_GET_SIZE(r.reg) == IREG_SIZE_D) && (r.version > 0);
}

static inline int
fpu_f32_get(ir_reg_t r)
{
    return fpu_f32_is_d(r) && ((reg_version[IREG_GET_REG(r.reg)][r.version].flags & REG_FLAGS_F32) != 0);
}

static inline void
fpu_f32_set(ir_reg_t r)
{
    reg_version[IREG_GET_REG(r.reg)][r.version].flags |= REG_FLAGS_F32;
}

static inline int
fpu_f32_clear(ir_reg_t r)
{
    if (fpu_f32_get(r)) {
        reg_version[IREG_GET_REG(r.reg)][r.version].flags &= (uint8_t) ~REG_FLAGS_F32;
        return 1;
    }
    return 0;
}

/* Under x87 PC=24 with round-to-nearest-even (CPU_STATUS_FPU_PC24 and
   !CPU_STATUS_FPU_RC_NZ), keep exact IEEE-754 binary32 SSA values natively in
   the low 32 bits of their XMM host register instead of widening to double on
   every load and rounding double->float->double after every FADD/FSUB/FMUL/
   FSQRT. Live-in values (version 0) stay f64; writebacks to cpu_state.ST[]
   convert f32->f64 at block exit or spill via REG_XMM_TEMP. */
static void
codegen_ir_fpu_f32_pass(ir_data_t *ir, const codeblock_t *block)
{
    const int nr      = ir->wr_pos;
    int       any_f32 = 0;
    int       depth   = 0;

    if (nr <= 0)
        return;
    if (!(block->flags & CODEBLOCK_HAS_FPU)
        || !(block->status & CPU_STATUS_FPU_PC24)
        || (block->status & CPU_STATUS_FPU_RC_NZ))
        return;

    /* Bail if the block modifies the x87 control word in-block (FLDCW), so
       precision/rounding mode is guaranteed constant throughout the block. */
    for (int c = 0; c < nr; c++) {
        if ((ir->uops[c].type & UOP_MASK) == (UOP_FP_CONTROL_SET & UOP_MASK))
            return;
    }

    /* Mark uops skipped over by any in-block forward jump (including cold
       regions and conditional branches like FCMOV/FDIV). Never tag a dest
       written inside a skipped region as REG_FLAGS_F32, so a join point
       cannot mix a skipped f64 prior version with an f32 version. */
    memset(fpu_f32_region_delta, 0, (size_t) (nr + 1) * sizeof(fpu_f32_region_delta[0]));
    for (int c = 0; c < nr; c++) {
        const uop_t *u = &ir->uops[c];

        if ((u->type & UOP_MASK) == UOP_INVALID)
            continue;
        if (u->type & UOP_TYPE_JUMP) {
            const int dest = u->jump_dest_uop;

            if ((dest > c) && (dest < nr)) {
                fpu_f32_region_delta[c + 1]++;
                fpu_f32_region_delta[dest]--;
            }
        }
    }
    for (int c = 0; c < nr; c++) {
        depth += fpu_f32_region_delta[c];
        fpu_f32_in_branch[c] = (uint8_t) (depth > 0);
    }

    /* Sub-pass 1 (Forward): optimistically tag SSA versions guaranteed to hold
       exact binary32 values. */
    for (int c = 0; c < nr; c++) {
        const uop_t   *u = &ir->uops[c];
        const uint32_t t = u->type & UOP_MASK;

        if ((t == UOP_INVALID) || fpu_f32_in_branch[c])
            continue;
        if (!fpu_f32_is_d(u->dest_reg_a))
            continue;

        switch (t) {
            case UOP_MEM_LOAD_SINGLE & UOP_MASK:
            case UOP_FROUND_S & UOP_MASK:
                fpu_f32_set(u->dest_reg_a);
                any_f32 = 1;
                break;

            case UOP_MOV_DOUBLE_INT & UOP_MASK: {
                const int src_sz = IREG_GET_SIZE(u->src_reg_a.reg);

                if (src_sz == IREG_SIZE_W) {
                    fpu_f32_set(u->dest_reg_a);
                    any_f32 = 1;
                } else if ((src_sz == IREG_SIZE_L) && !ir_reg_is_invalid(u->src_reg_a) && (u->src_reg_a.version > 0)) {
                    const uint16_t pu = reg_version[IREG_GET_REG(u->src_reg_a.reg)][u->src_reg_a.version].parent_uop;

                    if ((pu < (uint16_t) c) && ((ir->uops[pu].type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK))) {
                        const int32_t val = (int32_t) ir->uops[pu].imm_data;

                        if ((val >= -16777216) && (val <= 16777216)) {
                            fpu_f32_set(u->dest_reg_a);
                            any_f32 = 1;
                        }
                    }
                }
                break;
            }

            case UOP_MOV & UOP_MASK:
            case UOP_FABS & UOP_MASK:
            case UOP_FCHS & UOP_MASK:
                if (fpu_f32_get(u->src_reg_a)) {
                    fpu_f32_set(u->dest_reg_a);
                    any_f32 = 1;
                }
                break;

            case UOP_FADD & UOP_MASK:
            case UOP_FSUB & UOP_MASK:
            case UOP_FMUL & UOP_MASK:
            case UOP_FSQRT & UOP_MASK: {
                const int is_sqrt = (t == (UOP_FSQRT & UOP_MASK));
                const int in_ok   = fpu_f32_get(u->src_reg_a) && (is_sqrt || fpu_f32_get(u->src_reg_b));

                if (in_ok && (c + 1 < nr)) {
                    const uop_t         *nx = &ir->uops[c + 1];
                    const reg_version_t *rv = &reg_version[IREG_GET_REG(u->dest_reg_a.reg)][u->dest_reg_a.version];

                    if (!fpu_f32_in_branch[c + 1]
                        && !(nx->type & UOP_TYPE_JUMP_DEST)
                        && ((nx->type & UOP_MASK) == (UOP_FROUND_S & UOP_MASK))
                        && (nx->src_reg_a.reg == u->dest_reg_a.reg)
                        && (nx->src_reg_a.version == u->dest_reg_a.version)
                        && (rv->refcount == 1)
                        && (rv->uncounted == 0)
                        && !(rv->flags & REG_FLAGS_REQUIRED)) {
                        fpu_f32_set(u->dest_reg_a);
                        any_f32 = 1;
                    }
                }
                break;
            }

            default:
                break;
        }
    }

    if (!any_f32)
        return;

    /* Sub-pass 2 (Monotonic fixed-point demotion): clear REG_FLAGS_F32 on any
       SSA version read by an unsupported uop, and enforce format invariants on
       MOV/FABS/FCHS (dest == src) and FADD/FSUB/FMUL/FSQRT (dest => all srcs). */
    int changed;
    do {
        changed = 0;
        for (int c = nr - 1; c >= 0; c--) {
            const uop_t   *u = &ir->uops[c];
            const uint32_t t = u->type & UOP_MASK;

            if (t == UOP_INVALID)
                continue;

            switch (t) {
                case UOP_MOV & UOP_MASK:
                case UOP_FABS & UOP_MASK:
                case UOP_FCHS & UOP_MASK: {
                    const int d = fpu_f32_get(u->dest_reg_a);
                    const int a = fpu_f32_get(u->src_reg_a);

                    if (d != a) {
                        changed |= fpu_f32_clear(u->dest_reg_a);
                        changed |= fpu_f32_clear(u->src_reg_a);
                    }
                    break;
                }

                case UOP_FADD & UOP_MASK:
                case UOP_FSUB & UOP_MASK:
                case UOP_FMUL & UOP_MASK:
                    if (fpu_f32_get(u->dest_reg_a) && (!fpu_f32_get(u->src_reg_a) || !fpu_f32_get(u->src_reg_b)))
                        changed |= fpu_f32_clear(u->dest_reg_a);
                    break;

                case UOP_FSQRT & UOP_MASK:
                    if (fpu_f32_get(u->dest_reg_a) && !fpu_f32_get(u->src_reg_a))
                        changed |= fpu_f32_clear(u->dest_reg_a);
                    break;

                case UOP_FCOM_CHKCOP & UOP_MASK:
                    if (u->imm_data) {
                        changed |= fpu_f32_clear(u->src_reg_a);
                        changed |= fpu_f32_clear(u->src_reg_b);
                    }
                    break;

                case UOP_FROUND_S & UOP_MASK:
                case UOP_MEM_LOAD_SINGLE & UOP_MASK:
                case UOP_MEM_STORE_SINGLE & UOP_MASK:
                case UOP_MEM_STORE_DOUBLE & UOP_MASK:
                case UOP_FCOM & UOP_MASK:
                case UOP_FTST & UOP_MASK:
                case UOP_MOV_DOUBLE_INT & UOP_MASK:
                case UOP_MOV_INT_DOUBLE & UOP_MASK:
                case UOP_FRNDINT & UOP_MASK:
                case UOP_FPU_CALL & UOP_MASK:
                    break;

                default:
                    if (u->type & UOP_TYPE_PARAMS_REGS) {
                        changed |= fpu_f32_clear(u->src_reg_a);
                        changed |= fpu_f32_clear(u->src_reg_b);
                        changed |= fpu_f32_clear(u->src_reg_c);
                    }
                    break;
            }
        }
    } while (changed);

    /* Sub-pass 3 (Stamp): record final per-operand f32 flags on every uop. */
    for (int c = 0; c < nr; c++) {
        uop_t *u = &ir->uops[c];

        if ((u->type & UOP_MASK) == UOP_INVALID)
            continue;
        if (!(u->type & UOP_TYPE_PARAMS_REGS))
            continue;

        uint8_t flags = 0;
        if (fpu_f32_get(u->dest_reg_a))
            flags |= UOP_F32_DEST;
        if (fpu_f32_get(u->src_reg_a))
            flags |= UOP_F32_SRCA;
        if (fpu_f32_get(u->src_reg_b))
            flags |= UOP_F32_SRCB;
        if (fpu_f32_get(u->src_reg_c))
            flags |= UOP_F32_SRCC;
        u->f32_flags = flags;
    }
}
#endif

/* Return 1 when UOP_MOV at index `pos` can skip writing `src` back to cpu_state
   before renaming `src` -> `dst`: either `dst` overwrites `src` directly, or a
   subsequent non-faulting uop before any barrier/jump/join overwrites the full
   native width of `src` without reading it (e.g. the three-MOV FXCH swap). */
static int
codegen_mov_src_dead_in_mem(const ir_data_t *ir, int pos, ir_reg_t src, ir_reg_t dst)
{
    const int src_id = IREG_GET_REG(src.reg);

    if (src_id == IREG_GET_REG(dst.reg))
        return 1;
    if (ir->uops[pos].type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP | UOP_TYPE_COLD))
        return 0;
    if ((reg_version[src_id][src.version].flags & REG_FLAGS_REQUIRED)
        || (reg_version[src_id][src.version].uncounted != 0))
        return 0;

    const int limit = ((pos + 17) < ir->wr_pos) ? (pos + 17) : ir->wr_pos;
    for (int k = pos + 1; k < limit; k++) {
        const uop_t   *ku = &ir->uops[k];
        const uint32_t t  = ku->type;

        if (t & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP | UOP_TYPE_JUMP_DEST | UOP_TYPE_COLD))
            return 0;
        if ((t & UOP_MASK) == UOP_INVALID)
            continue;
        if ((t & UOP_TYPE_PARAMS_POINTER) || ((t & UOP_TYPE_PARAMS_IMM) && !(t & UOP_TYPE_PARAMS_REGS)))
            return 0;
        if (t & UOP_TYPE_PARAMS_REGS) {
            if ((!ir_reg_is_invalid(ku->src_reg_a) && (IREG_GET_REG(ku->src_reg_a.reg) == src_id))
                || (!ir_reg_is_invalid(ku->src_reg_b) && (IREG_GET_REG(ku->src_reg_b.reg) == src_id))
                || (!ir_reg_is_invalid(ku->src_reg_c) && (IREG_GET_REG(ku->src_reg_c.reg) == src_id)))
                return 0;
            if (!ir_reg_is_invalid(ku->dest_reg_a)
                && (IREG_GET_REG(ku->dest_reg_a.reg) == src_id)
                && reg_is_native_size(ku->dest_reg_a))
                return 1;
        }
    }
    return 0;
}

void
codegen_ir_compile(ir_data_t *ir, codeblock_t *block)
{
    int jump_target_at_end = -1;
    int c;
    int unroll_end         = 0;
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
    /*The destination of the cold region being compiled, and whether the
      region goes on there*/
    int cold_dest   = -1;
    int cold_rejoin = 0;
    /*A branch over a cold region compiled as an order barrier instead*/
    int cold_plain = 0;
#    ifndef RELEASE_BUILD
    int cold_start     = -1;
    int cold_last_type = 0;
#    endif
#endif
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    int      env_dirty        = (block->flags & CODEBLOCK_NO_IMMEDIATES) ? 1 : 0;
    int      ras_flags_dirty  = 0;
    int      indirect_dirty   = 0;
    int      ibtc_unsafe      = 0;
    int      pc_known         = 0;
    uint32_t pc_val           = 0;
    int      cycles_decreased   = 0;
    int      end_jump_cycles_ok = 1;
#endif

    flags_unroll_nr = 0;
    if (codegen_unroll_count) {
        const codegen_flags_read_t *rd_sites;
        int                         nr_rd = codegen_flags_read_sites(&rd_sites);
        int                         taken_cycles;

        codegen_set_loop_start(ir, codegen_unroll_first_instruction);
        unroll_end = ir->wr_pos;
        taken_cycles = codegen_accumulate_unroll(ir, codegen_get_loop_timing(codegen_unroll_first_instruction), codegen_unroll_start, codegen_unroll_branch);

        for (int unroll_count = 1; unroll_count < codegen_unroll_count; unroll_count++) {
            int offset   = ir->wr_pos - codegen_unroll_start;
            int rd       = 0;
            int pair_reg = -1;

            if (flags_unroll_nr < FLAGS_UNROLL_MAX)
                flags_unroll_off[flags_unroll_nr++] = offset;
            //                        pclog("Unroll from %i to %i, offset %i - iteration %i\n", codegen_unroll_start, ir->wr_pos, offset, unroll_count);
            for (c = codegen_unroll_start; c < unroll_end; c++) {
                //                                pclog(" Duplicate uop %i\n", c);
                while ((rd < nr_rd) && (rd_sites[rd].uop < c))
                    rd++;
                if (pair_reg >= 0) {
                    uop_t test = ir->uops[c];

                    if (test.src_reg_b.reg == test.src_reg_a.reg)
                        test.src_reg_b.reg = pair_reg;
                    test.src_reg_a.reg = pair_reg;
                    duplicate_uop(ir, &test, offset);
                    pair_reg = -1;
                } else if ((rd < nr_rd) && (rd_sites[rd].uop == c))
                    pair_reg = duplicate_flags_read(ir, &ir->uops[c], &rd_sites[rd]);
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
                else if (codegen_uop_uncounted[c]) {
                    const uop_t *uop = &ir->uops[c];

                    if (!ir_reg_is_invalid(uop->src_reg_a))
                        codegen_reg_read_uncounted(uop->src_reg_a.reg);
                    codegen_ir_set_uncounted(ir->wr_pos);
                    duplicate_uop(ir, &ir->uops[c], offset);
                }
#endif
                else
                    duplicate_uop(ir, &ir->uops[c], offset);
                codegen_accumulate_copy(ir, c);
            }
            if (taken_cycles)
                uop_ADD_IMM(ir, IREG_cycles, IREG_cycles, taken_cycles);
        }
    }

    codegen_reg_mark_as_required();
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
    codegen_known_tag_pass(ir);
#endif
    codegen_flags_dead_note_ops(ir);
    codegen_reg_process_dead_list(ir);
#ifdef CODEGEN_BACKEND_HAS_LATE_LIMITS
    codegen_mark_jump_dests(ir);
    codegen_late_limits_pass(ir);
#endif
    codegen_flags_dead_pass(ir, codegen_unroll_count ? codegen_unroll_start : 0, unroll_end);
#if (defined __amd64__ || defined _M_X64) && defined CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
    codegen_mem_peephole_pass(ir);
#endif
#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
    codegen_cold_jcc_promote(ir);
    codegen_cycles_fold_pass(ir);
#    if defined(__amd64__) || defined(_M_X64)
    codegen_cold_flag_sink_pass(ir);
#    endif
#endif
#if (defined __amd64__ || defined _M_X64) && defined CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
    codegen_mem_l0_tlb_pass(ir, block);
#endif
#ifdef CODEGEN_BACKEND_HAS_FPU_F32
    codegen_ir_fpu_f32_pass(ir, block);
#endif
    codegen_reg_scan_byte_access(ir);
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    if (!env_dirty || !ras_flags_dirty || !indirect_dirty || !ibtc_unsafe) {
        for (c = 0; c < ir->wr_pos; c++) {
            const uop_t   *u = &ir->uops[c];
            const uint32_t t = u->type & UOP_MASK;

            if (t == UOP_INVALID)
                continue;
#    ifdef CODEGEN_BACKEND_HAS_COLD_REGION
            if ((u->type & UOP_TYPE_COLD) && (u->jump_dest_uop > c) && (u->jump_dest_uop <= ir->wr_pos)
                && !codegen_cold_rejoins(ir, c)) {
                c = u->jump_dest_uop - 1;
                continue;
            }
#    endif
            if (codegen_direct_scan_uop(u, &env_dirty, &ras_flags_dirty, &indirect_dirty, &ibtc_unsafe))
                break;
        }
    }
#endif
    block_write_data = codeblock_allocator_get_ptr(block->head_mem_block);
    block_pos        = 0;
#if defined(__amd64__) || defined(_M_X64)
    codegen_fastmem_r12_active = 0;
    if (block->flags & CODEBLOCK_NO_IMMEDIATES) {
        codegen_reg_reserve_host_reg(REG_R12);
    } else if (mem_fastmem_active) {
        int fm_ops = 0;

        for (c = 0; c < ir->wr_pos; c++) {
            if (((ir->uops[c].type & UOP_MASK) != UOP_INVALID)
                && (codegen_uop_fastmem_read_ok(block, &ir->uops[c])
                    || codegen_uop_fastmem_write_ok(block, &ir->uops[c]))) {
                if (++fm_ops >= 2)
                    break;
            }
        }
        if (fm_ops >= 2) {
            codegen_reg_reserve_host_reg(REG_R12);
            codegen_fastmem_r12_active = 1;
        }
    }
#endif
#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    codegen_link_pc_known = 0;
    codegen_link_exits    = 1;
    for (c = 0; c < ir->wr_pos; c++)
        codegen_link_exits += ((ir->uops[c].type & UOP_MASK) == (UOP_JMP & UOP_MASK)) && (ir->uops[c].p == codegen_exit_rout);
#endif
    codegen_backend_prologue(block);
#if defined(CODEGEN_BACKEND_HAS_COLD_REGION) && !defined(RELEASE_BUILD)
    memset(cold_mark, 0, ir->wr_pos + 1);
#endif
#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
    int cur_env_dirty   = (block->flags & CODEBLOCK_NO_IMMEDIATES) ? 1 : 0;
    int cur_ibtc_unsafe = 0;
    int cur_dummy_ras   = 0;
    int cur_dummy_ind   = 0;
    nr_cold_defers      = 0;
    cold_defer_ir       = ir;
#endif
    for (c = 0; c < ir->wr_pos; c++) {
        uop_t *uop = &ir->uops[c];
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        int at_cold = 0;
#endif

        //                pclog("uOP %i : %08x\n", c, uop->type);

#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        /*Only the branch over the region gets here, which ran nothing
          else: the allocator is as it was there. A region that goes on
          loads that state first, on its own path. The branch lands after
          those loads and before anything this uop writes back, which the
          path that skips the region has to write too*/
        if (c == cold_dest) {
            codegen_backend_mxcsr_flush(block);
            if (cold_rejoin)
                codegen_reg_cold_rejoin(block);
            else {
#    ifndef RELEASE_BUILD
                if ((cold_last_type & UOP_MASK) != (UOP_JMP & UOP_MASK))
                    fatal("cold region at %i: ends in %08x\n", cold_start, cold_last_type);
#    endif
                codegen_reg_cold_restore();
            }
            for (uop_t *uop_dest = uop; uop_dest->jump_list_next != -1;) {
                uop_dest = &ir->uops[uop_dest->jump_list_next];
                codegen_set_jump_dest(block, uop_dest->p);
            }
            cold_dest = -1;
            at_cold   = 1;
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            pc_known = 0;
#    endif
        }
#endif
        if (uop->type & UOP_TYPE_BARRIER) {
            codegen_backend_mxcsr_flush(block);
            codegen_reg_flush_invalidate(ir, block);
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            pc_known = 0;
#endif
        }
#ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
        /*The jumps left memory current: what the path that falls through
          holds back since then is stored on that path, before the join*/
#    ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        else if ((uop->type & UOP_TYPE_JUMP_DEST) && !at_cold) {
#    else
        else if (uop->type & UOP_TYPE_JUMP_DEST) {
#    endif
            codegen_backend_mxcsr_flush(block);
            codegen_reg_flush(ir, block);
        }
#endif

#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
        if ((uop->type & UOP_TYPE_JUMP_DEST) && !at_cold) {
#else
        if (uop->type & UOP_TYPE_JUMP_DEST) {
#endif
            codegen_backend_mxcsr_flush(block);
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            pc_known = 0;
#endif
            uop_t *uop_dest = uop;

            while (uop_dest->jump_list_next != -1) {
                uop_dest = &ir->uops[uop_dest->jump_list_next];
                codegen_set_jump_dest(block, uop_dest->p);
            }
        }

#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
        if (uop->type & UOP_TYPE_JUMP_DEST)
            codegen_link_pc_known = 0;
#endif

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;
#ifdef CODEGEN_BACKEND_HAS_OOL_COLD
        if (cold_dest == -1)
            codegen_direct_scan_uop(uop, &cur_env_dirty, &cur_dummy_ras, &cur_dummy_ind, &cur_ibtc_unsafe);
#endif
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        if (!ir_reg_is_invalid(uop->dest_reg_a)) {
            if (ir_reg_is(uop->dest_reg_a, IREG_pc)) {
                if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)) {
                    pc_known = 1;
                    pc_val   = (uint32_t) uop->imm_data;
                } else {
                    pc_known = 0;
                }
            } else if (ir_reg_is(uop->dest_reg_a, IREG_cycles)
#    ifdef CODEGEN_BACKEND_HAS_COLD_REGION
                       && (cold_dest == -1)
#    endif
            ) {
                if ((((uop->type & UOP_MASK) == (UOP_ADD_IMM & UOP_MASK)) && ((int32_t) uop->imm_data < 0)) ||
                    (((uop->type & UOP_MASK) == (UOP_SUB_IMM & UOP_MASK)) && ((int32_t) uop->imm_data > 0)))
                    cycles_decreased = 1;
            }
        }
#endif
        if (!codegen_backend_mxcsr_uop_preserves(uop))
            codegen_backend_mxcsr_flush(block);
#if defined(CODEGEN_BACKEND_HAS_COLD_REGION) && !defined(RELEASE_BUILD)
        codegen_cold_check(ir, uop, c, cold_start, cold_dest);
        if (cold_dest != -1) {
            cold_mark[c]   = COLD_IN;
            cold_last_type = uop->type;
        }
#endif

#ifdef CODEGEN_BACKEND_HAS_MOV_IMM
        if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)
            && reg_is_native_size(uop->dest_reg_a)
            && codegen_reg_can_write_imm(block, uop->dest_reg_a)
            && (reg_version[IREG_GET_REG(uop->dest_reg_a.reg)][uop->dest_reg_a.version].refcount <= 0)
#    ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
            && codegen_reg_try_drop_for_imm(uop->dest_reg_a)) {
            /*Special case for UOP_MOV_IMM - if destination not already in host register
              (or is a dead REG_FPU_ST_BYTE) and won't be used again then defer to memory*/
            codegen_reg_defer_imm(block, uop->dest_reg_a, uop->imm_data);
#    else
            && !codegen_reg_is_loaded(uop->dest_reg_a)) {
            /*Special case for UOP_MOV_IMM - if destination not already in host register
              and won't be used again then just store directly to memory*/
            codegen_reg_write_imm(block, uop->dest_reg_a, uop->imm_data);
#    endif
        } else
#endif
#ifdef CODEGEN_BACKEND_HAS_ADD_CYCLES_MEM
            if (((uop->type & UOP_MASK) == (UOP_ADD_IMM & UOP_MASK))
                && ir_reg_is(uop->dest_reg_a, IREG_cycles)
                && ir_reg_is(uop->src_reg_a, IREG_cycles)
                && !codegen_reg_has_slot(IREG_cycles)) {
            /*Add directly to cpu_state._cycles in memory without allocating or spilling a host register.*/
            if (uop->src_reg_a.version)
                reg_version[IREG_GET_REG(IREG_cycles)][uop->src_reg_a.version].refcount--;
            codegen_backend_add_cycles_mem(block, (int32_t) uop->imm_data);
        } else
#endif
            if ((uop->type & UOP_MASK) == (UOP_MOV & UOP_MASK) && reg_version[IREG_GET_REG(uop->src_reg_a.reg)][uop->src_reg_a.version].refcount <= 1 && reg_is_native_size(uop->src_reg_a) && reg_is_native_size(uop->dest_reg_a) && (ireg_is_byte_accessed(IREG_GET_REG(uop->src_reg_a.reg)) || !ireg_is_byte_accessed(IREG_GET_REG(uop->dest_reg_a.reg)))) {
            /*Special case for UOP_MOV - if source register won't be used again then
              just rename it to dest register instead of moving. Not when that could
              leave a register accessed by byte in a host register without byte forms*/
            const int src_dead = codegen_mov_src_dead_in_mem(ir, c, uop->src_reg_a, uop->dest_reg_a);
            codegen_reg_alloc_register(invalid_ir_reg, uop->src_reg_a, invalid_ir_reg, invalid_ir_reg);
            uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
            codegen_reg_rename(block, uop->src_reg_a, uop->dest_reg_a, src_dead);
            if (uop->type & UOP_TYPE_ORDER_BARRIER)
                codegen_reg_flush(ir, block);
        } else {
            if (uop->type & UOP_TYPE_PARAMS_REGS) {
                codegen_reg_alloc_register(uop->dest_reg_a, uop->src_reg_a, uop->src_reg_b, uop->src_reg_c);
                if (uop->src_reg_a.reg != IREG_INVALID) {
                    uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
                }
                if (uop->src_reg_b.reg != IREG_INVALID) {
                    uop->src_reg_b_real = codegen_reg_alloc_read_reg(block, uop->src_reg_b, NULL);
                }
                if (uop->src_reg_c.reg != IREG_INVALID) {
                    uop->src_reg_c_real = codegen_reg_alloc_read_reg(block, uop->src_reg_c, NULL);
                }
            }

            int is_flags_helper = 0;
            if (uop->type & UOP_TYPE_ORDER_BARRIER) {
#if defined(__amd64__) || defined(_M_X64)
                const uint32_t ut = uop->type & UOP_MASK;
                if (ut == (UOP_SHIFT_CL_FLAGS & UOP_MASK)) {
                    is_flags_helper = 1;
                    codegen_reg_flush_flags_helper(ir, block, 0, 1, 0);
                } else if ((ut == (UOP_CALL_FUNC_ORDERED & UOP_MASK)) && codegen_flags_is_helper(uop->p)) {
                    is_flags_helper = 1;
                    codegen_reg_flush_flags_helper(ir, block, 1, codegen_flags_is_rebuild_c(uop->p) ? 2 : 3, 1);
                } else if ((ut == (UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK)) && codegen_flags_is_helper(uop->p)) {
                    is_flags_helper = 1;
                    codegen_reg_flush_flags_helper(ir, block, 1, 0, (uop->p != (void *) jit_ZF_SET));
                } else
#endif
#ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
                if (codegen_uop_is_lazy(uop))
                    codegen_reg_flush_lazy(ir, block);
                else
#endif
                    codegen_reg_flush(ir, block);
            }
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
            if (uop->type & UOP_TYPE_COLD) {
                /*An order barrier instead: for a region at the block's end,
                  whose branch would land past the end's write-back, and for
                  one that goes on when a register is held twice*/
                const int rejoin = codegen_cold_rejoins(ir, c);

                cold_plain = (uop->jump_dest_uop >= ir->wr_pos);
                if (!cold_plain && rejoin) {
                    codegen_cold_drop_written(ir, block, c);
                    cold_plain = !codegen_reg_cold_can_rejoin();
                }
                if (cold_plain) {
                    codegen_reg_flush(ir, block);
                }
#    ifdef CODEGEN_BACKEND_HAS_OOL_COLD
                else if (cold_defer_try(ir, block, c, rejoin
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                                        ,
                                        cur_env_dirty, cur_ibtc_unsafe, cycles_decreased
#        endif
                                        )) {
#        ifndef RELEASE_BUILD
                    uint32_t last_type = 0;

                    for (int k = c + 1; k < uop->jump_dest_uop; k++) {
                        if ((ir->uops[k].type & UOP_MASK) == UOP_INVALID)
                            continue;
                        codegen_cold_check(ir, &ir->uops[k], k, c, uop->jump_dest_uop);
                        cold_mark[k] = COLD_IN;
                        last_type    = ir->uops[k].type;
                    }
                    if (!rejoin && ((last_type & UOP_MASK) != (UOP_JMP & UOP_MASK)))
                        fatal("cold region at %i: ends in %08x\n", c, last_type);
                    cold_mark[uop->jump_dest_uop] = COLD_DEST;
#        endif
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                    if (rejoin)
                        pc_known = 0;
#        endif
                    c = uop->jump_dest_uop - 1;
                    continue;
                }
#    endif
            }
#endif

            if (uop->type & UOP_TYPE_PARAMS_REGS) {
                if (uop->dest_reg_a.reg != IREG_INVALID) {
                    uop->dest_reg_a_real = codegen_reg_alloc_write_reg(block, uop->dest_reg_a);
                }
            }
#ifndef RELEASE_BUILD
            if (!uop_handlers[uop->type & UOP_MASK])
                fatal("!uop_handlers[uop->type & UOP_MASK] %08x\n", uop->type);
#endif
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            if (((uop->type & UOP_MASK) == (UOP_JMP & UOP_MASK)) && (uop->p == codegen_exit_rout)) {
                const int cyc_ok = (cycles_decreased || (uop->imm_data2 < 0));
                const int mode   = (!env_dirty && pc_known && cyc_ok) ? 1
                                 : (!ibtc_unsafe && cyc_ok)           ? 3
                                                                      : 0;
                codegen_direct_exit_set(mode, pc_val);
            }
#endif
            uop_handlers[uop->type & UOP_MASK](block, uop);
#ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
            codegen_lazy_site = NULL;
#endif
            if ((uop->type & UOP_TYPE_ORDER_BARRIER) && !is_flags_helper)
                codegen_reg_drop_cycles();
#ifdef CODEGEN_BACKEND_HAS_COLD_REGION
            /*Nothing is written back: the path that skips the region goes
              on with the registers as they are, and the region starts from
              them too, storing what it needs before its own calls*/
            if ((uop->type & UOP_TYPE_COLD) && cold_plain)
                codegen_reg_drop_cycles();
            else if (uop->type & UOP_TYPE_COLD) {
                codegen_reg_cold_snapshot();
                cold_dest   = uop->jump_dest_uop;
                cold_rejoin = codegen_cold_rejoins(ir, c);
#    ifndef RELEASE_BUILD
                cold_start     = c;
                cold_last_type = 0;
                cold_mark[cold_dest] = COLD_DEST;
#    endif
            }
#endif
        }

#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
        link_pc_track(uop);
#endif

        if (uop->type & UOP_TYPE_JUMP) {
            /* A jump can itself be a destination. Its incoming jumps have
               been patched above. Detach them before linking this jump
               into its own destination's list. */
            uop->jump_list_next = -1;
            if (uop->jump_dest_uop == ir->wr_pos) {
#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
                if (!cycles_decreased)
                    end_jump_cycles_ok = 0;
#endif
                if (jump_target_at_end == -1)
                    jump_target_at_end = c;
                else {
                    uop_t *uop_dest = &ir->uops[jump_target_at_end];

                    while (uop_dest->jump_list_next != -1)
                        uop_dest = &ir->uops[uop_dest->jump_list_next];

                    uop_dest->jump_list_next = c;
                }
            } else {
                uop_t *uop_dest = &ir->uops[uop->jump_dest_uop];

                while (uop_dest->jump_list_next != -1)
                    uop_dest = &ir->uops[uop_dest->jump_list_next];

                uop_dest->jump_list_next = c;
                ir->uops[uop->jump_dest_uop].type |= UOP_TYPE_JUMP_DEST;
            }
        }
    }

    codegen_backend_mxcsr_flush(block);
    codegen_reg_flush_invalidate(ir, block);

    if (jump_target_at_end != -1) {
        uop_t *uop_dest = &ir->uops[jump_target_at_end];

#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
        codegen_link_pc_known = 0;
#endif
        while (1) {
            codegen_set_jump_dest(block, uop_dest->p);
            if (uop_dest->jump_list_next == -1)
                break;
            uop_dest = &ir->uops[uop_dest->jump_list_next];
        }
    }

#ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    {
        const int ras_call_ok = (jump_target_at_end == -1);
        const int ras_ret_ok  = !ras_flags_dirty && (jump_target_at_end == -1) && cycles_decreased;
        const int end_cyc_ok  = cycles_decreased && ((jump_target_at_end == -1) || end_jump_cycles_ok);
        const int direct_ok   = !env_dirty && end_cyc_ok;
        const int ibtc_ok     = !ibtc_unsafe && end_cyc_ok;
        const int mode        = direct_ok
            ? (((jump_target_at_end == -1) && pc_known) ? 1 : (indirect_dirty ? (ibtc_ok ? 3 : 0) : 2))
            : (ibtc_ok ? 3 : 0);
        codegen_direct_exit_set(mode, pc_val);
        codegen_ras_exit_ok(ras_call_ok, ras_ret_ok);
    }
#endif
    codegen_backend_epilogue(block);
    block_write_data = NULL;
#if 0
    if (has_ea)
        fatal("IR compilation complete\n");
#endif
}
