#if defined __amd64__ || defined _M_X64

#    include <stdint.h>
#    include <string.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/mem_fastmem.h>
#    include <86box/plat_unused.h>

#    include "x86.h"
#    include "x86_flags.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    include "x87_sf.h"
#    include "x87.h"
#    include "386_common.h"
#    include "codegen.h"
#    include "codegen_backend.h"
#    include "codegen_backend_x86-64_defs.h"
#    include "codegen_backend_x86-64_ops.h"
#    include "codegen_backend_x86-64_ops_sse.h"
#    include "codegen_ir.h"
#    include "codegen_ops_helpers.h"
#    include "codegen_ops_jit_wrappers.h"

extern int x87_dyn_fdiv(uint32_t imm);
extern int x87_dyn_fdiv_rc(uint32_t imm);
extern int x87_dyn_ftst_nan(uint32_t imm);

#    define STACK_ARG0        (0)
#    define STACK_ARG1        (4)
#    define STACK_ARG2        (8)
#    define STACK_ARG3        (12)

/*AH-BH exist only for the first four registers; the allocator keeps
  registers accessed by byte out of R8-R15 (HOST_REG_FLAG_NO_BYTE).*/
static inline int
host_reg_get(int reg)
{
    if (IREG_GET_SIZE(reg) == IREG_SIZE_BH) {
        if (IREG_GET_REG(reg) & ~3)
            fatal("x86-64 codegen: high byte of host register %i\n", IREG_GET_REG(reg));
        return IREG_GET_REG(reg) | 4;
    }
    return IREG_GET_REG(reg) & 15;
}
#    define HOST_REG_GET(reg) host_reg_get(reg)

#    define REG_IS_B(size)    (size == IREG_SIZE_B || size == IREG_SIZE_BH)
#    define REG_IS_BH(size)   (size == IREG_SIZE_BH)
#    define REG_IS_D(size)    (size == IREG_SIZE_D)

static inline int
REG_IS_L(int size)
{
    return size == IREG_SIZE_L;
}

static inline int
REG_IS_W(int size)
{
    return size == IREG_SIZE_W;
}

static inline int
REG_IS_Q(int size)
{
    return size == IREG_SIZE_Q;
}

static inline int
REG_IS_X(int size)
{
    return size == IREG_SIZE_X;
}

static int
codegen_ADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    /*dest == src_b: moving src_a into dest first would clobber src_b; the
      operation commutes, so take the sources the other way round*/
    if ((dest_reg == src_reg_b) && (dest_reg != src_reg_a)) {
        int t     = src_reg_a;
        src_reg_a = src_reg_b;
        src_reg_b = t;
    }

    if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_LEA_REG_REG(block, dest_reg, src_reg_a, src_reg_b);
        else
            host_x86_ADD32_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg_a);
        host_x86_ADD16_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg_a);
        host_x86_ADD8_REG_REG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_ADD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_LEA_REG_IMM(block, dest_reg, src_reg, uop->imm_data);
        else
            host_x86_ADD32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_ADD16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_ADD8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ADD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_ADD_LSHIFT(codeblock_t *block, uop_t *uop)
{
    if (!uop->imm_data) {
        if (uop->dest_reg_a_real == uop->src_reg_a_real)
            host_x86_ADD32_REG_REG(block, uop->dest_reg_a_real, uop->src_reg_b_real);
        else
            host_x86_LEA_REG_REG(block, uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
    } else if (uop->imm_data < 4)
        host_x86_LEA_REG_REG_SHIFT(block, uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->imm_data);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_ADD_LSHIFT - shift out of range %i\n", uop->imm_data);
#    endif
    return 0;
}

static int
codegen_AND(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    /*dest == src_b: moving src_a into dest first would clobber src_b; the
      operation commutes, so take the sources the other way round*/
    if ((dest_reg == src_reg_b) && (dest_reg != src_reg_a)) {
        int t     = src_reg_a;
        src_reg_a = src_reg_b;
        src_reg_b = t;
    }

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PAND_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
        host_x86_AND32_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg_a);
        host_x86_AND16_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg_a);
        host_x86_AND8_REG_REG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("AND %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_AND_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_AND32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_AND16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_AND8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("AND_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_ANDN(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
#if 0
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
#endif
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PANDN_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ANDN %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

/*An exit that adds add to cycles first (uop->imm_data2), with no entry for it
  (codegen_exit_dest): the add in its own arm, which the path that goes on
  branches over. Every exit is an order barrier at least, so cycles is in
  memory. EXIT_ARM_SIZE keeps the branch over the arm and the arm in one
  code chunk: room for the branch, the longest add and the longest jump.*/
#    define EXIT_ARM_SIZE 32

static void
codegen_exit_add(codeblock_t *block, int add)
{
    host_x86_ADD32_ABS_IMM(block, &cpu_state._cycles, add);
}

static void
codegen_exit_arm(codeblock_t *block, int add, void *route)
{
    codegen_exit_add(block, add);
    host_x86_JMP(block, route);
}

/*A lazy site's exit (codegen_lazy_site): its branches go to a stub after the
  block that makes the site's stores, then leaves as the exit would.
  Identical stubs are emitted once.*/
#    define LAZY_STUB_PATCHES 3
#    define LAZY_STUBS_MAX    (CODEGEN_LAZY_SITES_MAX * 2)
typedef struct lazy_stub_t {
    uint32_t                  *patch[LAZY_STUB_PATCHES];
    int                        nr_patches;
    const codegen_lazy_list_t *list;
    void                      *route;
    int                        add;
    void                      *addr;
} lazy_stub_t;

static lazy_stub_t lazy_stubs[LAZY_STUBS_MAX];
static int         nr_lazy_stubs;

static void
codegen_lazy_exit(int add, uint32_t *patch, void *route)
{
    lazy_stub_t *stub;

    /*At most two exits per lazy uop (fault guard + miss/abort), and no more
      lazy uops with stores than lists*/
    if (nr_lazy_stubs == LAZY_STUBS_MAX)
        fatal("codegen_lazy_exit - out of stubs\n");
    stub             = &lazy_stubs[nr_lazy_stubs++];
    stub->patch[0]   = patch;
    stub->nr_patches = 1;
    stub->list       = codegen_lazy_site;
    stub->route      = route;
    stub->add        = add;
}

/*Another branch, its rel32 at patch, to the exit codegen_lazy_exit just
  recorded*/
static void
codegen_lazy_exit_also(uint32_t *patch)
{
    lazy_stub_t *stub = &lazy_stubs[nr_lazy_stubs - 1];

    if (stub->nr_patches == LAZY_STUB_PATCHES)
        fatal("codegen_lazy_exit_also - too many branches\n");
    stub->patch[stub->nr_patches++] = patch;
}

static int
lazy_stubs_match(const lazy_stub_t *a, const lazy_stub_t *b)
{
    if ((a->route != b->route) || (a->add != b->add) || (a->list->nr != b->list->nr))
        return 0;
    for (int i = 0; i < a->list->nr; i++) {
        const codegen_lazy_store_t *sa = &a->list->stores[i];
        const codegen_lazy_store_t *sb = &b->list->stores[i];

        if ((sa->ireg != sb->ireg) || (sa->host_reg != sb->host_reg) || (sa->is_f32 != sb->is_f32) || (sa->imm != sb->imm))
            return 0;
    }
    return 1;
}

/*Equal stubs (lazy_stubs_match) hash alike*/
#    define LAZY_STUB_HASH_BITS 6
static uint32_t
lazy_stub_hash(const lazy_stub_t *stub)
{
    uint64_t h = ((uintptr_t) stub->route ^ ((uint64_t) (uint32_t) stub->add << 32) ^ (uint64_t) stub->list->nr) * 0x9e3779b97f4a7c15ull;

    for (int i = 0; i < stub->list->nr; i++) {
        const codegen_lazy_store_t *store = &stub->list->stores[i];

        h = (h ^ store->imm ^ ((uint64_t) store->ireg << 32) ^ ((uint64_t) store->host_reg << 40) ^ ((uint64_t) store->is_f32 << 48)) * 0x9e3779b97f4a7c15ull;
    }
    return (uint32_t) (h >> (64 - LAZY_STUB_HASH_BITS));
}

void
codegen_lazy_stubs_emit(codeblock_t *block)
{
    /*The first stub of each set of equal ones, chained by hash: a later
      stub equal to it takes its code*/
    int16_t first[1 << LAZY_STUB_HASH_BITS];
    int16_t next[LAZY_STUBS_MAX];

    for (int h = 0; h < (1 << LAZY_STUB_HASH_BITS); h++)
        first[h] = -1;
    for (int i = 0; i < nr_lazy_stubs; i++) {
        lazy_stub_t   *stub = &lazy_stubs[i];
        const uint32_t h    = lazy_stub_hash(stub);
        int            j;

        for (j = first[h]; j >= 0; j = next[j]) {
            if (lazy_stubs_match(stub, &lazy_stubs[j]))
                break;
        }
        if (j >= 0)
            stub->addr = lazy_stubs[j].addr;
        else {
            void *dest = codegen_exit_dest(stub->route, stub->add);

            next[i]  = first[h];
            first[h] = i;
            codegen_alloc(block, 16);
            stub->addr = &block_write_data[block_pos];
            codegen_reg_lazy_stores(block, stub->list);
            if (dest)
                host_x86_JMP(block, dest);
            else {
                codegen_alloc(block, EXIT_ARM_SIZE);
                codegen_exit_arm(block, stub->add, stub->route);
            }
        }
        for (j = 0; j < stub->nr_patches; j++)
            *stub->patch[j] = (uintptr_t) stub->addr - ((uintptr_t) stub->patch[j] + 4);
    }
    nr_lazy_stubs = 0;
}

/*Out-of-line cold regions (UOP_TYPE_COLD): emit the inverted branch
  (99.999% not-taken) to jump behind the block epilogue, keeping hot x87
  and guard code straight-line and compact.*/
void
codegen_cold_branch_emit(codeblock_t *block, const uop_t *uop, uint32_t **patch1, uint32_t **patch2)
{
    const uint32_t t        = uop->type & UOP_MASK;
    int            src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int            src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    *patch1 = NULL;
    *patch2 = NULL;

    switch (t) {
        case UOP_CMP_IMM_JZ_DEST_COLD & UOP_MASK:
        case UOP_CMP_IMM_JNZ_DEST_COLD & UOP_MASK:
        case UOP_CMP_IMM_JZ_DEST & UOP_MASK:
        case UOP_CMP_IMM_JNZ_DEST & UOP_MASK:
            if (REG_IS_L(src_size)) {
                if (uop->imm_data == 0)
                    host_x86_TEST32_REG(block, src_reg, src_reg);
                else
                    host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
            } else if (REG_IS_W(src_size)) {
                if ((uop->imm_data & 0xffffu) == 0)
                    host_x86_TEST16_REG(block, src_reg, src_reg);
                else
                    host_x86_CMP16_REG_IMM(block, src_reg, uop->imm_data);
            } else if (REG_IS_B(src_size)) {
                if ((uop->imm_data & 0xffu) == 0)
                    host_x86_TEST8_REG(block, src_reg, src_reg);
                else
                    host_x86_CMP8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
            }
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit CMP_IMM %02x\n", uop->src_reg_a_real);
#    endif
            *patch1 = ((t == (UOP_CMP_IMM_JZ_DEST_COLD & UOP_MASK)) || (t == (UOP_CMP_IMM_JZ_DEST & UOP_MASK)))
                ? host_x86_JNZ_long(block)
                : host_x86_JZ_long(block);
            break;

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
        case UOP_CMP_JNZ_DEST & UOP_MASK: {
            int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
            int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

            if (REG_IS_L(src_size) && REG_IS_L(src_size_b)) {
                host_x86_CMP32_REG_REG(block, src_reg, src_reg_b);
            } else if (REG_IS_W(src_size) && REG_IS_W(src_size_b)) {
                host_x86_CMP16_REG_REG(block, src_reg, src_reg_b);
            } else if (REG_IS_B(src_size) && REG_IS_B(src_size_b)) {
                host_x86_CMP8_REG_REG(block, src_reg, src_reg_b);
            }
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit CMP %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
            switch (t) {
                case UOP_CMP_JB_DEST & UOP_MASK:   *patch1 = host_x86_JNB_long(block);  break;
                case UOP_CMP_JNB_DEST & UOP_MASK:  *patch1 = host_x86_JB_long(block);   break;
                case UOP_CMP_JBE_DEST & UOP_MASK:  *patch1 = host_x86_JNBE_long(block); break;
                case UOP_CMP_JNBE_DEST & UOP_MASK: *patch1 = host_x86_JBE_long(block);  break;
                case UOP_CMP_JL_DEST & UOP_MASK:   *patch1 = host_x86_JNL_long(block);  break;
                case UOP_CMP_JNL_DEST & UOP_MASK:  *patch1 = host_x86_JL_long(block);   break;
                case UOP_CMP_JLE_DEST & UOP_MASK:  *patch1 = host_x86_JNLE_long(block); break;
                case UOP_CMP_JNLE_DEST & UOP_MASK: *patch1 = host_x86_JLE_long(block);  break;
                case UOP_CMP_JO_DEST & UOP_MASK:   *patch1 = host_x86_JNO_long(block);  break;
                case UOP_CMP_JNO_DEST & UOP_MASK:  *patch1 = host_x86_JO_long(block);   break;
                case UOP_CMP_JZ_DEST & UOP_MASK:   *patch1 = host_x86_JNZ_long(block);  break;
                default:                           *patch1 = host_x86_JZ_long(block);   break;
            }
            break;
        }

        case UOP_CMP_IMM_JCC_DEST_COLD & UOP_MASK:
            if (REG_IS_L(src_size))
                host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
            else if (REG_IS_W(src_size))
                host_x86_CMP16_REG_IMM(block, src_reg, uop->imm_data & 0xffffu);
            else if (REG_IS_B(src_size))
                host_x86_CMP8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit CMP_IMM_JCC %02x\n", uop->src_reg_a_real);
#    endif
            switch (uop->imm_data2) {
                case UOP_CC_O:   *patch1 = host_x86_JNO_long(block);  break;
                case UOP_CC_NO:  *patch1 = host_x86_JO_long(block);   break;
                case UOP_CC_B:   *patch1 = host_x86_JNB_long(block);  break;
                case UOP_CC_NB:  *patch1 = host_x86_JB_long(block);   break;
                case UOP_CC_Z:   *patch1 = host_x86_JNZ_long(block);  break;
                case UOP_CC_NZ:  *patch1 = host_x86_JZ_long(block);   break;
                case UOP_CC_BE:  *patch1 = host_x86_JNBE_long(block); break;
                case UOP_CC_NBE: *patch1 = host_x86_JBE_long(block);  break;
                case UOP_CC_L:   *patch1 = host_x86_JNL_long(block);  break;
                case UOP_CC_NL:  *patch1 = host_x86_JL_long(block);   break;
                case UOP_CC_LE:  *patch1 = host_x86_JNLE_long(block); break;
                default:         *patch1 = host_x86_JLE_long(block);  break;
            }
            break;

        case UOP_TEST_JS_DEST & UOP_MASK:
        case UOP_TEST_JNS_DEST & UOP_MASK:
            if (REG_IS_L(src_size))
                host_x86_TEST32_REG(block, src_reg, src_reg);
            else if (REG_IS_W(src_size))
                host_x86_TEST16_REG(block, src_reg, src_reg);
            else if (REG_IS_B(src_size))
                host_x86_TEST8_REG(block, src_reg, src_reg);
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit TEST_S %02x\n", uop->src_reg_a_real);
#    endif
            *patch1 = (t == (UOP_TEST_JS_DEST & UOP_MASK))
                ? host_x86_JNS_long(block)
                : host_x86_JS_long(block);
            break;

        case UOP_TEST_JP_DEST & UOP_MASK:
        case UOP_TEST_JNP_DEST & UOP_MASK:
            if (REG_IS_B(src_size))
                host_x86_TEST8_REG(block, src_reg, src_reg);
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit TEST_P %02x\n", uop->src_reg_a_real);
#    endif
            *patch1 = (t == (UOP_TEST_JP_DEST & UOP_MASK))
                ? host_x86_JNP_long(block)
                : host_x86_JP_long(block);
            break;

        case UOP_TEST_IMM_JZ_DEST_COLD & UOP_MASK:
        case UOP_TEST_IMM_JNZ_DEST_COLD & UOP_MASK:
            if (REG_IS_B(src_size))
                host_x86_TEST8_REG_IMM_BYTE(block, src_reg, uop->imm_data & 0xffu);
            else if (REG_IS_L(src_size)) {
                if (uop->imm_data <= 0xffu)
                    host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data);
                else
                    host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data);
            } else if (REG_IS_W(src_size)) {
                if ((uop->imm_data & 0xffffu) <= 0xffu)
                    host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
                else
                    host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data & 0xffffu);
            } else
                fatal("codegen_cold_branch_emit TEST_IMM %02x\n", uop->src_reg_a_real);
            *patch1 = (t == (UOP_TEST_IMM_JZ_DEST_COLD & UOP_MASK))
                ? host_x86_JNZ_long(block)
                : host_x86_JZ_long(block);
            break;

        case UOP_TEST_JZ_DEST_COLD & UOP_MASK:
        case UOP_TEST_JNZ_DEST_COLD & UOP_MASK: {
            int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
            int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

            if (REG_IS_L(src_size) && REG_IS_L(src_size_b))
                host_x86_TEST32_REG(block, src_reg, src_reg_b);
            else if (REG_IS_W(src_size) && REG_IS_W(src_size_b))
                host_x86_TEST16_REG(block, src_reg, src_reg_b);
            else if (REG_IS_B(src_size) && REG_IS_B(src_size_b))
                host_x86_TEST8_REG(block, src_reg, src_reg_b);
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit TEST %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
            *patch1 = (t == (UOP_TEST_JZ_DEST_COLD & UOP_MASK))
                ? host_x86_JNZ_long(block)
                : host_x86_JZ_long(block);
            break;
        }

        case UOP_FCMP_JWITHIN_DEST_COLD & UOP_MASK: {
            int lo_reg  = HOST_REG_GET(uop->src_reg_b_real);
            int hi_reg  = HOST_REG_GET(uop->src_reg_c_real);
            int lo_size = IREG_GET_SIZE(uop->src_reg_b_real);
            int hi_size = IREG_GET_SIZE(uop->src_reg_c_real);

            if (REG_IS_D(src_size) && REG_IS_D(lo_size) && REG_IS_D(hi_size)) {
                host_x86_COMISD_XREG_XREG(block, hi_reg, src_reg);
                *patch1 = host_x86_JBE_long(block);
                host_x86_COMISD_XREG_XREG(block, src_reg, lo_reg);
                *patch2 = host_x86_JBE_long(block);
            }
#    ifdef RECOMPILER_DEBUG
            else
                fatal("codegen_cold_branch_emit FCMP_JWITHIN %02x %02x %02x\n",
                      uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif
            break;
        }

        default:
            fatal("codegen_cold_branch_emit unexpected uop %08x\n", uop->type);
    }
}

void *
codegen_cold_cur_addr(void)
{
    return &block_write_data[block_pos];
}

void
codegen_cold_patch(codeblock_t *block, uint32_t *patch)
{
    codegen_alloc(block, 16);
    *patch = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) patch + 4));
}

void
codegen_cold_emit_jmp(codeblock_t *block, void *target)
{
    host_x86_JMP(block, target);
}

/*A conditional branch to route from branch (host_x86_JNZ_long and the like),
  charging what add adds on the way. Without an entry the branch with the
  opposite condition, inverse, jumps over the arm. Returns where the exit
  starts, for another branch to the same exit, or NULL for a lazy site's
  exit, which takes the other branch with codegen_lazy_exit_also.*/
static void *
codegen_exit_Jcc_add(codeblock_t *block, int add, void *route, uint32_t *(*branch)(codeblock_t *block), uint32_t *(*inverse)(codeblock_t *block))
{
    void     *dest = codegen_exit_dest(route, add);
    uint32_t *jump_p;

    if (codegen_lazy_site && codegen_lazy_site->nr) {
        codegen_lazy_exit(add, branch(block), route);
        return NULL;
    }
    if (dest) {
        jump_p  = branch(block);
        *jump_p = (uintptr_t) dest - ((uintptr_t) jump_p + 4);
        return dest;
    }
    codegen_alloc(block, EXIT_ARM_SIZE);
    jump_p = inverse(block);
    dest   = &block_write_data[block_pos];
    codegen_exit_arm(block, add, route);
    *jump_p = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) jump_p + 4);

    return dest;
}

/*The same, charging what uop->imm_data2 adds*/
static void *
codegen_exit_Jcc(codeblock_t *block, uop_t *uop, void *route, uint32_t *(*branch)(codeblock_t *block), uint32_t *(*inverse)(codeblock_t *block))
{
    return codegen_exit_Jcc_add(block, uop->imm_data2, route, branch, inverse);
}

static void
codegen_emit_ordered_call(codeblock_t *block, void *fn, int ordered)
{
    if (ordered) {
        host_x86_PUSH(block, REG_RAX);
        host_x86_PUSH(block, REG_RDX);
        host_x86_PUSH(block, REG_R10);
        host_x86_PUSH(block, REG_R11);
#    if _WIN64
        host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    }
    host_x86_CALL(block, fn);
    if (ordered) {
#    if _WIN64
        host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#    endif
        host_x86_POP(block, REG_R11);
        host_x86_POP(block, REG_R10);
        host_x86_POP(block, REG_RDX);
        host_x86_POP(block, REG_RAX);
    }
}

/*Inline fast paths for the hottest block-entry lazy-flag C helpers using only
  unallocated scratch registers (ESI/EDI/ECX), falling back to the C helper for
  rare ops (SHL/SHR/SAR/ROL/ROR/ADC/SBC/ADD8/ADD16).*/
_Static_assert(FLAGS_UNKNOWN == 0 && FLAGS_ZN8 == 1 && FLAGS_ZN32 == 3
                   && FLAGS_SUB32 - FLAGS_SUB8 == 2
                   && FLAGS_ROR32 - FLAGS_ROL8 == 5
                   && FLAGS_DEC32 - FLAGS_INC8 == 5,
               "x86_flags enum range assumptions changed");

static void
codegen_emit_zf_set_inline(codeblock_t *block, int dest_reg)
{
    uint8_t  *j_unk;
    uint8_t  *j_rolror;
    uint32_t *j_done;

    codegen_alloc(block, 96);

    host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.flags_op);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    j_unk = host_x86_JZ_short(block);

    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_ROL8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_ROR32 - FLAGS_ROL8);
    j_rolror = host_x86_JBE_short(block);

    /* All remaining 35 ops: ZF = !flags_res */
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
    host_x86_SETcc_REG(block, UOP_CC_Z, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);
    j_done = host_x86_JMP_long(block);

    /* FLAGS_UNKNOWN or FLAGS_ROL8..FLAGS_ROR32: ZF = flags & Z_FLAG */
    *j_unk    = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_unk + 1));
    *j_rolror = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_rolror + 1));
    host_x86_MOVZX_REG_ABS_32_16(block, dest_reg, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, dest_reg, Z_FLAG);

    *j_done = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done + 4));
}

static void
codegen_emit_rebuild_c_inline(codeblock_t *block, int ordered)
{
    uint32_t *j_done_unk;
    uint32_t *j_done_zn;
    uint32_t *j_done_incdec;
    uint32_t *j_done_sub;
    uint32_t *j_done_add;
    uint8_t  *j_not_zn;
    uint8_t  *j_not_sub;
    uint8_t  *j_not_add;

    codegen_alloc(block, 256);

    host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.flags_op);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    j_done_unk = host_x86_JZ_long(block); /* FLAGS_UNKNOWN -> CF already in flags */

    /* FLAGS_ZN8..FLAGS_ZN32 (1..3): clear C_FLAG */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ZN32);
    j_not_zn = host_x86_JNBE_short(block);
    host_x86_MOVZX_REG_ABS_32_16(block, REG_EDI, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, REG_EDI, ~C_FLAG);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_EDI);
    j_done_zn = host_x86_JMP_long(block);
    *j_not_zn = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_zn + 1));

    /* FLAGS_INC8..FLAGS_DEC32: CF already in flags */
    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_INC8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_DEC32 - FLAGS_INC8);
    j_done_incdec = host_x86_JBE_long(block);

    /* FLAGS_SUB8..FLAGS_SUB32: CF = (flags_op1 < flags_op2) */
    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_SUB8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_SUB32 - FLAGS_SUB8);
    j_not_sub = host_x86_JNBE_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op2);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);
    host_x86_MOVZX_REG_ABS_32_16(block, REG_EDI, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, REG_EDI, ~C_FLAG);
    host_x86_OR32_REG_REG(block, REG_EDI, REG_ECX);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_EDI);
    j_done_sub = host_x86_JMP_long(block);
    *j_not_sub = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_sub + 1));

    /* FLAGS_ADD32: CF = (flags_res < flags_op1) */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ADD32);
    j_not_add = host_x86_JNZ_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);
    host_x86_MOVZX_REG_ABS_32_16(block, REG_EDI, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, REG_EDI, ~C_FLAG);
    host_x86_OR32_REG_REG(block, REG_EDI, REG_ECX);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_EDI);
    j_done_add = host_x86_JMP_long(block);
    *j_not_add = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_add + 1));

    codegen_emit_ordered_call(block, (void *) jit_flags_rebuild_c, ordered);

    *j_done_unk    = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_unk + 4));
    *j_done_zn     = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_zn + 4));
    *j_done_incdec = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_incdec + 4));
    *j_done_sub    = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_sub + 4));
    *j_done_add    = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_add + 4));
}

static void
codegen_emit_flags_rebuild_inline(codeblock_t *block, int ordered)
{
    uint32_t *j_done_unk;
    uint32_t *j_done_zn32;
    uint32_t *j_not_zn32;

    codegen_alloc(block, 224);

    host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.flags_op);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    j_done_unk = host_x86_JZ_long(block); /* FLAGS_UNKNOWN -> already materialized */

    /* FLAGS_ZN32: CF=AF=VF=0; ZF/NF/PF directly from host TEST flags_res, flags_res */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ZN32);
    j_not_zn32 = host_x86_JNZ_long(block);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
    host_x86_SETcc_REG(block, UOP_CC_Z, REG_ESI);
    host_x86_SETcc_REG(block, UOP_CC_P, REG_EDI);
    host_x86_SETcc_REG(block, UOP_CC_S, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);
    host_x86_SHL32_IMM(block, REG_ESI, 6);
    host_x86_SHL32_IMM(block, REG_EDI, 2);
    host_x86_SHL32_IMM(block, REG_ECX, 7);
    host_x86_OR32_REG_REG(block, REG_ESI, REG_EDI);
    host_x86_OR32_REG_REG(block, REG_ESI, REG_ECX);
    host_x86_MOVZX_REG_ABS_32_16(block, REG_EDI, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, REG_EDI, ~0x8d5);
    host_x86_OR32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_EDI);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.flags_op, FLAGS_UNKNOWN);
    j_done_zn32 = host_x86_JMP_long(block);

    *j_not_zn32 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_zn32 + 4));
    codegen_emit_ordered_call(block, (void *) jit_flags_rebuild, ordered);

    *j_done_unk  = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_unk + 4));
    *j_done_zn32 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_zn32 + 4));
}

static void
codegen_emit_cf_set_inline(codeblock_t *block, int dest_reg)
{
    uint32_t *j_done_kept;
    uint32_t *j_done_zn;
    uint32_t *j_done_sub;
    uint32_t *j_done_add;
    uint32_t *j_done_adc32;
    uint32_t *j_done_sbc;
    uint32_t *j_is_unk;
    uint8_t  *j_not_incdec;
    uint8_t  *j_not_zn;
    uint8_t  *j_not_sub;
    uint8_t  *j_not_add;
    uint8_t  *j_not_adc32;
    uint8_t  *j_adc32_ne;
    uint8_t  *j_not_sbc;
    uint8_t  *j_sbc_ne;

    codegen_alloc(block, 384);

    host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.flags_op);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    j_is_unk = host_x86_JZ_long(block);

    /* FLAGS_ZN8..FLAGS_ZN32 (1..3): CF = 0 */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ZN32);
    j_not_zn = host_x86_JNBE_short(block);
    host_x86_XOR32_REG_REG(block, dest_reg, dest_reg);
    j_done_zn = host_x86_JMP_long(block);
    *j_not_zn = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_zn + 1));

    /* FLAGS_SUB8..FLAGS_SUB32: CF = (flags_op1 < flags_op2) */
    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_SUB8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_SUB32 - FLAGS_SUB8);
    j_not_sub = host_x86_JNBE_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op2);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);
    j_done_sub = host_x86_JMP_long(block);
    *j_not_sub = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_sub + 1));

    /* FLAGS_ADD32: CF = (flags_res < flags_op1) */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ADD32);
    j_not_add = host_x86_JNZ_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);
    j_done_add = host_x86_JMP_long(block);
    *j_not_add = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_add + 1));

    /* FLAGS_ADC32: CF = (flags_res < flags_op1) || (flags_res == flags_op1 && flags_op2 == 0xffffffff) */
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_ADC32);
    j_not_adc32 = host_x86_JNZ_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    j_adc32_ne = host_x86_JNZ_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_op2);
    host_x86_CMP32_REG_IMM(block, REG_ECX, 0xffffffffu);
    host_x86_SETcc_REG(block, UOP_CC_Z, REG_ECX);
    *j_adc32_ne = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_adc32_ne + 1));
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);
    j_done_adc32 = host_x86_JMP_long(block);
    *j_not_adc32 = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_adc32 + 1));

    /* FLAGS_SBC8..FLAGS_SBC32: CF = (flags_op1 < flags_op2) || (flags_op1 == flags_op2 && flags_res != 0) */
    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_SBC8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_SBC32 - FLAGS_SBC8);
    j_not_sbc = host_x86_JNBE_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_op1);
    host_x86_CMP32_REG_ABS(block, REG_ECX, &cpu_state.flags_op2);
    host_x86_SETcc_REG(block, UOP_CC_B, REG_ECX);
    j_sbc_ne = host_x86_JNZ_short(block);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.flags_res);
    host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
    host_x86_SETcc_REG(block, UOP_CC_NZ, REG_ECX);
    *j_sbc_ne = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_sbc_ne + 1));
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);
    j_done_sbc = host_x86_JMP_long(block);
    *j_not_sbc = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_sbc + 1));

    /* FLAGS_INC8..FLAGS_DEC32 (plus FLAGS_UNKNOWN jump target): CF = flags & C_FLAG */
    host_x86_LEA_REG_IMM(block, REG_ECX, REG_ESI, (uint32_t) (-FLAGS_INC8));
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_DEC32 - FLAGS_INC8);
    j_not_incdec = host_x86_JNBE_short(block);
    *j_is_unk    = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_is_unk + 4));
    host_x86_MOVZX_REG_ABS_32_16(block, dest_reg, &cpu_state.flags);
    host_x86_AND32_REG_IMM(block, dest_reg, C_FLAG);
    j_done_kept   = host_x86_JMP_long(block);
    *j_not_incdec = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_not_incdec + 1));

    /* Cold path: call jit_CF_SET() */
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_CALL(block, (void *) jit_CF_SET);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EAX);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);

    *j_done_kept  = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_kept + 4));
    *j_done_zn    = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_zn + 4));
    *j_done_sub   = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_sub + 4));
    *j_done_add   = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_add + 4));
    *j_done_adc32 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_adc32 + 4));
    *j_done_sbc   = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_done_sbc + 4));
}

static int
codegen_CALL_FUNC(codeblock_t *block, uop_t *uop)
{
    if (codegen_flags_is_rebuild_c(uop->p)) {
        codegen_emit_rebuild_c_inline(block, 0);
        return 0;
    }
    if (uop->p == (void *) jit_flags_rebuild) {
        codegen_emit_flags_rebuild_inline(block, 0);
        return 0;
    }
    host_x86_CALL(block, uop->p);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    if (uop->p != (const void *) fpu_postamble)
        host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#    endif

    return 0;
}

/*An order barrier leaves the cached registers loaded, and EAX and EDX are
  not preserved by the callee, so they are saved around the call. Two pushes
  keep RSP 16-byte aligned; Windows also needs the 32-byte home area below
  them, so the callee does not overwrite the saved values.*/
static int
codegen_CALL_FUNC_ORDERED(codeblock_t *block, uop_t *uop)
{
    if (codegen_flags_is_rebuild_c(uop->p)) {
        codegen_emit_rebuild_c_inline(block, 1);
        return 0;
    }
    if (uop->p == (void *) jit_flags_rebuild) {
        codegen_emit_flags_rebuild_inline(block, 1);
        return 0;
    }
    codegen_emit_ordered_call(block, uop->p, 1);

    return 0;
}

/*As codegen_CALL_FUNC_ORDERED. The result goes through ESI, which is not
  allocated, so that EAX/EDX/R10/R11 can be put back before dest_reg is set; if
  dest_reg is one of them, its old contents were written back before the
  call and are not needed.*/
static int
codegen_CALL_FUNC_RESULT_ORDERED(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);

    if (uop->p == (void *) jit_CF_SET) {
        codegen_emit_cf_set_inline(block, dest_reg);
        return 0;
    }
    if (uop->p == (void *) jit_ZF_SET) {
        codegen_emit_zf_set_inline(block, dest_reg);
        return 0;
    }

    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_CALL(block, uop->p);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EAX);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);

    return 0;
}

static int
codegen_CALL_FUNC_RESULT(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_L(dest_size))
        fatal("CALL_FUNC_RESULT %02x\n", uop->dest_reg_a_real);
#    endif
    host_x86_CALL(block, uop->p);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#    endif
    host_x86_MOV32_REG_REG(block, dest_reg, REG_EAX);

    return 0;
}

static int
codegen_CALL_INSTRUCTION_FUNC(codeblock_t *block, uop_t *uop)
{
    if (uop->p == (const void *) dynarec_fetch_walk) {
        const uint32_t page = uop->imm_data >> 12;
        uint32_t      *slow_flag;
        uint32_t      *hit_done;

        /* Inline mem_fetch_lookup() fast path for 2-page blocks: when
           readlookup_flags[page] has READLOOKUP_FETCH and readlookup2[page] !=
           LOOKUP_INV, dynarec_fetch_walk() returns 0 with zero side effects —
           avoiding both the C call and the chain_stop disarm completely. */
        codegen_alloc(block, 96);
        host_x86_MOVZX_REG_ABS_32_8(block, REG_EAX, &readlookup_flags[page]);
        host_x86_TEST8_REG_IMM(block, REG_EAX, READLOOKUP_FETCH);
        slow_flag = host_x86_JZ_long(block);
        host_x86_MOV64_REG_ABS(block, REG_RAX, &readlookup2[page]);
        host_x86_CMP64_REG_IMM(block, REG_RAX, (uint32_t) -1);
        hit_done = host_x86_JNZ_long(block);

        *slow_flag = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) slow_flag + 4));
#    if _WIN64
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
        host_x86_CALL(block, uop->p);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#    endif
        host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
        codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
        *hit_done = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) hit_done + 4));
        return 0;
    }

#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
    host_x86_CALL(block, uop->p);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    if ((uop->p == (const void *) x87_dyn_fdiv)
        || (uop->p == (const void *) x87_dyn_fdiv_rc)
        || (uop->p == (const void *) x87_dyn_ftst_nan)) {
        host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
        codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
        host_x86_CALL(block, codegen_disarm_if_events_rout);
        return 0;
    }
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#    endif
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);

    return 0;
}

/*The REP routine keeps RBX, RBP and R12-R15 but not the cached EAX and EDX,
  which are saved around it as for an ordered call. Its result goes through
  ESI, which is not allocated, so the saved registers can be put back first.*/
static int
codegen_CALL_REP_STRING(codeblock_t *block, uop_t *uop)
{
    uint32_t *skip_zero = NULL;
    int       is_a32    = 0;

    for (int s = 0; (s < 2) && !is_a32; s++) {
        for (int sh = 0; sh < 3; sh++) {
            if (uop->p == codegen_rep_rout[s][sh][1]) {
                is_a32 = 1;
                break;
            }
        }
    }
    if (is_a32) {
        host_x86_MOV32_REG_ABS(block, REG_ESI, &ECX);
        host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
        skip_zero = host_x86_JZ_long(block);
    }
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
    host_x86_CALL(block, uop->p);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EAX);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
    if (skip_zero)
        *skip_zero = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) skip_zero) - 4;

    return 0;
}

/*Leave the block for an SMI the instruction raised, with pc set after it,
  taken from the immediate for SMI_EXIT_IMM. The branch over the exit is
  the only cost while none is pending.*/
static int
codegen_SMI_EXIT_IMM(codeblock_t *block, uop_t *uop)
{
    void     *dest = codegen_exit_dest(codegen_exit_rout, uop->imm_data2);
    uint32_t *branch_offset;

    host_x86_MOVZX_REG_ABS_32_8(block, REG_ECX, &cpu_state._smi_line);
    host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
    branch_offset = host_x86_JZ_long(block);
    if (uop->type & UOP_TYPE_PARAMS_IMM)
        host_x86_MOV32_ABS_IMM(block, &cpu_state.pc, uop->imm_data);
    /*Charging what the block's end would (uop->imm_data2)*/
    if (dest)
        host_x86_JMP(block, dest);
    else
        codegen_exit_arm(block, uop->imm_data2, codegen_exit_rout);
    *branch_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 4;

    return 0;
}

static int
codegen_CMP_IMM_JZ(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JZ %02x\n", uop->src_reg_a_real);
#    endif
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JZ_long, host_x86_JNZ_long);

    return 0;
}

static int
codegen_CMP_IMM_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        if (uop->imm_data == 0)
            host_x86_TEST32_REG(block, src_reg, src_reg);
        else
            host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_W(src_size)) {
        if ((uop->imm_data & 0xffffu) == 0)
            host_x86_TEST16_REG(block, src_reg, src_reg);
        else
            host_x86_CMP16_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_B(src_size)) {
        if ((uop->imm_data & 0xffu) == 0)
            host_x86_TEST8_REG(block, src_reg, src_reg);
        else
            host_x86_CMP8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JNZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNZ_long(block);

    return 0;
}
static int
codegen_CMP_IMM_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        if (uop->imm_data == 0)
            host_x86_TEST32_REG(block, src_reg, src_reg);
        else
            host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_W(src_size)) {
        if ((uop->imm_data & 0xffffu) == 0)
            host_x86_TEST16_REG(block, src_reg, src_reg);
        else
            host_x86_CMP16_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_B(src_size)) {
        if ((uop->imm_data & 0xffu) == 0)
            host_x86_TEST8_REG(block, src_reg, src_reg);
        else
            host_x86_CMP8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JZ_long(block);

    return 0;
}
static int
codegen_TEST_IMM_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    /*A word register's upper half is not part of its value: the immediate
      tests the low 16 bits only*/
    if (REG_IS_B(src_size))
        host_x86_TEST8_REG_IMM_BYTE(block, src_reg, uop->imm_data & 0xffu);
    else if (REG_IS_L(src_size)) {
        if (uop->imm_data <= 0xffu)
            host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data);
        else
            host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_W(src_size)) {
        if ((uop->imm_data & 0xffffu) <= 0xffu)
            host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
        else
            host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data & 0xffff);
    } else
        fatal("TEST_IMM_JZ_DEST %02x\n", uop->src_reg_a_real);

    uop->p = host_x86_JZ_long(block);

    return 0;
}
static int
codegen_TEST_IMM_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_B(src_size))
        host_x86_TEST8_REG_IMM_BYTE(block, src_reg, uop->imm_data & 0xffu);
    else if (REG_IS_L(src_size)) {
        if (uop->imm_data <= 0xffu)
            host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data);
        else
            host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data);
    } else if (REG_IS_W(src_size)) {
        if ((uop->imm_data & 0xffffu) <= 0xffu)
            host_x86_TEST8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
        else
            host_x86_TEST32_REG_IMM(block, src_reg, uop->imm_data & 0xffff);
    } else
        fatal("TEST_IMM_JNZ_DEST %02x\n", uop->src_reg_a_real);

    uop->p = host_x86_JNZ_long(block);

    return 0;
}
static int
codegen_TEST_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b))
        host_x86_TEST32_REG(block, src_reg_a, src_reg_b);
    else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b))
        host_x86_TEST16_REG(block, src_reg_a, src_reg_b);
    else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b))
        host_x86_TEST8_REG(block, src_reg_a, src_reg_b);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JZ_DEST %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    uop->p = host_x86_JZ_long(block);

    return 0;
}
static int
codegen_TEST_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b))
        host_x86_TEST32_REG(block, src_reg_a, src_reg_b);
    else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b))
        host_x86_TEST16_REG(block, src_reg_a, src_reg_b);
    else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b))
        host_x86_TEST8_REG(block, src_reg_a, src_reg_b);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JNZ_DEST %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    uop->p = host_x86_JNZ_long(block);

    return 0;
}

static int
codegen_CMP_IMM_JCC_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size))
        host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    else if (REG_IS_W(src_size))
        host_x86_CMP16_REG_IMM(block, src_reg, uop->imm_data & 0xffffu);
    else if (REG_IS_B(src_size))
        host_x86_CMP8_REG_IMM(block, src_reg, uop->imm_data & 0xffu);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JCC_DEST %02x\n", uop->src_reg_a_real);
#    endif
    switch (uop->imm_data2) {
        case UOP_CC_O:   uop->p = host_x86_JO_long(block);   break;
        case UOP_CC_NO:  uop->p = host_x86_JNO_long(block);  break;
        case UOP_CC_B:   uop->p = host_x86_JB_long(block);   break;
        case UOP_CC_NB:  uop->p = host_x86_JNB_long(block);  break;
        case UOP_CC_Z:   uop->p = host_x86_JZ_long(block);   break;
        case UOP_CC_NZ:  uop->p = host_x86_JNZ_long(block);  break;
        case UOP_CC_BE:  uop->p = host_x86_JBE_long(block);  break;
        case UOP_CC_NBE: uop->p = host_x86_JNBE_long(block); break;
        case UOP_CC_L:   uop->p = host_x86_JL_long(block);   break;
        case UOP_CC_NL:  uop->p = host_x86_JNL_long(block);  break;
        case UOP_CC_LE:  uop->p = host_x86_JLE_long(block);  break;
        default:         uop->p = host_x86_JNLE_long(block); break;
    }

    return 0;
}

static int
codegen_CMP_JB(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (ir_reg_is_invalid(uop->src_reg_b)) {
        if (REG_IS_L(src_size_a)) {
            host_x86_CMP32_REG_ABS(block, src_reg_a, (uint8_t *) &cpu_state + uop->imm_data);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JB abs %02x\n", uop->src_reg_a_real);
#    endif
    } else {
        int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
        int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

        if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
            host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JB %02x\n", uop->src_reg_a_real);
#    endif
    }
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JB_long, host_x86_JNB_long);

    return 0;
}
static int
codegen_CMP_JNBE(codeblock_t *block, uop_t *uop)
{
    int       src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int       src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int       src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNBE %02x\n", uop->src_reg_a_real);
#    endif
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);

    return 0;
}

static int
codegen_CMP_JNWITHIN(codeblock_t *block, uop_t *uop)
{
    int       src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    uint32_t *jump_p;
    void     *exit_p;

    if (ir_reg_is_invalid(uop->src_reg_b)) {
        uint8_t *seg_base   = (uint8_t *) &cpu_state + (uop->imm_data >> 16);
        uint32_t end_offset = uop->imm_data & 0xffff;

        if (REG_IS_L(src_size)) {
            host_x86_CMP32_REG_ABS(block, src_reg, seg_base + offsetof(x86seg, limit_low));
            jump_p = host_x86_JB_long(block);
            if (end_offset) {
                host_x86_LEA_REG_IMM(block, REG_ECX, src_reg, end_offset);
                host_x86_CMP32_REG_ABS(block, REG_ECX, seg_base + offsetof(x86seg, limit_high));
            } else
                host_x86_CMP32_REG_ABS(block, src_reg, seg_base + offsetof(x86seg, limit_high));
            /*Both branches leave through one exit, the second one's arm when it
              has one*/
            exit_p = codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);
            if (exit_p)
                *jump_p = (uintptr_t) exit_p - ((uintptr_t) jump_p + 4);
            else
                codegen_lazy_exit_also(jump_p);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JNWITHIN abs %02x\n", uop->src_reg_a_real);
#    endif
    } else {
        int lo_reg  = HOST_REG_GET(uop->src_reg_b_real);
        int hi_reg  = HOST_REG_GET(uop->src_reg_c_real);
        int lo_size = IREG_GET_SIZE(uop->src_reg_b_real);
        int hi_size = IREG_GET_SIZE(uop->src_reg_c_real);

        if (REG_IS_L(src_size) && REG_IS_L(lo_size) && REG_IS_L(hi_size)) {
            host_x86_CMP32_REG_REG(block, src_reg, lo_reg);
            jump_p = host_x86_JB_long(block);
            if (uop->imm_data) {
                host_x86_LEA_REG_IMM(block, REG_ECX, src_reg, uop->imm_data);
                host_x86_CMP32_REG_REG(block, REG_ECX, hi_reg);
            } else
                host_x86_CMP32_REG_REG(block, src_reg, hi_reg);
            /*Both branches leave through one exit, the second one's arm when it
              has one*/
            exit_p = codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);
            if (exit_p)
                *jump_p = (uintptr_t) exit_p - ((uintptr_t) jump_p + 4);
            else
                codegen_lazy_exit_also(jump_p);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JNWITHIN %02x %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif
    }

    return 0;
}

/*src_reg + imm carries out of 32 bits exactly when src_reg > ~imm, unsigned,
  which holds for imm 0 as well*/
static int
codegen_CMN_IMM_JC(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_CMP32_REG_IMM(block, src_reg, ~uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMN_IMM_JC %02x\n", uop->src_reg_a_real);
#    endif
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);

    return 0;
}

/*The low limit test, then the carry test of CMN_IMM_JC*/
static int
codegen_CMP_JNWITHIN_TOP(codeblock_t *block, uop_t *uop)
{
    int       src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    uint32_t *jump_p;
    void     *exit_p;

    if (ir_reg_is_invalid(uop->src_reg_b)) {
        if (REG_IS_L(src_size)) {
            host_x86_CMP32_REG_ABS(block, src_reg, &cpu_state.seg_ss.limit_low);
            jump_p = host_x86_JB_long(block);
            host_x86_CMP32_REG_IMM(block, src_reg, ~uop->imm_data);
            /*Both branches leave through one exit, the second one's arm when it
              has one*/
            exit_p = codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);
            if (exit_p)
                *jump_p = (uintptr_t) exit_p - ((uintptr_t) jump_p + 4);
            else
                codegen_lazy_exit_also(jump_p);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JNWITHIN_TOP abs %02x\n", uop->src_reg_a_real);
#    endif
    } else {
        int lo_reg  = HOST_REG_GET(uop->src_reg_b_real);
        int lo_size = IREG_GET_SIZE(uop->src_reg_b_real);

        if (REG_IS_L(src_size) && REG_IS_L(lo_size)) {
            host_x86_CMP32_REG_REG(block, src_reg, lo_reg);
            jump_p = host_x86_JB_long(block);
            host_x86_CMP32_REG_IMM(block, src_reg, ~uop->imm_data);
            /*Both branches leave through one exit, the second one's arm when it
              has one*/
            exit_p = codegen_exit_Jcc(block, uop, uop->p, host_x86_JNBE_long, host_x86_JBE_long);
            if (exit_p)
                *jump_p = (uintptr_t) exit_p - ((uintptr_t) jump_p + 4);
            else
                codegen_lazy_exit_also(jump_p);
        }
#    ifdef RECOMPILER_DEBUG
        else
            fatal("CMP_JNWITHIN_TOP %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    }

    return 0;
}

/*COMISD sets CF, ZF and PF for an unordered pair, so JBE and JNBE take a NaN
  as outside*/
static int
codegen_FCMP_JWITHIN_DEST(codeblock_t *block, uop_t *uop)
{
    int       src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int       lo_reg   = HOST_REG_GET(uop->src_reg_b_real);
    int       hi_reg   = HOST_REG_GET(uop->src_reg_c_real);
    int       src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    int       lo_size  = IREG_GET_SIZE(uop->src_reg_b_real);
    int       hi_size  = IREG_GET_SIZE(uop->src_reg_c_real);
    uint32_t *outside;

    if (REG_IS_D(src_size) && REG_IS_D(lo_size) && REG_IS_D(hi_size)) {
        host_x86_COMISD_XREG_XREG(block, hi_reg, src_reg);
        outside = host_x86_JBE_long(block);
        host_x86_COMISD_XREG_XREG(block, src_reg, lo_reg);
        uop->p   = host_x86_JNBE_long(block);
        *outside = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) outside) - 4;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("FCMP_JWITHIN_DEST %02x %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif

    return 0;
}

/*The exponent window of x87_divide_fast, 553 <= e <= 1493 for both operands,
  a memory operand of the single kind held to the single's normal range
  (e >= 897: a denormal single raises DE, which the software divide does);
  a quotient with a zero fraction, a power of two, goes there as well*/
static int
codegen_FDIV_JSLOW_DEST(codeblock_t *block, uop_t *uop)
{
    int       num_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int       den_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int       q_reg    = HOST_REG_GET(uop->src_reg_c_real);
    int       num_size = IREG_GET_SIZE(uop->src_reg_a_real);
    int       den_size = IREG_GET_SIZE(uop->src_reg_b_real);
    int       q_size   = IREG_GET_SIZE(uop->src_reg_c_real);
    int       kind     = (uop->imm_data >> 11) & 3;
    int       lo_num   = ((uop->imm_data & 0x200) && (kind == 1)) ? 897 : 553;
    int       lo_den   = ((uop->imm_data & 0x400) && (kind == 1)) ? 897 : 553;
    uint32_t *fail_num;
    uint32_t *fail_den;
    uint32_t *fail_q;
    uint32_t *ok;

    if (!(REG_IS_D(num_size) && REG_IS_D(den_size) && REG_IS_D(q_size)))
        fatal("FDIV_JSLOW_DEST %02x %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);

    host_x86_MOVQ_REG_XREG(block, REG_RCX, num_reg);
    host_x86_SHR64_IMM(block, REG_RCX, 52);
    host_x86_AND32_REG_IMM(block, REG_ECX, 0x7ff);
    host_x86_SUB32_REG_IMM(block, REG_ECX, lo_num);
    host_x86_CMP32_REG_IMM(block, REG_ECX, 1493 - lo_num);
    fail_num = host_x86_JNBE_long(block);
    host_x86_MOVQ_REG_XREG(block, REG_RCX, den_reg);
    host_x86_SHR64_IMM(block, REG_RCX, 52);
    host_x86_AND32_REG_IMM(block, REG_ECX, 0x7ff);
    host_x86_SUB32_REG_IMM(block, REG_ECX, lo_den);
    host_x86_CMP32_REG_IMM(block, REG_ECX, 1493 - lo_den);
    fail_den = host_x86_JNBE_long(block);
    host_x86_MOVQ_REG_XREG(block, REG_RCX, q_reg);
    host_x86_MOV64_REG_IMM(block, REG_RSI, 0x000fffffffffffffull);
    host_x86_TEST64_REG(block, REG_RSI, REG_RCX);
    fail_q = host_x86_JZ_long(block);
    ok     = host_x86_JMP_long(block);

    *fail_num = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_num + 4);
    *fail_den = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_den + 4);
    *fail_q   = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_q + 4);
    uop->p    = host_x86_JMP_long(block);
    *ok       = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) ok + 4);

    return 0;
}

/*The status bits of a divide finished from the host quotient
  (x87_divide_fast): r = num - q * den is exact inside the window, PE is
  r != 0 and C1 a rounding up in magnitude, r and num of opposite signs. r is
  Dekker's product, the operations of x87_divide_fast's path without FMA in
  its order, worked in XMM_TEMP and four allocated XMM registers the uop does
  not read: their low halves, all an allocated value occupies, wait in R8-R11
  and are put back before the first branch. At 24 bits the quotient rounds
  once more, to single: a single-precision midpoint with r != 0, or a single
  that is not normal, is the software divide's; when the single differs from
  the quotient the flags are that rounding's, C1 for the larger magnitude. PE
  raised while unmasked is the software divide's too, which raises it as the
  interpreter does.*/
static int
codegen_FDIV_FLAGS_JSLOW_DEST(codeblock_t *block, uop_t *uop)
{
    int       dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int       q_reg     = HOST_REG_GET(uop->src_reg_a_real);
    int       num_reg   = HOST_REG_GET(uop->src_reg_b_real);
    int       den_reg   = HOST_REG_GET(uop->src_reg_c_real);
    int       dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int       q_size    = IREG_GET_SIZE(uop->src_reg_a_real);
    int       num_size  = IREG_GET_SIZE(uop->src_reg_b_real);
    int       den_size  = IREG_GET_SIZE(uop->src_reg_c_real);
    int       pc24      = uop->imm_data & 0x2000;
    int       w[5];
    int       nr_w      = 1;
    uint32_t *fail_mid  = NULL;
    uint32_t *fail_sub  = NULL;
    uint32_t *fail_pe;
    uint32_t *same;
    uint32_t *below;
    uint32_t *ok;

    if (!(REG_IS_L(dest_size) && REG_IS_D(q_size) && REG_IS_D(num_size) && REG_IS_D(den_size)))
        fatal("FDIV_FLAGS_JSLOW_DEST %02x %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);

    if (pc24) {
        uint32_t *fail_exp;
        uint32_t *fail_exact;

        /* 24-bit precision (both round-to-nearest and directed rounding):
           q_reg holds the 53-bit round-to-nearest host quotient num / den.
           When q is normal in single precision (897 <= exp <= 1149, so rounding
           cannot underflow or overflow) and its low 29 fraction bits are neither
           0 (exact 24-bit boundary) nor 0x10000000 (exact 24-bit midpoint, for
           round-to-nearest), the true quotient lies strictly between an adjacent
           24-bit float and midpoint. Thus PE is guaranteed 1, no double-rounding
           error is possible, and C1 follows directly without Dekker splitting. */
        host_x86_MOVZX_REG_ABS_32_16(block, REG_ECX, &cpu_state.npxc);
        host_x86_TEST32_REG_IMM(block, REG_ECX, FPU_SW_Precision);
        fail_pe = host_x86_JZ_long(block);

        host_x86_MOVQ_REG_XREG(block, REG_RSI, q_reg);
        host_x86_MOV64_REG_REG(block, REG_RDI, REG_RSI);
        host_x86_SHR64_IMM(block, REG_RDI, 52);
        host_x86_AND32_REG_IMM(block, REG_EDI, 0x7ff);
        host_x86_SUB32_REG_IMM(block, REG_EDI, 897);
        host_x86_CMP32_REG_IMM(block, REG_EDI, 1149 - 897);
        fail_exp = host_x86_JNBE_long(block);

        if (block->status & CPU_STATUS_FPU_RC_NZ) {
            host_x86_TEST32_REG_IMM(block, REG_ESI, 0x1fffffff);
            fail_exact = host_x86_JZ_long(block);

            host_x86_SHR32_IMM(block, REG_ECX, 10);
            host_x86_AND32_REG_IMM(block, REG_ECX, 3);
            host_x86_SHR64_IMM(block, REG_RSI, 63);
            host_x86_ADD32_REG_REG(block, REG_ECX, REG_ESI);
            host_x86_MOV32_REG_IMM(block, dest_reg, FPU_SW_Precision | FPU_SW_C1);
            host_x86_MOV32_REG_IMM(block, REG_EDI, FPU_SW_Precision);
            host_x86_CMP32_REG_IMM(block, REG_ECX, 2);
            host_x86_CMOVNZ32_REG_REG(block, dest_reg, REG_EDI);
        } else {
            host_x86_AND32_REG_IMM(block, REG_ESI, 0x1fffffff);
            fail_exact = host_x86_JZ_long(block);
            host_x86_CMP32_REG_IMM(block, REG_ESI, 0x10000000);
            fail_mid = host_x86_JZ_long(block);

            /* Bit 28 is 1 iff lo29 > 0x10000000 (rounds up in magnitude -> C1). */
            host_x86_SHR32_IMM(block, REG_ESI, 28);
            host_x86_SHL32_IMM(block, REG_ESI, 9);
            host_x86_OR32_REG_IMM(block, REG_ESI, FPU_SW_Precision);
            host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);
        }
        ok = host_x86_JMP_long(block);

        *fail_pe    = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_pe + 4);
        *fail_exp   = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_exp + 4);
        *fail_exact = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_exact + 4);
        if (fail_mid)
            *fail_mid = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_mid + 4);
        uop->p      = host_x86_JMP_long(block);
        *ok         = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) ok + 4);
        return 0;
    }

    w[0] = REG_XMM_TEMP;
    for (int c = REG_XMM1; (c <= REG_XMM7) && (nr_w < 5); c++) {
        if ((c != q_reg) && (c != num_reg) && (c != den_reg))
            w[nr_w++] = c;
    }
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
    for (int c = 1; c < 5; c++)
        host_x86_MOVQ_REG_XREG(block, REG_R8 + c - 1, w[c]);

    /* split = 2^27 + 1 */
    host_x86_MOV64_REG_IMM(block, REG_RCX, 0x41a0000002000000ull);
    host_x86_MOVQ_XREG_REG(block, w[0], REG_RCX);
    host_x86_MOVQ_XREG_XREG(block, w[1], q_reg);
    host_x86_MULSD_XREG_XREG(block, w[1], w[0]);
    host_x86_MOVQ_XREG_XREG(block, w[2], w[1]);
    host_x86_SUBSD_XREG_XREG(block, w[2], q_reg);
    host_x86_SUBSD_XREG_XREG(block, w[1], w[2]); /* qh */
    host_x86_MOVQ_XREG_XREG(block, w[2], q_reg);
    host_x86_SUBSD_XREG_XREG(block, w[2], w[1]); /* ql */
    host_x86_MOVQ_XREG_XREG(block, w[3], den_reg);
    host_x86_MULSD_XREG_XREG(block, w[3], w[0]);
    host_x86_MOVQ_XREG_XREG(block, w[4], w[3]);
    host_x86_SUBSD_XREG_XREG(block, w[4], den_reg);
    host_x86_SUBSD_XREG_XREG(block, w[3], w[4]); /* bh */
    host_x86_MOVQ_XREG_XREG(block, w[0], den_reg);
    host_x86_SUBSD_XREG_XREG(block, w[0], w[3]); /* bl */
    host_x86_MOVQ_XREG_XREG(block, w[4], q_reg);
    host_x86_MULSD_XREG_XREG(block, w[4], den_reg); /* p */
    host_x86_MOVQ_REG_XREG(block, REG_RSI, w[0]);
    host_x86_MOVQ_XREG_XREG(block, w[0], w[1]);
    host_x86_MULSD_XREG_XREG(block, w[0], w[3]);
    host_x86_SUBSD_XREG_XREG(block, w[0], w[4]); /* qh * bh - p */
    host_x86_MOVQ_REG_XREG(block, REG_RDI, w[4]);
    host_x86_MOVQ_XREG_REG(block, w[4], REG_RSI);
    host_x86_MULSD_XREG_XREG(block, w[1], w[4]);
    host_x86_ADDSD_XREG_XREG(block, w[0], w[1]); /* + qh * bl */
    host_x86_MULSD_XREG_XREG(block, w[3], w[2]);
    host_x86_ADDSD_XREG_XREG(block, w[0], w[3]); /* + ql * bh */
    host_x86_MULSD_XREG_XREG(block, w[2], w[4]);
    host_x86_ADDSD_XREG_XREG(block, w[0], w[2]); /* + ql * bl = e */
    host_x86_MOVQ_XREG_REG(block, w[3], REG_RDI);
    host_x86_MOVQ_XREG_XREG(block, w[1], num_reg);
    host_x86_SUBSD_XREG_XREG(block, w[1], w[3]);
    host_x86_SUBSD_XREG_XREG(block, w[1], w[0]); /* r = (num - p) - e */
    host_x86_MOVQ_REG_XREG(block, REG_RCX, w[1]);
    for (int c = 1; c < 5; c++)
        host_x86_MOVQ_XREG_REG(block, w[c], REG_R8 + c - 1);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);

    host_x86_MOVQ_REG_XREG(block, REG_RSI, num_reg);
    host_x86_SHR64_IMM(block, REG_RSI, 63);
    host_x86_MOV64_REG_REG(block, REG_RDI, REG_RCX);
    host_x86_SHR64_IMM(block, REG_RDI, 63);
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_SHL32_IMM(block, REG_EDI, 9);
    host_x86_OR32_REG_IMM(block, REG_EDI, FPU_SW_Precision);
    if (pc24) {
        /* zero below the single's midpoint bit: fraction bits 28..0 = 1 0...0 */
        host_x86_MOVD_REG_XREG(block, REG_R8, q_reg);
        host_x86_AND32_REG_IMM(block, REG_R8, 0x1fffffff);
        host_x86_XOR32_REG_IMM(block, REG_R8, 0x10000000);
        host_x86_MOV32_REG_IMM(block, REG_R9, 1);
    }
    host_x86_MOV64_REG_IMM(block, REG_RSI, 0x7fffffffffffffffull);
    host_x86_MOV32_REG_IMM(block, dest_reg, 0);
    host_x86_TEST64_REG(block, REG_RSI, REG_RCX);
    host_x86_CMOVNZ32_REG_REG(block, dest_reg, REG_EDI);
    if (pc24) {
        /* with r == 0 the midpoint is no concern: R9 stays 1 */
        host_x86_CMOVNZ32_REG_REG(block, REG_R9, REG_R8);
        host_x86_TEST32_REG(block, REG_R9, REG_R9);
        fail_mid = host_x86_JZ_long(block);
        host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, q_reg);
        host_x86_MOVD_REG_XREG(block, REG_ECX, REG_XMM_TEMP);
        host_x86_SHR32_IMM(block, REG_ECX, 23);
        host_x86_AND32_REG_IMM(block, REG_ECX, 0xff);
        host_x86_SUB32_REG_IMM(block, REG_ECX, 1);
        host_x86_CMP32_REG_IMM(block, REG_ECX, 253);
        fail_sub = host_x86_JNBE_long(block);
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_MOVQ_REG_XREG(block, REG_RSI, q_reg);
        host_x86_SHR64_IMM(block, REG_RSI, 63);
        host_x86_COMISD_XREG_XREG(block, REG_XMM_TEMP, q_reg);
        same = host_x86_JZ_long(block);
        host_x86_MOV32_REG_IMM(block, dest_reg, FPU_SW_Precision);
        below = host_x86_JB_long(block);
        host_x86_XOR32_REG_IMM(block, REG_ESI, 1);
        *below = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) below + 4);
        /* C1: the single above a positive quotient or below a negative one */
        host_x86_SHL32_IMM(block, REG_ESI, 9);
        host_x86_OR32_REG_REG(block, dest_reg, REG_ESI);
        *same = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) same + 4);
    }
    host_x86_MOVZX_REG_ABS_32_16(block, REG_ECX, &cpu_state.npxc);
    host_x86_XOR32_REG_IMM(block, REG_ECX, FPU_SW_Precision);
    host_x86_AND32_REG_REG(block, REG_ECX, dest_reg);
    host_x86_AND32_REG_IMM(block, REG_ECX, FPU_SW_Precision);
    fail_pe = host_x86_JNZ_long(block);
    ok      = host_x86_JMP_long(block);

    if (fail_mid)
        *fail_mid = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_mid + 4);
    if (fail_sub)
        *fail_sub = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_sub + 4);
    *fail_pe = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) fail_pe + 4);
    uop->p   = host_x86_JMP_long(block);
    *ok      = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) ok + 4);

    return 0;
}

static int
codegen_CMP_JNB_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNB_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNB_long(block);

    return 0;
}
static int
codegen_CMP_JNBE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNBE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNBE_long(block);

    return 0;
}
static int
codegen_CMP_JNL_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNL_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNL_long(block);

    return 0;
}
static int
codegen_CMP_JNLE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNLE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNLE_long(block);

    return 0;
}
static int
codegen_CMP_JNO_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNO_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNO_long(block);

    return 0;
}
static int
codegen_CMP_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNZ_long(block);

    return 0;
}
static int
codegen_CMP_JB_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JB_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JB_long(block);

    return 0;
}
static int
codegen_CMP_JBE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JBE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JBE_long(block);

    return 0;
}
static int
codegen_CMP_JL_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JL_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JL_long(block);

    return 0;
}
static int
codegen_CMP_JLE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JLE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JLE_long(block);

    return 0;
}
static int
codegen_CMP_JO_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JO_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JO_long(block);

    return 0;
}
static int
codegen_CMP_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JZ_long(block);

    return 0;
}

static int
codegen_FABS(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if (dest_reg != src_reg_a)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        host_x86_PCMPEQD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        if (uop->f32_flags & UOP_F32_DEST)
            host_x86_PSRLD_XREG_IMM(block, REG_XMM_TEMP, 1);
        else
            host_x86_PSRLQ_XREG_IMM(block, REG_XMM_TEMP, 1);
        host_x86_PAND_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FABS %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FCHS(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if (dest_reg != src_reg_a)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        host_x86_PCMPEQD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        if (uop->f32_flags & UOP_F32_DEST)
            host_x86_PSLLD_XREG_IMM(block, REG_XMM_TEMP, 31);
        else
            host_x86_PSLLQ_XREG_IMM(block, REG_XMM_TEMP, 63);
        host_x86_PXOR_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCHS %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FP_CONTROL_SET(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_W(src_size)) {
        /*new_fp_control = the host MXCSR with the x87 RC in its RC field*/
        host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
        host_x86_AND32_REG_IMM(block, REG_ECX, 0x0c00);
        host_x86_SHL32_IMM(block, REG_ECX, 3);
        host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.old_fp_control);
        host_x86_AND32_REG_IMM(block, REG_ESI, ~0x6000);
        host_x86_OR32_REG_REG(block, REG_ECX, REG_ESI);
        host_x86_MOV32_ABS_REG(block, &cpu_state.new_fp_control, REG_ECX);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
        host_x86_MOV32_REG_REG(block, REG_ESI, REG_ECX);
        host_x86_SHR32_IMM(block, REG_ESI, 1);
        host_x86_OR32_REG_REG(block, REG_ECX, REG_ESI);
        host_x86_AND32_REG_IMM(block, REG_ECX, 0x0500);
        host_x86_MOV32_ABS_REG(block, &codegen_ras_state.npxc_class, REG_ECX);
#    endif
        host_x86_MOV32_ABS_IMM(block, &fpu_ferr, 0);
        host_x86_MOV32_ABS_IMM(block, &fpu_ignne, 0);
        /* FLDCW updates npxc_class directly; link_status is unaffected and
           every NPXC_DEP target guards npxc_class at codegen_direct_entry. */
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FP_CONTROL_SET %02x\n", uop->src_reg_a_real);
#    endif
    return 0;
}
static int codegen_mxcsr_is_new = 0;

void
codegen_backend_mxcsr_reset(void)
{
    codegen_mxcsr_is_new = 0;
}

static inline void
codegen_mxcsr_ld_sse_guarded(codeblock_t *block, uint32_t *ctrl)
{
    uint8_t *skip;

    /* Skip LDMXCSR in 1 cycle in the 99.9% default case (MXCSR RC=RN, FTZ=0)
       where sse_fp_control == old_fp_control, without consuming a cpu_cur_status bit. */
    codegen_alloc(block, 24);
    host_x86_TEST8_ABS_IMM(block, (uint8_t *) &cpu_state.mxcsr + 1, 0xe0);
    skip = host_x86_JZ_short(block);
    host_x86_LDMXCSR(block, ctrl);
    *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (skip + 1));
}

void
codegen_backend_mxcsr_flush(codeblock_t *block)
{
    if (codegen_mxcsr_is_new == 1)
        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
    else if (codegen_mxcsr_is_new == 2)
        codegen_mxcsr_ld_sse_guarded(block, &cpu_state.old_fp_control);
    codegen_mxcsr_is_new = 0;
}

static inline void
codegen_mxcsr_use_new(codeblock_t *block)
{
    if (block->status & CPU_STATUS_FPU_RC_NZ) {
        if (codegen_mxcsr_is_new != 1) {
            host_x86_LDMXCSR(block, &cpu_state.new_fp_control);
            codegen_mxcsr_is_new = 1;
        }
    } else if (codegen_mxcsr_is_new == 2) {
        codegen_mxcsr_ld_sse_guarded(block, &cpu_state.old_fp_control);
        codegen_mxcsr_is_new = 0;
    }
}

static inline void
codegen_mxcsr_use_sse(codeblock_t *block)
{
    if (codegen_mxcsr_is_new == 1) {
        host_x86_LDMXCSR(block, &cpu_state.sse_fp_control);
        codegen_mxcsr_is_new = 2;
    } else if (codegen_mxcsr_is_new == 0) {
        codegen_mxcsr_ld_sse_guarded(block, &cpu_state.sse_fp_control);
        codegen_mxcsr_is_new = 2;
    }
}

int
codegen_backend_mxcsr_uop_preserves(const uop_t *uop)
{
    uint32_t type = uop->type;

    if (type & (UOP_TYPE_BARRIER | UOP_TYPE_JUMP | UOP_TYPE_JUMP_DEST | UOP_TYPE_COLD))
        return 0;
    if ((type & UOP_MASK) == (UOP_MEM_STORE_SINGLE & UOP_MASK)) {
        if (REG_IS_X(IREG_GET_SIZE(uop->src_reg_c.reg)) || (uop->f32_flags & UOP_F32_SRCC))
            return codegen_mxcsr_is_new == 2;
        return codegen_mxcsr_is_new != 2; /* x87 flushes right after conversion */
    }
    if (type & UOP_TYPE_ORDER_BARRIER) {
        if (codegen_mxcsr_is_new == 2) {
            /* Fast-path RAM loads/stores never touch MXCSR; cold slow paths save/restore it. */
            switch (type & UOP_MASK) {
                case UOP_MEM_LOAD_ABS & UOP_MASK:
                case UOP_MEM_LOAD_REG & UOP_MASK:
                case UOP_MEM_LOAD_REG_EA & UOP_MASK:
                case UOP_MEM_LOAD_DOUBLE & UOP_MASK:
                case UOP_MEM_STORE_ABS & UOP_MASK:
                case UOP_MEM_STORE_REG & UOP_MASK:
                    return 1;
                case UOP_MEM_LOAD_SINGLE & UOP_MASK:
                    return REG_IS_X(IREG_GET_SIZE(uop->dest_reg_a.reg)) || ((uop->f32_flags & UOP_F32_DEST) != 0);
                default:
                    return 0;
            }
        }
        return 0;
    }
    switch (type & UOP_MASK) {
        case UOP_SSE_BINOP & UOP_MASK:
        case UOP_SSE_UNOP & UOP_MASK:
        case UOP_SSE_PACK64 & UOP_MASK:
        case UOP_SSE_LANE & UOP_MASK:
            return codegen_mxcsr_is_new == 2;
        case UOP_FADD & UOP_MASK:
        case UOP_FMUL & UOP_MASK:
        case UOP_FSUB & UOP_MASK:
        case UOP_FSQRT & UOP_MASK:
        case UOP_FRNDINT & UOP_MASK:
        case UOP_FROUND_S & UOP_MASK:
        case UOP_MOV & UOP_MASK:
        case UOP_MOV_IMM & UOP_MASK:
        case UOP_MOVZX & UOP_MASK:
        case UOP_MOVSX & UOP_MASK:
        case UOP_ADD & UOP_MASK:
        case UOP_ADD_IMM & UOP_MASK:
        case UOP_SUB & UOP_MASK:
        case UOP_SUB_IMM & UOP_MASK:
        case UOP_AND & UOP_MASK:
        case UOP_AND_IMM & UOP_MASK:
        case UOP_OR & UOP_MASK:
        case UOP_OR_IMM & UOP_MASK:
        case UOP_XOR & UOP_MASK:
        case UOP_XOR_IMM & UOP_MASK:
        case UOP_SHL & UOP_MASK:
        case UOP_SHL_IMM & UOP_MASK:
        case UOP_SHR & UOP_MASK:
        case UOP_SHR_IMM & UOP_MASK:
        case UOP_SAR & UOP_MASK:
        case UOP_SAR_IMM & UOP_MASK:
        case UOP_SHIFT_CL_FLAGS & UOP_MASK:
        case UOP_ADD_DF_STEP & UOP_MASK:
        case UOP_FABS & UOP_MASK:
        case UOP_FCHS & UOP_MASK:
        case UOP_FCOM & UOP_MASK:
        case UOP_FTST & UOP_MASK:
        case UOP_INVALID & UOP_MASK:
            return 1;
        default:
            return 0;
    }
}

static int
codegen_FSQRT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        codegen_mxcsr_use_new(block);
        if (uop->f32_flags & UOP_F32_DEST) {
            host_x86_SQRTSS_XREG_XREG(block, dest_reg, src_reg_a);
        } else {
            if (uop->f32_flags & UOP_F32_SRCA) {
                host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
                src_reg_a = REG_XMM_TEMP;
            }
            host_x86_SQRTSD_XREG_XREG(block, dest_reg, src_reg_a);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FSQRT %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FRNDINT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if (uop->f32_flags & UOP_F32_SRCA) {
            host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            src_reg_a = REG_XMM_TEMP;
        }
        codegen_mxcsr_use_new(block);
        /* imm8 = 0x0c: use MXCSR rounding mode (bit 2), suppress inexact (bit 3). */
        host_x86_ROUNDSD_XREG_XREG(block, dest_reg, src_reg_a, 0x0c);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FRNDINT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
/*Call a pure C math helper double fn(double a [, double b]) -> double.
  UOP_FPU_CALL is an order barrier: codegen_reg_flush() has written back dirty
  registers and invalidated volatile XMM slots while leaving the loaded source
  XMM registers intact (and REG_XMM0 is never allocated).*/
static int
codegen_FPU_CALL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);

    if (uop->f32_flags & UOP_F32_SRCA)
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM0, src_reg_a);
    else
        host_x86_MOVQ_XREG_XREG(block, REG_XMM0, src_reg_a);
    if (uop->src_reg_b.reg != IREG_INVALID) {
        int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);

        if (uop->f32_flags & UOP_F32_SRCB)
            host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM1, src_reg_b);
        else if (src_reg_b != REG_XMM1)
            host_x86_MOVQ_XREG_XREG(block, REG_XMM1, src_reg_b);
    }
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_CALL(block, uop->p);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#    endif
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM0);

    return 0;
}
static int
codegen_FROUND_S(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if ((uop->f32_flags & UOP_F32_DEST) && (uop->f32_flags & UOP_F32_SRCA)) {
            if (dest_reg != src_reg_a)
                host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        } else if (uop->f32_flags & UOP_F32_DEST) {
            codegen_mxcsr_use_new(block);
            host_x86_CVTSD2SS_XREG_XREG(block, dest_reg, src_reg_a);
        } else if (uop->f32_flags & UOP_F32_SRCA) {
            host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, src_reg_a);
        } else {
            codegen_mxcsr_use_new(block);
            host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FROUND_S %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FTST(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_W(dest_size) && REG_IS_D(src_size_a)) {
        host_x86_PXOR_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        if (dest_reg != REG_EAX)
            host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
        host_x86_XOR32_REG_REG(block, REG_EAX, REG_EAX);
        if (uop->f32_flags & UOP_F32_SRCA)
            host_x86_COMISS_XREG_XREG(block, src_reg_a, REG_XMM_TEMP);
        else
            host_x86_COMISD_XREG_XREG(block, src_reg_a, REG_XMM_TEMP);
        host_x86_LAHF(block);
        host_x86_AND16_REG_IMM(block, REG_EAX, FPU_SW_C0 | FPU_SW_C2 | FPU_SW_C3);
        if (dest_reg != REG_EAX) {
            host_x86_MOV16_REG_REG(block, dest_reg, REG_EAX);
            host_x86_MOV32_REG_REG(block, REG_EAX, REG_ECX);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FTST %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static void
codegen_fp_binop_d(codeblock_t *block, const uop_t *uop, int dest_reg, int src_reg_a, int src_reg_b,
                   void (*op_sd)(codeblock_t *, int, int), void (*op_ss)(codeblock_t *, int, int))
{
    const int d_f32 = (uop->f32_flags & UOP_F32_DEST) != 0;
    const int a_f32 = (uop->f32_flags & UOP_F32_SRCA) != 0;
    const int b_f32 = (uop->f32_flags & UOP_F32_SRCB) != 0;

    codegen_mxcsr_use_new(block);
    if (d_f32) {
        if (dest_reg == src_reg_a) {
            op_ss(block, dest_reg, src_reg_b);
        } else if (dest_reg != src_reg_b) {
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
            op_ss(block, dest_reg, src_reg_b);
        } else {
            host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            op_ss(block, REG_XMM_TEMP, src_reg_b);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        }
        return;
    }
    if (!a_f32 && !b_f32) {
        if (dest_reg == src_reg_a) {
            op_sd(block, dest_reg, src_reg_b);
        } else if (dest_reg != src_reg_b) {
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
            op_sd(block, dest_reg, src_reg_b);
        } else {
            host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            op_sd(block, REG_XMM_TEMP, src_reg_b);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        }
    } else if (a_f32 && !b_f32) {
        if (dest_reg != src_reg_b) {
            host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, src_reg_a);
            op_sd(block, dest_reg, src_reg_b);
        } else {
            host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            op_sd(block, REG_XMM_TEMP, src_reg_b);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        }
    } else if (!a_f32 && b_f32) {
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        if (dest_reg != src_reg_a)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        op_sd(block, dest_reg, REG_XMM_TEMP);
    } else {
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, src_reg_a);
        op_sd(block, dest_reg, REG_XMM_TEMP);
    }
}

static int
codegen_FADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        codegen_fp_binop_d(block, uop, dest_reg, src_reg_a, src_reg_b, host_x86_ADDSD_XREG_XREG, host_x86_ADDSS_XREG_XREG);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
/*The sum rounded to nearest, s, is at most one unit from the directed one, so
  both give the same single unless s is a single's midpoint or next to one.
  Those are added by the RC, as is an s of zero (its sign is the RC's) or
  below the single's normal range (its midpoints are elsewhere): LDMXCSR,
  slow and left out for a midpoint that is exact, one sum in ten in Quake.
  The larger operand taken from s leaves no rounding, so s is exact when
  s - a is b and s - b is a.*/
static int
codegen_FADD_RC_S(codeblock_t *block, uop_t *uop)
{
    int       dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int       src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int       dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int       src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int       src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    uint32_t *near_mid;
    uint32_t *tiny;
    uint32_t *inexact;
    uint32_t *exact;
    uint32_t *done;

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_ADDSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        /*fraction bits 28..0 = 0x0fffffff to 0x10000002*/
        host_x86_MOVQ_REG_XREG(block, REG_RCX, REG_XMM_TEMP);
        host_x86_LEA_REG_IMM(block, REG_ESI, REG_ECX, 1);
        host_x86_AND32_REG_IMM(block, REG_ESI, 0x1ffffffc);
        host_x86_CMP32_REG_IMM(block, REG_ESI, 0x10000000);
        near_mid = host_x86_JZ_long(block);
        host_x86_SHR64_IMM(block, REG_RCX, 52);
        host_x86_AND32_REG_IMM(block, REG_ECX, 0x7ff);
        host_x86_CMP32_REG_IMM(block, REG_ECX, 1023 - 126);
        done = host_x86_JNB_long(block);
        tiny = host_x86_JMP_long(block);

        *near_mid = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) near_mid + 4);
        host_x86_SUBSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_COMISD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        inexact = host_x86_JNZ_long(block);
        host_x86_MOVQ_XREG_REG(block, REG_XMM_TEMP, REG_RCX);
        host_x86_SUBSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_COMISD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_MOVQ_XREG_REG(block, REG_XMM_TEMP, REG_RCX);
        exact = host_x86_JZ_long(block);

        *tiny    = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) tiny + 4);
        *inexact = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) inexact + 4);
        host_x86_LDMXCSR(block, &cpu_state.new_fp_control);
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_ADDSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);

        *exact = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) exact + 4);
        *done  = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) done + 4);
        host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FADD_RC_S %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FCOM(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_W(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        const int a_f32 = (uop->f32_flags & UOP_F32_SRCA) != 0;
        const int b_f32 = (uop->f32_flags & UOP_F32_SRCB) != 0;

        if (dest_reg != REG_EAX)
            host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
        host_x86_XOR32_REG_REG(block, REG_EAX, REG_EAX);
        if (a_f32 && b_f32) {
            host_x86_COMISS_XREG_XREG(block, src_reg_a, src_reg_b);
        } else if (a_f32) {
            host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
            host_x86_COMISD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        } else if (b_f32) {
            host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
            host_x86_COMISD_XREG_XREG(block, src_reg_a, REG_XMM_TEMP);
        } else {
            host_x86_COMISD_XREG_XREG(block, src_reg_a, src_reg_b);
        }
        host_x86_LAHF(block);
        host_x86_AND16_REG_IMM(block, REG_EAX, FPU_SW_C0 | FPU_SW_C2 | FPU_SW_C3);
        if (dest_reg != REG_EAX) {
            host_x86_MOV16_REG_REG(block, dest_reg, REG_EAX);
            host_x86_MOV32_REG_REG(block, REG_EAX, REG_ECX);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCOM %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FDIV(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b) && dest_reg == src_reg_a) {
        host_x86_DIVSD_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_DIVSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FDIV %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        codegen_fp_binop_d(block, uop, dest_reg, src_reg_a, src_reg_b, host_x86_MULSD_XREG_XREG, host_x86_MULSS_XREG_XREG);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FSUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        codegen_fp_binop_d(block, uop, dest_reg, src_reg_a, src_reg_b, host_x86_SUBSD_XREG_XREG, host_x86_SUBSS_XREG_XREG);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FSUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

#define FP_NM_SLOW_MAX 16

enum {
    FP_NM_KIND_FPU = 0,
    FP_NM_KIND_MMX = 1,
    FP_NM_KIND_SSE = 2
};

typedef struct {
    uint32_t *branch1;
    uint32_t *branch2;
    uint32_t  oldpc;
    int       add;
    uint8_t   kind;
} fp_nm_slow_t;

static fp_nm_slow_t fp_nm_slow[FP_NM_SLOW_MAX];
static int          nr_fp_nm_slow;

static void
codegen_fp_nm_slow_body(codeblock_t *block, uint32_t oldpc, int add, uint8_t kind)
{
    host_x86_MOV32_ABS_IMM(block, &cpu_state.oldpc, oldpc);
    if (add) {
        host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state._cycles);
        host_x86_ADD32_REG_IMM(block, REG_ECX, add);
        host_x86_MOV32_ABS_REG(block, &cpu_state._cycles, REG_ECX);
    }
    if (kind == FP_NM_KIND_FPU) {
#    if _WIN64
        host_x86_MOV32_REG_IMM(block, REG_ECX, 7);
#    else
        host_x86_MOV32_REG_IMM(block, REG_EDI, 7);
#    endif
        host_x86_CALL(block, x86_int);
    } else if (kind == FP_NM_KIND_MMX) {
        host_x86_CALL(block, codegen_mmx_unavailable);
    } else {
        host_x86_CALL(block, codegen_sse_unavailable);
    }
    host_x86_JMP(block, codegen_exit_rout);
}

static int
codegen_FP_ENTER(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_TEST8_REG_IMM(block, REG_ECX, 0xc);
    if (nr_fp_nm_slow < FP_NM_SLOW_MAX) {
        fp_nm_slow_t *s = &fp_nm_slow[nr_fp_nm_slow++];

        s->branch1 = host_x86_JNZ_long(block);
        s->branch2 = NULL;
        s->oldpc   = uop->imm_data;
        s->add     = uop->imm_data2;
        s->kind    = FP_NM_KIND_FPU;
    } else {
        uint32_t *branch_offset = host_x86_JZ_long(block);

        codegen_fp_nm_slow_body(block, uop->imm_data, uop->imm_data2, FP_NM_KIND_FPU);
        *branch_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 4;
    }

    return 0;
}
static int
codegen_MMX_ENTER(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_TEST8_REG_IMM(block, REG_ECX, 0xc);
    if (nr_fp_nm_slow < FP_NM_SLOW_MAX) {
        fp_nm_slow_t *s = &fp_nm_slow[nr_fp_nm_slow++];

        s->branch1 = host_x86_JNZ_long(block);
        s->branch2 = NULL;
        s->oldpc   = uop->imm_data;
        s->add     = uop->imm_data2;
        s->kind    = FP_NM_KIND_MMX;
    } else {
        uint32_t *branch_offset = host_x86_JZ_long(block);

        codegen_fp_nm_slow_body(block, uop->imm_data, uop->imm_data2, FP_NM_KIND_MMX);
        *branch_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 4;
    }
    host_x86_MOV32_ABS_IMM(block, &cpu_state.tag[0], 0x01010101);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.tag[4], 0x01010101);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.TOP, 0);
    host_x86_MOV8_ABS_IMM(block, &cpu_state.ismmx, 1);

    return 0;
}
static int
codegen_EMMS(codeblock_t *block, uop_t *uop)
{
    uint32_t *branch_offset;
    uint32_t *done_offset;

    /*Fast path: CR0.EM==0 && CR0.TS==0 && !(npxs & FPU_SW_Summary).*/
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_AND32_REG_IMM(block, REG_ECX, 0xc);
    host_x86_MOVZX_REG_ABS_32_16(block, REG_ESI, &cpu_state.npxs);
    host_x86_AND32_REG_IMM(block, REG_ESI, FPU_SW_Summary);
    host_x86_OR32_REG_REG(block, REG_ECX, REG_ESI);
    branch_offset = host_x86_JZ_long(block);

    /*Cold path: CR0.EM/TS fault or pending x87 exception.*/
    host_x86_MOV32_ABS_IMM(block, &cpu_state.oldpc, uop->imm_data);
    host_x86_CALL(block, codegen_femms);
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    done_offset = host_x86_JZ_long(block);
    if (uop->imm_data2) {
        host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state._cycles);
        host_x86_ADD32_REG_IMM(block, REG_ECX, uop->imm_data2);
        host_x86_MOV32_ABS_REG(block, &cpu_state._cycles, REG_ECX);
    }
    host_x86_JMP(block, codegen_exit_rout);

    /*Inline non-softfloat x87_emms().*/
    *branch_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 4;
    host_x86_MOV32_ABS_IMM(block, &fpu_ignne, 0);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.tag[0]);
    host_x86_AND32_REG_IMM(block, REG_ECX, 0x02020202);
    host_x86_MOV32_ABS_REG(block, &cpu_state.tag[0], REG_ECX);
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cpu_state.tag[4]);
    host_x86_AND32_REG_IMM(block, REG_ECX, 0x02020202);
    host_x86_MOV32_ABS_REG(block, &cpu_state.tag[4], REG_ECX);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.TOP, 0);
    host_x86_MOV8_ABS_IMM(block, &cpu_state.ismmx, 0);
    *done_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) done_offset) - 4;

    return 0;
}

static int
codegen_JMP_DEST(codeblock_t *block, uop_t *uop)
{
    uop->p = host_x86_JMP_long(block);

    return 0;
}

static int
codegen_JMP(codeblock_t *block, uop_t *uop)
{
    void *dest;

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    /*An unconditional jump out of the block is an ordinary hand-off (UOP_JMP
      writes registers back), so it can link like the block's end. Fault
      paths reach codegen_exit_rout by conditional branches or direct jumps
      instead.*/
    if (codegen_block_link && (uop->p == codegen_exit_rout)) {
        if (uop->imm_data2)
            codegen_exit_add(block, uop->imm_data2);
        codegen_link_exit(block);
        return 0;
    }
#    endif
    dest = codegen_exit_dest(uop->p, uop->imm_data2);
    if (!dest) {
        codegen_exit_add(block, uop->imm_data2);
        dest = uop->p;
    }
    host_x86_JMP(block, dest);

    return 0;
}

static int
codegen_LOAD_FUNC_ARG0(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_W(src_size)) {
#    if _WIN64
        host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
#    else
        host_x86_MOVZX_REG_32_16(block, REG_EDI, src_reg);
#    endif
    } else if (REG_IS_L(src_size)) {
#    if _WIN64
        host_x86_MOV32_REG_REG(block, REG_ECX, src_reg);
#    else
        host_x86_MOV32_REG_REG(block, REG_EDI, src_reg);
#    endif
    } else
        fatal("codegen_LOAD_FUNC_ARG0 %02x\n", uop->src_reg_a_real);
    return 0;
}
static int
codegen_LOAD_FUNC_ARG1(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
#    ifdef RECOMPILER_DEBUG
    fatal("codegen_LOAD_FUNC_ARG1 %02x\n", uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG2(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
#    ifdef RECOMPILER_DEBUG
    fatal("codegen_LOAD_FUNC_ARG2 %02x\n", uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG3(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
#    ifdef RECOMPILER_DEBUG
    fatal("codegen_LOAD_FUNC_ARG3 %02x\n", uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_LOAD_FUNC_ARG0_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG1_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_EDX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_ESI, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG2_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_R8, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDX, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG3_IMM(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
#    ifdef RECOMPILER_DEBUG
    fatal("codegen_LOAD_FUNC_ARG3_IMM\n");
#    endif
    return 0;
}

static int
codegen_LOAD_SEG(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_W(src_size))
        fatal("LOAD_SEG %02x %p\n", uop->src_reg_a_real, uop->p);
#    endif
    /*seg_load_cache is filled only on the processors far_load_order marks
      as following the Intel Architecture manuals, and only in protected
      mode outside V86, which the routine checks again*/
    if ((far_load_order == FAR_LOAD_ORDER_IA) && ((block->status & (CPU_STATUS_PMODE | CPU_STATUS_V86)) == CPU_STATUS_PMODE) &&
        ((uop->p == &cpu_state.seg_ds) || (uop->p == &cpu_state.seg_es) || (uop->p == &cpu_state.seg_fs) || (uop->p == &cpu_state.seg_gs) ||
         (uop->p == &cpu_state.seg_ss))) {
        int nr = (uop->p == &cpu_state.seg_ds) ? 0 : (uop->p == &cpu_state.seg_es) ? 1 : (uop->p == &cpu_state.seg_fs) ? 2 : (uop->p == &cpu_state.seg_gs) ? 3 : 4;

#    if _WIN64
        host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
#    else
        host_x86_MOVZX_REG_32_16(block, REG_EDI, src_reg);
#    endif
        host_x86_CALL(block, codegen_load_seg_rout[nr]);
        host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
        codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
        return 0;
    }
#    if _WIN64
    host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
    host_x86_MOV64_REG_IMM(block, REG_EDX, (uint64_t) uop->p);
#    else
    host_x86_MOVZX_REG_32_16(block, REG_EDI, src_reg);
    host_x86_MOV64_REG_IMM(block, REG_ESI, (uint64_t) uop->p);
#    endif
    if ((uop->p == &cpu_state.seg_ds) || (uop->p == &cpu_state.seg_es) || (uop->p == &cpu_state.seg_fs) || (uop->p == &cpu_state.seg_gs))
        host_x86_CALL(block, (void *) loadseg_pm_fast);
    else
        host_x86_CALL(block, (void *) loadseg);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#    endif
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);

    return 0;
}

/*Guest memory accesses. The common case - the page is in the running
  processor's lookup table and the access doesn't cross a size boundary - is
  done inline, the same way the load/store routines start. Anything else
  calls the routine, which looks the page up again and takes its slow path.
  In: ESI = address (and for stores ECX or XMM_TEMP = data). Clobbers RCX,
  RSI, RDI and R8.*/
enum {
    MEM_B,
    MEM_W,
    MEM_L,
    MEM_Q,
    MEM_SINGLE,
    MEM_DOUBLE,
    MEM_X,
    MEM_SS
};

static inline int
mem_access_size(int kind)
{
    static const int sizes[] = { 1, 2, 4, 8, 4, 8, 16, 4 };

    return sizes[kind];
}

static inline void
jump_here(uint32_t *jump_p)
{
    *jump_p = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) jump_p + 4);
}

static int
codegen_FCOM_SIGNED_ZERO(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_W(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        uint32_t *not_neg_zero_p;
        uint32_t *not_pos_zero_p;

        if (dest_reg != REG_EAX)
            host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
        host_x86_XOR32_REG_REG(block, REG_EAX, REG_EAX);
        host_x86_COMISD_XREG_XREG(block, src_reg_a, src_reg_b);
        host_x86_LAHF(block);
        host_x86_AND16_REG_IMM(block, REG_EAX, FPU_SW_C0 | FPU_SW_C2 | FPU_SW_C3);
        host_x86_MOVQ_REG_XREG(block, REG_RSI, src_reg_a);
        host_x86_MOV64_REG_IMM(block, REG_RDI, 0x8000000000000000ULL);
        host_x86_CMP64_REG_REG(block, REG_RSI, REG_RDI);
        not_neg_zero_p = host_x86_JNZ_long(block);
        host_x86_MOVQ_REG_XREG(block, REG_RSI, src_reg_b);
        host_x86_TEST64_REG(block, REG_RSI, REG_RSI);
        not_pos_zero_p = host_x86_JNZ_long(block);
        host_x86_MOV32_REG_IMM(block, REG_EAX, FPU_SW_C0);
        jump_here(not_neg_zero_p);
        jump_here(not_pos_zero_p);
        if (dest_reg != REG_EAX) {
            host_x86_MOV16_REG_REG(block, dest_reg, REG_EAX);
            host_x86_MOV32_REG_REG(block, REG_EAX, REG_ECX);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCOM_SIGNED_ZERO %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_FCOM_CHKCOP(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_W(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        uint32_t *not_image_a_p;
        uint32_t *not_image_b_p;

        if (!uop->imm_data && (uop->f32_flags & (UOP_F32_SRCA | UOP_F32_SRCB))) {
            /* An exact binary32 operand has low 29 mantissa bits zero and can
               never match CHKCOP's 53-bit magic double images. */
            return codegen_FCOM(block, uop);
        }
        if (uop->imm_data)
            codegen_FCOM_SIGNED_ZERO(block, uop);
        else
            codegen_FCOM(block, uop);
        /* C3 when a is the first image and b the first plus 2. */
        host_x86_MOVQ_REG_XREG(block, REG_RSI, src_reg_a);
        host_x86_MOV64_REG_IMM(block, REG_RDI, 0x3fec1a6ff866a936ULL);
        host_x86_CMP64_REG_REG(block, REG_RSI, REG_RDI);
        not_image_a_p = host_x86_JNZ_long(block);
        host_x86_MOVQ_REG_XREG(block, REG_RSI, src_reg_b);
        host_x86_ADD64_REG_IMM(block, REG_RDI, 2);
        host_x86_CMP64_REG_REG(block, REG_RSI, REG_RDI);
        not_image_b_p = host_x86_JNZ_long(block);
        host_x86_MOV16_REG_IMM(block, dest_reg, FPU_SW_C3);
        jump_here(not_image_a_p);
        jump_here(not_image_b_p);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCOM_CHKCOP %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

/*The slow path of an inline load or store (misaligned, or no lookup entry):
  the routine call and the abort exit. It is emitted behind the block, after
  its last exit, so the fast paths take fewer code lines; it comes back with
  a jump. Its abort exit is the access's lazy site exit as it would be
  inline: the host registers hold the same values there. A block with more
  accesses than slots keeps the rest inline.*/
#    define MEM_SLOW_MAX 256

typedef struct mem_slow_t {
    uint32_t            *misaligned_p;
    uint32_t            *miss_p;
    void                *ret;
    void                *rout;
    void                *late; /*codegen_mem_late_rout, or NULL*/
    codegen_lazy_list_t *lazy;
    uintptr_t            fm_insn_rip;
    int                  kind;
    int                  dest_reg;
    int                  addr_reg;
    int32_t              addr_disp;
    int                  src_reg;
    uint32_t             store_imm;
    int                  store;
    int                  add;
    uint8_t              late_limits;
    uint8_t              late_is_ss;
    uint8_t              mxcsr_state;
    uint8_t              align16;
    uint8_t              fused_align;
    uint8_t              l0_mode;
    uint8_t              fastmem;
    uint8_t              has_store_imm;
} mem_slow_t;

static mem_slow_t mem_slow[MEM_SLOW_MAX];
static int        nr_mem_slow;

static void
codegen_mem_slow_late_guard(codeblock_t *block, const mem_slow_t *slow, int check_reg)
{
    void *limit_low_ptr;
    void *fault_rout;

    if (!slow->late_limits)
        return;

    if (slow->late_is_ss) {
        limit_low_ptr = &cpu_state.seg_ss.limit_low;
        fault_rout    = codegen_ss_rout;
    } else {
        limit_low_ptr = &cpu_state.seg_ds.limit_low;
        fault_rout    = codegen_gpf_rout;
    }

    if (slow->late_limits & LATE_LIMIT_TOP) {
        uint32_t *jb_p   = NULL;
        void     *exit_p;

        if (slow->late_limits & LATE_LIMIT_LOW) {
            host_x86_CMP32_REG_ABS(block, check_reg, limit_low_ptr);
            jb_p = host_x86_JB_long(block);
        }
        host_x86_CMP32_REG_IMM(block, check_reg, ~(uint32_t) (mem_access_size(slow->kind) - 1));
        exit_p = codegen_exit_Jcc_add(block, slow->add, fault_rout, host_x86_JNBE_long, host_x86_JBE_long);
        if (jb_p) {
            if (exit_p)
                *jb_p = (uint32_t) ((uintptr_t) exit_p - ((uintptr_t) jb_p + 4));
            else
                codegen_lazy_exit_also(jb_p);
        }
        return;
    }

    host_x86_CMP32_REG_ABS(block, check_reg, limit_low_ptr);
    codegen_exit_Jcc_add(block, slow->add, fault_rout, host_x86_JB_long, host_x86_JNB_long);
}

static void
codegen_mem_slow(codeblock_t *block, const mem_slow_t *slow)
{
    if (!slow->store) {
        const int check_reg = (slow->addr_reg >= 0) ? slow->addr_reg : REG_ECX;
        void     *miss_rout = NULL;
        void     *misal_rout = NULL;

        if (slow->fastmem) {
            const int target_reg = (slow->late != NULL) ? REG_ECX : REG_ESI;

            if (slow->mxcsr_state == 2)
                host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
            if (slow->addr_reg < 0) {
                host_x86_MOV32_REG_IMM(block, target_reg, (uint32_t) slow->addr_disp);
            } else if (slow->addr_disp != 0) {
                host_x86_LEA_REG_IMM(block, target_reg, slow->addr_reg, (uint32_t) slow->addr_disp);
            } else if (slow->addr_reg != target_reg) {
                host_x86_MOV32_REG_REG(block, target_reg, slow->addr_reg);
            }
            host_x86_CALL(block, (slow->late != NULL) ? slow->late : slow->rout);
        } else if (slow->late) {
            if (slow->misaligned_p)
                jump_here(slow->misaligned_p);
            jump_here(slow->miss_p);
            if (slow->mxcsr_state == 2)
                host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
            if (slow->l0_mode == MEM_L0_RANGE_CONSUME) {
                if (slow->addr_disp)
                    host_x86_LEA_REG_IMM(block, REG_ECX, slow->addr_reg, (uint32_t) slow->addr_disp);
                else
                    host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
            } else if (slow->addr_reg >= 0) {
                host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
            }
            host_x86_CALL(block, slow->late);
        } else {
            if (slow->rout == codegen_mem_load_byte) {
                miss_rout = codegen_mem_load_byte_miss;
            } else if (slow->rout == codegen_mem_load_word) {
                miss_rout  = codegen_mem_load_word_miss;
                misal_rout = codegen_mem_load_word_misaligned;
            } else if (slow->rout == codegen_mem_load_long) {
                miss_rout  = codegen_mem_load_long_miss;
                misal_rout = codegen_mem_load_long_misaligned;
            } else if (slow->rout == codegen_mem_load_quad) {
                miss_rout  = codegen_mem_load_quad_miss;
                misal_rout = codegen_mem_load_quad_misaligned;
            } else if (slow->rout == codegen_mem_load_single) {
                miss_rout  = codegen_mem_load_single_miss;
                misal_rout = codegen_mem_load_single_misaligned;
            } else if (slow->rout == codegen_mem_load_double) {
                miss_rout  = codegen_mem_load_double_miss;
                misal_rout = codegen_mem_load_double_misaligned;
            }

            if ((slow->l0_mode == MEM_L0_CONSUME) || (slow->l0_mode == MEM_L0_RANGE_CONSUME)) {
                int eff_reg = check_reg;

                jump_here(slow->miss_p);
                if (slow->mxcsr_state == 2)
                    host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                if (slow->l0_mode == MEM_L0_RANGE_CONSUME) {
                    if (slow->addr_disp)
                        host_x86_LEA_REG_IMM(block, REG_ECX, slow->addr_reg, (uint32_t) slow->addr_disp);
                    else
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    eff_reg = REG_ECX;
                }
                host_x86_MOV32_REG_REG(block, REG_ESI, eff_reg);
                host_x86_CALL(block, slow->rout);
            } else if (miss_rout != NULL) {
                if (slow->fused_align && (misal_rout != NULL)) {
                    uint32_t *is_misal;
                    uint32_t *done_call;

                    jump_here(slow->miss_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    host_x86_TEST8_REG_IMM(block, check_reg, mem_access_size(slow->kind) - 1);
                    is_misal = host_x86_JNZ_long(block);
                    if (slow->addr_reg >= 0)
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    host_x86_CALL(block, miss_rout);
                    done_call = host_x86_JMP_long(block);
                    jump_here(is_misal);
                    if (slow->addr_reg >= 0)
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    host_x86_CALL(block, misal_rout);
                    jump_here(done_call);
                } else if (slow->misaligned_p && (misal_rout != NULL)) {
                    uint32_t *done_call;

                    jump_here(slow->misaligned_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    if (slow->addr_reg >= 0)
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    host_x86_CALL(block, misal_rout);
                    done_call = host_x86_JMP_long(block);
                    jump_here(slow->miss_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    if (slow->addr_reg >= 0)
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    host_x86_CALL(block, miss_rout);
                    jump_here(done_call);
                } else {
                    if (slow->misaligned_p)
                        jump_here(slow->misaligned_p);
                    jump_here(slow->miss_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    if (slow->addr_reg >= 0)
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->addr_reg);
                    host_x86_CALL(block, miss_rout);
                }
            } else {
                if (slow->align16 && slow->fused_align) {
                    uint32_t *aligned_miss;

                    jump_here(slow->miss_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    host_x86_TEST8_REG_IMM(block, check_reg, 0x0f);
                    aligned_miss = host_x86_JZ_long(block);
                    if (codegen_lazy_site && codegen_lazy_site->nr) {
                        codegen_lazy_exit(slow->add, host_x86_JMP_long(block), codegen_gpf_rout);
                    } else {
                        void *dest = codegen_exit_dest(codegen_gpf_rout, slow->add);
                        if (dest)
                            host_x86_JMP(block, dest);
                        else {
                            codegen_alloc(block, EXIT_ARM_SIZE);
                            codegen_exit_arm(block, slow->add, codegen_gpf_rout);
                        }
                    }
                    jump_here(aligned_miss);
                } else {
                    if (slow->align16 && slow->misaligned_p) {
                        jump_here(slow->misaligned_p);
                        if (slow->mxcsr_state == 2)
                            host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                        if (codegen_lazy_site && codegen_lazy_site->nr) {
                            codegen_lazy_exit(slow->add, host_x86_JMP_long(block), codegen_gpf_rout);
                        } else {
                            void *dest = codegen_exit_dest(codegen_gpf_rout, slow->add);
                            if (dest)
                                host_x86_JMP(block, dest);
                            else {
                                codegen_alloc(block, EXIT_ARM_SIZE);
                                codegen_exit_arm(block, slow->add, codegen_gpf_rout);
                            }
                        }
                    } else if (slow->misaligned_p)
                        jump_here(slow->misaligned_p);
                    jump_here(slow->miss_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                }
                host_x86_MOV32_REG_REG(block, REG_ESI, (slow->addr_reg >= 0) ? slow->addr_reg : REG_ECX);
                host_x86_CALL(block, slow->rout);
            }
        }
    } else {
        if (slow->fastmem) {
            if (slow->mxcsr_state == 2)
                host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
            if (slow->addr_reg < 0) {
                host_x86_MOV32_REG_IMM(block, REG_EDI, (uint32_t) slow->addr_disp);
            } else if (slow->addr_disp != 0) {
                host_x86_LEA_REG_IMM(block, REG_EDI, slow->addr_reg, (uint32_t) slow->addr_disp);
            } else if (slow->addr_reg != REG_EDI) {
                host_x86_MOV32_REG_REG(block, REG_EDI, slow->addr_reg);
            }
            if (slow->late_limits)
                codegen_mem_slow_late_guard(block, slow, REG_EDI);
            if (slow->has_store_imm) {
                if (slow->kind == MEM_B)
                    host_x86_MOV8_REG_IMM(block, REG_ECX, (uint16_t) slow->store_imm);
                else if (slow->kind == MEM_W)
                    host_x86_MOV32_REG_IMM(block, REG_ECX, slow->store_imm & 0xffffu);
                else
                    host_x86_MOV32_REG_IMM(block, REG_ECX, slow->store_imm);
            } else if (slow->src_reg >= 0) {
                switch (slow->kind) {
                    case MEM_B:
                        host_x86_MOV8_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_W:
                        host_x86_MOV16_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_L:
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_SS:
                        host_x86_MOVD_REG_XREG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_X:
                        host_x86_MOVAPS_XREG_XREG(block, REG_XMM_TEMP, slow->src_reg);
                        break;
                    default:
                        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, slow->src_reg);
                        break;
                }
            }
            host_x86_MOV32_REG_REG(block, REG_ESI, REG_EDI);
            host_x86_CALL(block, slow->rout);
        } else {
            const int check_reg = (slow->addr_reg >= 0) ? slow->addr_reg : REG_EDI;

            if (slow->align16 && slow->fused_align) {
                uint32_t *aligned_miss;

                jump_here(slow->miss_p);
                if (slow->mxcsr_state == 2)
                    host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                host_x86_TEST8_REG_IMM(block, check_reg, 0x0f);
                aligned_miss = host_x86_JZ_long(block);
                if (codegen_lazy_site && codegen_lazy_site->nr) {
                    codegen_lazy_exit(slow->add, host_x86_JMP_long(block), codegen_gpf_rout);
                } else {
                    void *dest = codegen_exit_dest(codegen_gpf_rout, slow->add);
                    if (dest)
                        host_x86_JMP(block, dest);
                    else {
                        codegen_alloc(block, EXIT_ARM_SIZE);
                        codegen_exit_arm(block, slow->add, codegen_gpf_rout);
                    }
                }
                jump_here(aligned_miss);
            } else {
                if (slow->align16 && slow->misaligned_p) {
                    jump_here(slow->misaligned_p);
                    if (slow->mxcsr_state == 2)
                        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
                    if (codegen_lazy_site && codegen_lazy_site->nr) {
                        codegen_lazy_exit(slow->add, host_x86_JMP_long(block), codegen_gpf_rout);
                    } else {
                        void *dest = codegen_exit_dest(codegen_gpf_rout, slow->add);
                        if (dest)
                            host_x86_JMP(block, dest);
                        else {
                            codegen_alloc(block, EXIT_ARM_SIZE);
                            codegen_exit_arm(block, slow->add, codegen_gpf_rout);
                        }
                    }
                } else if (slow->misaligned_p)
                    jump_here(slow->misaligned_p);
                jump_here(slow->miss_p);
                if (slow->mxcsr_state == 2)
                    host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
            }
            int eff_reg = check_reg;
            if (slow->l0_mode == MEM_L0_RANGE_CONSUME) {
                if (slow->addr_disp)
                    host_x86_LEA_REG_IMM(block, REG_EDI, slow->addr_reg, (uint32_t) slow->addr_disp);
                else
                    host_x86_MOV32_REG_REG(block, REG_EDI, slow->addr_reg);
                eff_reg = REG_EDI;
            }
            if (slow->src_reg >= 0) {
                switch (slow->kind) {
                    case MEM_B:
                        host_x86_MOV8_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_W:
                        host_x86_MOV16_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_L:
                        host_x86_MOV32_REG_REG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_SS:
                        host_x86_MOVD_REG_XREG(block, REG_ECX, slow->src_reg);
                        break;
                    case MEM_X:
                        host_x86_MOVAPS_XREG_XREG(block, REG_XMM_TEMP, slow->src_reg);
                        break;
                    default:
                        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, slow->src_reg);
                        break;
                }
            }
            /*A byte, word or long store goes straight to its routine's entry behind
              the writelookup2 test, which the block has just done (except L0-TLB
              consume misses, which haven't probed writelookup2 yet).*/
            const int probed_tlb = (slow->l0_mode != MEM_L0_CONSUME) && (slow->l0_mode != MEM_L0_RANGE_CONSUME);
            if (slow->late && probed_tlb) {
                if (eff_reg != REG_EDI)
                    host_x86_MOV32_REG_REG(block, REG_EDI, eff_reg);
                host_x86_CALL(block, slow->late);
            } else {
                if (slow->late_limits)
                    codegen_mem_slow_late_guard(block, slow, eff_reg);
                if (probed_tlb && (slow->rout == codegen_mem_store_byte) && codegen_mem_store_byte_tracked) {
                    if (eff_reg != REG_EDI)
                        host_x86_MOV32_REG_REG(block, REG_EDI, eff_reg);
                    host_x86_CALL(block, codegen_mem_store_byte_tracked);
                } else if (probed_tlb && (slow->rout == codegen_mem_store_word) && codegen_mem_store_word_tracked) {
                    if (eff_reg != REG_EDI)
                        host_x86_MOV32_REG_REG(block, REG_EDI, eff_reg);
                    host_x86_CALL(block, codegen_mem_store_word_tracked);
                } else if (probed_tlb && (slow->rout == codegen_mem_store_long) && codegen_mem_store_long_tracked) {
                    if (eff_reg != REG_EDI)
                        host_x86_MOV32_REG_REG(block, REG_EDI, eff_reg);
                    host_x86_CALL(block, codegen_mem_store_long_tracked);
                } else {
                    host_x86_MOV32_REG_REG(block, REG_ESI, eff_reg);
                    host_x86_CALL(block, slow->rout);
                }
            }
        }
    }
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    codegen_exit_Jcc_add(block, slow->add, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
    if (!slow->store) {
        switch (slow->kind) {
            case MEM_B:
                host_x86_MOV8_REG_REG(block, slow->dest_reg, REG_ECX);
                break;
            case MEM_W:
                host_x86_MOV16_REG_REG(block, slow->dest_reg, REG_ECX);
                break;
            case MEM_L:
                host_x86_MOV32_REG_REG(block, slow->dest_reg, REG_ECX);
                break;
            case MEM_SS:
                host_x86_MOVD_XREG_REG(block, slow->dest_reg, REG_ECX);
                break;
            case MEM_X:
                host_x86_MOVAPS_XREG_XREG(block, slow->dest_reg, REG_XMM_TEMP);
                break;
            default:
                host_x86_MOVQ_XREG_XREG(block, slow->dest_reg, REG_XMM_TEMP);
                break;
        }
    }
    if (slow->mxcsr_state == 2)
        codegen_mxcsr_ld_sse_guarded(block, &cpu_state.sse_fp_control);
    if (slow->l0_mode != MEM_L0_NONE) {
        if ((slow->l0_mode == MEM_L0_PRODUCE) || (slow->l0_mode == MEM_L0_CONSUME) || (slow->l0_mode == MEM_L0_CLOBBER_SLOW))
            host_x86_MOV32_REG_IMM(block, REG_R8, 0xffffffffu);
        if ((slow->l0_mode == MEM_L0_RANGE_PRODUCE) || (slow->l0_mode == MEM_L0_RANGE_CONSUME) || (slow->l0_mode == MEM_L0_CLOBBER_SLOW))
            host_x86_XOR32_REG_REG(block, REG_R9, REG_R9);
    }
}

/*The fast path ends here: the slow path goes behind the block, or inline
  with a jump over it*/
static void
codegen_mem_slow_add(codeblock_t *block, uop_t *uop, uint32_t *misaligned_p, uint32_t *miss_p, int kind, int dest_reg, int addr_reg, int32_t addr_disp, int src_reg, int store, int fused_align, int l0_mode, void *rout)
{
    mem_slow_t  inline_slow;
    mem_slow_t *slow = (nr_mem_slow < MEM_SLOW_MAX) ? &mem_slow[nr_mem_slow++] : &inline_slow;
    uint32_t   *done_p;

    slow->misaligned_p = misaligned_p;
    slow->miss_p       = miss_p;
    slow->rout         = rout;
    slow->late         = codegen_mem_late_rout(rout, uop);
    slow->lazy         = codegen_lazy_site;
    slow->kind         = kind;
    slow->dest_reg     = dest_reg;
    slow->addr_reg     = addr_reg;
    slow->addr_disp    = addr_disp;
    slow->src_reg      = src_reg;
    slow->store        = store;
    slow->mxcsr_state  = (uint8_t) codegen_mxcsr_is_new;
    slow->add          = uop->imm_data2;
    slow->late_limits  = (uint8_t) uop->late_limits;
    slow->late_is_ss   = (uint8_t) ((uop->src_reg_a.reg == IREG_SS_base) || (ir_reg_is_invalid(uop->src_reg_a) && (uop->mem_seg == 2)));
    slow->align16      = uop->mem_align16;
    slow->fused_align  = (uint8_t) fused_align;
    slow->l0_mode       = (uint8_t) l0_mode;
    slow->fastmem       = 0;
    slow->has_store_imm = 0;
    slow->store_imm     = 0;
    slow->fm_insn_rip   = 0;
    if (slow != &inline_slow) {
        slow->ret = &block_write_data[block_pos];
        return;
    }
    done_p = host_x86_JMP_long(block);
    codegen_mem_slow(block, slow);
    jump_here(done_p);
}

void
codegen_mem_slow_reset(void)
{
    nr_mem_slow   = 0;
    nr_fp_nm_slow = 0;
}

/*After the block's last exit, and before the lazy stubs, which the abort
  exits add to*/
void
codegen_mem_slow_emit(codeblock_t *block)
{
    for (int c = 0; c < nr_mem_slow; c++) {
        codegen_lazy_site = mem_slow[c].lazy;
        if (mem_slow[c].fastmem) {
            codegen_alloc(block, 16);
            const uintptr_t stub_rip = (uintptr_t) &block_write_data[block_pos];

            codegen_mem_slow(block, &mem_slow[c]);
            host_x86_JMP(block, mem_slow[c].ret);
            if (!mem_fastmem_register_site(mem_slow[c].fm_insn_rip, stub_rip, mem_slow[c].store)) {
                const intptr_t rel = (intptr_t) stub_rip - (intptr_t) (mem_slow[c].fm_insn_rip + 5u);

                if (rel == (int32_t) rel) {
                    uint8_t *p = (uint8_t *) mem_slow[c].fm_insn_rip;
                    int32_t  r = (int32_t) rel;
                    p[0]       = 0xe9; /* JMP rel32 */
                    memcpy(p + 1, &r, sizeof(r));
                } else {
                    fatal("fastmem: site pool overflow out of rel32 range\n");
                }
            }
        } else {
            codegen_mem_slow(block, &mem_slow[c]);
            host_x86_JMP(block, mem_slow[c].ret);
        }
    }
    for (int c = 0; c < nr_fp_nm_slow; c++) {
        jump_here(fp_nm_slow[c].branch1);
        if (fp_nm_slow[c].branch2)
            jump_here(fp_nm_slow[c].branch2);
        codegen_fp_nm_slow_body(block, fp_nm_slow[c].oldpc, fp_nm_slow[c].add, fp_nm_slow[c].kind);
    }
    codegen_lazy_site = NULL;
    nr_mem_slow       = 0;
    nr_fp_nm_slow     = 0;
}

static void
codegen_mem_range_produce(codeblock_t *block, const uop_t *uop, int idx_reg, int rsi_dead)
{
    const uint32_t lo    = (uint32_t) (uint16_t) uop->mem_l0_off;
    const uint32_t hi_ok = 0x1000u - (uint32_t) uop->mem_l0_span;

    /* R9 = host_ptr(addr_p), cleared branchlessly to 0 if [addr_p - lo ..
       addr_p - lo + span - 1] could cross the 4 KB page boundary. */
    host_x86_LEA64_REG_BASE_INDEX(block, REG_R9, REG_RSI, idx_reg);
    if (lo)
        host_x86_LEA_REG_IMM(block, REG_R8, idx_reg, (uint32_t) (-(int32_t) lo));
    else
        host_x86_MOV32_REG_REG(block, REG_R8, idx_reg);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfffu);
    if (rsi_dead) {
        host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
        host_x86_CMP32_REG_IMM(block, REG_R8, hi_ok);
        host_x86_CMOVA64_REG_REG(block, REG_R9, REG_RSI);
    } else {
        host_x86_CMP32_REG_IMM(block, REG_R8, hi_ok);
        host_x86_MOV32_REG_IMM(block, REG_R8, 0);
        host_x86_CMOVA64_REG_REG(block, REG_R9, REG_R8);
    }
}

static void
codegen_mem_load_range_consume(codeblock_t *block, uop_t *uop, int kind, int dest_reg, int addr_reg, int32_t addr_disp, void *rout)
{
    const int32_t delta = (int32_t) uop->mem_l0_off;
    uint32_t     *miss_p;

    host_x86_TEST64_REG(block, REG_R9, REG_R9);
    miss_p = host_x86_JZ_long(block);
    switch (kind) {
        case MEM_B:
            host_x86_MOV8_REG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
        case MEM_W:
            host_x86_MOV16_REG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
        case MEM_L:
            host_x86_MOV32_REG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
        case MEM_SINGLE:
            host_x86_CVTSS2SD_XREG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
        case MEM_X:
            host_x86_MOVUPS_XREG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
        default: /* MEM_SS */
            host_x86_MOVSS_XREG_BASE_DISP(block, dest_reg, REG_R9, delta);
            break;
    }
    codegen_mem_slow_add(block, uop, NULL, miss_p, kind, dest_reg, addr_reg, addr_disp, -1, 0, 0, MEM_L0_RANGE_CONSUME, rout);
}

static void
codegen_mem_store_range_consume(codeblock_t *block, uop_t *uop, int kind, int addr_reg, int32_t addr_disp, int val_reg, void *rout)
{
    const int32_t delta      = (int32_t) uop->mem_l0_off;
    const int     val_is_gpr = (kind == MEM_B) || (kind == MEM_W) || (kind == MEM_L);
    int           slow_src_reg;
    uint32_t     *miss_p;

    if (val_is_gpr)
        slow_src_reg = (val_reg == REG_ECX) ? -1 : val_reg;
    else if (kind == MEM_SINGLE)
        slow_src_reg = -1;
    else
        slow_src_reg = val_reg; /* MEM_SS */

    host_x86_TEST64_REG(block, REG_R9, REG_R9);
    miss_p = host_x86_JZ_long(block);
    switch (kind) {
        case MEM_B:
            host_x86_MOV8_BASE_DISP_REG(block, REG_R9, delta, val_reg);
            break;
        case MEM_W:
            host_x86_MOV16_BASE_DISP_REG(block, REG_R9, delta, val_reg);
            break;
        case MEM_L:
            host_x86_MOV32_BASE_DISP_REG(block, REG_R9, delta, val_reg);
            break;
        case MEM_SINGLE:
            host_x86_MOVD_BASE_DISP_XREG(block, REG_R9, delta, REG_XMM_TEMP);
            break;
        case MEM_X:
            host_x86_MOVUPS_BASE_DISP_XREG(block, REG_R9, delta, val_reg);
            break;
        default: /* MEM_SS */
            host_x86_MOVSS_BASE_DISP_XREG(block, REG_R9, delta, val_reg);
            break;
    }
    codegen_mem_slow_add(block, uop, NULL, miss_p, kind, -1, addr_reg, addr_disp, slow_src_reg, 1, 0, MEM_L0_RANGE_CONSUME, rout);
}

static void
codegen_mem_load_tail(codeblock_t *block, uop_t *uop, int kind, int dest_reg, int idx_reg, void *rout, int const_aligned)
{
    uint32_t *misaligned_p  = NULL;
    uint32_t *miss_p;
    int       fused_align   = 0;
    int       l0_mode       = (const_aligned && (uop->mem_l0_tlb != MEM_L0_CLOBBER_SLOW))
        ? MEM_L0_NONE
        : (int) uop->mem_l0_tlb;
    int       base_reg      = REG_RSI;
    const int dst_clobbers_idx = ((kind == MEM_B) || (kind == MEM_W) || (kind == MEM_L)) && (dest_reg == idx_reg);
    int       slow_addr_reg    = (idx_reg == REG_ECX) ? -1 : idx_reg;

    if (!const_aligned) {
        const int sz = mem_access_size(kind);

        host_x86_SHR32_IMM(block, REG_ESI, 12);
        if ((l0_mode == MEM_L0_CONSUME)
            && ((sz == 2) || (sz == 4) || ((sz == 16) && uop->mem_align16)
                || ((sz == 1) && !((dest_reg >= 4) && (dest_reg < 8))))) {
            /* Intra-block L0 TLB hit: R8D holds verified page_nr (or -1 if
               producer/intervening slow path ran), R9 holds valid
               readlookup2[page_nr], and alignment is guaranteed by same-base
               aligned offset delta. */
            host_x86_CMP32_REG_REG(block, REG_ESI, REG_R8);
            miss_p   = host_x86_JNZ_long(block);
            base_reg = REG_R9;
        } else {
            if (l0_mode == MEM_L0_CONSUME)
                l0_mode = MEM_L0_CLOBBER_SLOW;
            if (l0_mode == MEM_L0_PRODUCE)
                host_x86_MOV32_REG_REG(block, REG_R8, REG_ESI);
            host_x86_MOV64_REG_TABLE_INDEX(block, REG_RSI, REG_RDI, (uop->late_limits & LATE_LIMIT_LOW) ? readlookup2_hi : readlookup2, REG_RSI);
            if ((sz == 2) || (sz == 4) || ((sz == 16) && uop->mem_align16)) {
                /* Valid readlookup2[] entries are 4 KB-aligned ((entry & 0xfff) == 0)
                   while LOOKUP_INV is -1 (low bits all 1), so ((entry | addr) & (sz - 1))
                   catches both TLB misses and misalignment in a single branch. */
                const int tmp_reg = (idx_reg == REG_ECX) ? REG_EDI : REG_ECX;

                host_x86_MOV32_REG_REG(block, tmp_reg, REG_ESI);
                host_x86_OR32_REG_REG(block, tmp_reg, idx_reg);
                host_x86_TEST8_REG_IMM(block, tmp_reg, sz - 1);
                miss_p      = host_x86_JNZ_long(block);
                fused_align = 1;
            } else {
                if (sz == 16) {
                    /* Only bail on a true 4 KB page crossing (((addr + 15) ^ addr) & 0x1000). */
                    host_x86_LEA_REG_IMM(block, REG_EDI, idx_reg, 15);
                    host_x86_XOR32_REG_REG(block, REG_EDI, idx_reg);
                    host_x86_TEST32_REG_IMM(block, REG_EDI, 0x1000);
                    misaligned_p = host_x86_JNZ_long(block);
                } else if (sz == 8) {
                    /*On 32-bit x86, doubles are commonly 4-byte aligned: only bail on a
                      true 4 KB page crossing (((addr + 7) ^ addr) & 0x1000).*/
                    host_x86_LEA_REG_IMM(block, REG_EDI, idx_reg, 7);
                    host_x86_XOR32_REG_REG(block, REG_EDI, idx_reg);
                    host_x86_TEST32_REG_IMM(block, REG_EDI, 0x1000);
                    misaligned_p = host_x86_JNZ_long(block);
                }
                host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
                miss_p = host_x86_JZ_long(block);
            }
            if (l0_mode == MEM_L0_PRODUCE)
                host_x86_MOV64_REG_REG(block, REG_R9, REG_RSI);
            else if ((l0_mode == MEM_L0_RANGE_PRODUCE) && dst_clobbers_idx)
                codegen_mem_range_produce(block, uop, idx_reg, 0);
        }
    } else {
        host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
        miss_p = host_x86_JZ_long(block);
    }
    switch (kind) {
        case MEM_B:
            host_x86_MOV8_REG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        case MEM_W:
            host_x86_MOV16_REG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        case MEM_L:
            host_x86_MOV32_REG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        case MEM_SINGLE:
            host_x86_CVTSS2SD_XREG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        case MEM_SS:
            host_x86_MOVSS_XREG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        case MEM_X:
            host_x86_MOVUPS_XREG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
        default:
            host_x86_MOVQ_XREG_BASE_INDEX(block, dest_reg, base_reg, idx_reg);
            break;
    }
    if (!const_aligned && (l0_mode == MEM_L0_RANGE_PRODUCE) && !dst_clobbers_idx)
        codegen_mem_range_produce(block, uop, idx_reg, 1);
    codegen_mem_slow_add(block, uop, misaligned_p, miss_p, kind, dest_reg, slow_addr_reg, 0, -1, 0, fused_align, l0_mode, rout);
}

static void
codegen_mem_store_tail(codeblock_t *block, uop_t *uop, int kind, int idx_reg, int val_reg, void *rout, int const_aligned)
{
    uint32_t *misaligned_p  = NULL;
    uint32_t *miss_p;
    int       fused_align   = 0;
    int       l0_mode       = (const_aligned && (uop->mem_l0_tlb != MEM_L0_CLOBBER_SLOW))
        ? MEM_L0_NONE
        : (int) uop->mem_l0_tlb;
    int       base_reg      = REG_RSI;
    int       slow_addr_reg = (idx_reg == REG_EDI) ? -1 : idx_reg;
    int       val_is_gpr    = (kind == MEM_B) || (kind == MEM_W) || (kind == MEM_L);
    int       slow_src_reg;

    if (val_is_gpr)
        slow_src_reg = (val_reg == REG_ECX) ? -1 : val_reg;
    else if (kind == MEM_SINGLE)
        slow_src_reg = -1;
    else if (kind == MEM_SS)
        slow_src_reg = val_reg;
    else
        slow_src_reg = (val_reg == REG_XMM_TEMP) ? -1 : val_reg;

    if (!const_aligned) {
        const int sz      = mem_access_size(kind);
        const int tmp_reg = (!val_is_gpr || (val_reg != REG_ECX))
            ? REG_ECX
            : ((idx_reg != REG_EDI) ? REG_EDI : REG_R8);

        host_x86_SHR32_IMM(block, REG_ESI, 12);
        if ((l0_mode == MEM_L0_CONSUME)
            && ((sz == 2) || (sz == 4) || ((sz == 16) && uop->mem_align16)
                || ((sz == 1) && !((val_reg >= 4) && (val_reg < 8))))) {
            /* Intra-block L0 TLB hit for writes: R8D holds verified page_nr
               (or -1), R9 holds valid writelookup2[page_nr]. */
            host_x86_CMP32_REG_REG(block, REG_ESI, REG_R8);
            miss_p   = host_x86_JNZ_long(block);
            base_reg = REG_R9;
        } else {
            if (l0_mode == MEM_L0_CONSUME)
                l0_mode = MEM_L0_CLOBBER_SLOW;
            if ((l0_mode == MEM_L0_PRODUCE) && (tmp_reg != REG_R8))
                host_x86_MOV32_REG_REG(block, REG_R8, REG_ESI);
            host_x86_MOV64_REG_TABLE_INDEX(block, REG_RSI, tmp_reg, (uop->late_limits & LATE_LIMIT_LOW) ? writelookup2_hi : writelookup2, REG_RSI);
            if ((sz == 2) || (sz == 4) || ((sz == 16) && uop->mem_align16)) {
                /* Valid writelookup2[] entries are 4 KB-aligned while LOOKUP_INV is -1,
                   so ((entry | addr) & (sz - 1)) catches both misses and misalignment
                   in one branch. */
                host_x86_MOV32_REG_REG(block, tmp_reg, REG_ESI);
                host_x86_OR32_REG_REG(block, tmp_reg, idx_reg);
                host_x86_TEST8_REG_IMM(block, tmp_reg, sz - 1);
                miss_p      = host_x86_JNZ_long(block);
                fused_align = (sz == 16) ? 1 : 0;
            } else {
                if (sz == 16) {
                    host_x86_LEA_REG_IMM(block, tmp_reg, idx_reg, 15);
                    host_x86_XOR32_REG_REG(block, tmp_reg, idx_reg);
                    host_x86_TEST32_REG_IMM(block, tmp_reg, 0x1000);
                    misaligned_p = host_x86_JNZ_long(block);
                } else if (sz == 8) {
                    host_x86_LEA_REG_IMM(block, tmp_reg, idx_reg, 7);
                    host_x86_XOR32_REG_REG(block, tmp_reg, idx_reg);
                    host_x86_TEST32_REG_IMM(block, tmp_reg, 0x1000);
                    misaligned_p = host_x86_JNZ_long(block);
                }
                host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
                miss_p = host_x86_JZ_long(block);
            }
            if (l0_mode == MEM_L0_PRODUCE) {
                if (tmp_reg == REG_R8) {
                    host_x86_MOV32_REG_REG(block, REG_R8, idx_reg);
                    host_x86_SHR32_IMM(block, REG_R8, 12);
                }
                host_x86_MOV64_REG_REG(block, REG_R9, REG_RSI);
            }
        }
    } else {
        host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
        miss_p = host_x86_JZ_long(block);
    }
    switch (kind) {
        case MEM_B:
            host_x86_MOV8_BASE_INDEX_REG(block, base_reg, idx_reg, val_reg);
            break;
        case MEM_W:
            host_x86_MOV16_BASE_INDEX_REG(block, base_reg, idx_reg, val_reg);
            break;
        case MEM_L:
            host_x86_MOV32_BASE_INDEX_REG(block, base_reg, idx_reg, val_reg);
            break;
        case MEM_SINGLE:
            host_x86_MOVD_BASE_INDEX_XREG(block, base_reg, idx_reg, REG_XMM_TEMP);
            break;
        case MEM_SS:
            host_x86_MOVSS_BASE_INDEX_XREG(block, base_reg, idx_reg, val_reg);
            break;
        case MEM_X:
            host_x86_MOVUPS_BASE_INDEX_XREG(block, base_reg, idx_reg, val_reg);
            break;
        default:
            host_x86_MOVQ_BASE_INDEX_XREG(block, base_reg, idx_reg, val_reg);
            break;
    }
    if (!const_aligned && (l0_mode == MEM_L0_RANGE_PRODUCE))
        codegen_mem_range_produce(block, uop, idx_reg, 1);
    codegen_mem_slow_add(block, uop, misaligned_p, miss_p, kind, -1, slow_addr_reg, 0, slow_src_reg, 1, fused_align, l0_mode, rout);
}

static inline void
codegen_mem_addr_reg(codeblock_t *block, const uop_t *uop, int addr_reg)
{
    if (ir_reg_is_invalid(uop->src_reg_a)) {
        if (uop->imm_data)
            host_x86_LEA_REG_IMM(block, REG_ESI, addr_reg, uop->imm_data);
        else
            host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
    } else {
        int seg_reg = HOST_REG_GET(uop->src_reg_a_real);

        host_x86_LEA_REG_REG(block, REG_ESI, seg_reg, addr_reg);
        if (uop->imm_data)
            host_x86_ADD32_REG_IMM(block, REG_ESI, uop->imm_data);
    }
}

static inline int
codegen_mem_load_addr_setup(codeblock_t *block, const uop_t *uop, int kind, int dest_reg, int addr_reg)
{
    if (ir_reg_is_invalid(uop->src_reg_a) && !uop->imm_data && !((kind == MEM_B) && (dest_reg >= 4) && (dest_reg < 8) && (addr_reg >= 8))) {
        host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
        return addr_reg;
    }
    if (ir_reg_is_invalid(uop->src_reg_a) && !uop->imm_data) {
        host_x86_MOV32_REG_REG(block, REG_ECX, addr_reg);
        host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
    } else {
        codegen_mem_addr_reg(block, uop, addr_reg);
        host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
    }
    return REG_ECX;
}

static inline int
codegen_mem_store_addr_setup(codeblock_t *block, const uop_t *uop, int addr_reg, int has_addr_imm)
{
    if (ir_reg_is_invalid(uop->src_reg_a) && (!has_addr_imm || !uop->imm_data)) {
        if (!has_addr_imm && uop->mem_off) {
            host_x86_LEA_REG_IMM(block, REG_ESI, addr_reg, (uint32_t) uop->mem_off);
            host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
            return REG_EDI;
        }
        host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
        return addr_reg;
    }
    if (!has_addr_imm) {
        host_x86_LEA_REG_REG(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), addr_reg);
        if (uop->mem_off)
            host_x86_ADD32_REG_IMM(block, REG_ESI, (uint32_t) uop->mem_off);
        host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
    } else {
        codegen_mem_addr_reg(block, uop, addr_reg);
        host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
    }
    return REG_EDI;
}

int
codegen_uop_fastmem_read_ok(const codeblock_t *block, const uop_t *uop)
{
    uint32_t t;
    int      dest_size;

    if (!mem_fastmem_active || UNLIKELY(mem_fastmem_sites_full))
        return 0;
    if ((block->status & (CPU_STATUS_PMODE | CPU_STATUS_V86 | CPU_STATUS_USE32))
        != (CPU_STATUS_PMODE | CPU_STATUS_USE32))
        return 0;
    if (!ir_reg_is_invalid(uop->src_reg_a) || uop->is_a16)
        return 0;

    t = uop->type & UOP_MASK;
    if (t == (UOP_MEM_LOAD_REG & UOP_MASK)) {
        if (ir_reg_is_invalid(uop->src_reg_b) || (IREG_GET_SIZE(uop->src_reg_b.reg) != IREG_SIZE_L))
            return 0;
        dest_size = IREG_GET_SIZE(uop->dest_reg_a.reg);
        if (dest_size == IREG_SIZE_BH)
            return 0;
        if ((dest_size == IREG_SIZE_X) && uop->mem_align16)
            return 0;
        return 1;
    }
    if (t == (UOP_MEM_LOAD_ABS & UOP_MASK)) {
        dest_size = IREG_GET_SIZE(uop->dest_reg_a.reg);
        if (dest_size == IREG_SIZE_BH)
            return 0;
        return 1;
    }
    if ((t == (UOP_MEM_LOAD_SINGLE & UOP_MASK)) || (t == (UOP_MEM_LOAD_DOUBLE & UOP_MASK))) {
        if (!ir_reg_is_invalid(uop->src_reg_b) && (IREG_GET_SIZE(uop->src_reg_b.reg) != IREG_SIZE_L))
            return 0;
        return 1;
    }
    return 0;
}

static int
codegen_mem_load_fastmem(codeblock_t *block, uop_t *uop, int kind, int dest_reg, int addr_reg, uint32_t addr_imm, void *rout)
{
    int         base_reg;
    int         idx_reg;
    int32_t     eff_disp;
    int         slow_addr_reg;
    int32_t     slow_addr_disp;
    uint8_t    *insn_rip;
    mem_slow_t *slow;

    if (!codegen_uop_fastmem_read_ok(block, uop))
        return 0;
    if (nr_mem_slow >= MEM_SLOW_MAX)
        return 0;
    if ((kind == MEM_B) && (dest_reg >= 4) && (dest_reg < 8))
        return 0;
    if ((kind == MEM_X) && uop->mem_align16)
        return 0;

    if (addr_reg >= 0) {
        const int32_t sdisp = (int32_t) addr_imm;

        if ((sdisp >= -65520) && (sdisp <= 65520)) {
            idx_reg        = addr_reg;
            eff_disp       = sdisp;
            slow_addr_reg  = addr_reg;
            slow_addr_disp = sdisp;
        } else {
            host_x86_LEA_REG_IMM(block, REG_ECX, addr_reg, addr_imm);
            idx_reg        = REG_ECX;
            eff_disp       = 0;
            slow_addr_reg  = REG_ECX;
            slow_addr_disp = 0;
        }
    } else if (addr_imm <= 0x7fffffffu) {
        idx_reg        = -1;
        eff_disp       = (int32_t) addr_imm;
        slow_addr_reg  = -1;
        slow_addr_disp = (int32_t) addr_imm;
    } else {
        host_x86_MOV32_REG_IMM(block, REG_ECX, addr_imm);
        idx_reg        = REG_ECX;
        eff_disp       = 0;
        slow_addr_reg  = REG_ECX;
        slow_addr_disp = 0;
    }

    if (codegen_fastmem_r12_active) {
        base_reg = REG_R12;
    } else {
        host_x86_MOV64_REG_ABS(block, REG_RSI, &mem_fastmem_read_base);
        base_reg = REG_RSI;
    }

    /* Guarantee insn_rip, the faulting load, and any NOP padding up to 5 bytes
       stay inside the same code chunk for in-place JMP rel32 backpatching. */
    codegen_alloc(block, 24);
    insn_rip = &block_write_data[block_pos];

    if (idx_reg < 0) {
        switch (kind) {
            case MEM_B:
                host_x86_MOV8_REG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            case MEM_W:
                host_x86_MOV16_REG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            case MEM_L:
                host_x86_MOV32_REG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            case MEM_SINGLE:
                host_x86_CVTSS2SD_XREG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            case MEM_SS:
                host_x86_MOVSS_XREG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            case MEM_X:
                host_x86_MOVUPS_XREG_BASE_DISP(block, dest_reg, base_reg, eff_disp);
                break;
            default: /* MEM_Q / MEM_DOUBLE */
                host_x86_MOVQ_XREG_BASE_OFFSET(block, dest_reg, base_reg, eff_disp);
                break;
        }
    } else {
        switch (kind) {
            case MEM_B:
                host_x86_MOV8_REG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            case MEM_W:
                host_x86_MOV16_REG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            case MEM_L:
                host_x86_MOV32_REG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            case MEM_SINGLE:
                host_x86_CVTSS2SD_XREG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            case MEM_SS:
                host_x86_MOVSS_XREG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            case MEM_X:
                host_x86_MOVUPS_XREG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
            default: /* MEM_Q / MEM_DOUBLE */
                host_x86_MOVQ_XREG_BASE_INDEX_DISP(block, dest_reg, base_reg, idx_reg, eff_disp);
                break;
        }
    }

    while ((&block_write_data[block_pos] - insn_rip) < 5)
        block_write_data[block_pos++] = 0x90; /* NOP padding for 5-byte JMP rel32 */

    slow               = &mem_slow[nr_mem_slow++];
    slow->misaligned_p = NULL;
    slow->miss_p       = NULL;
    slow->ret          = &block_write_data[block_pos];
    slow->rout         = rout;
    slow->late         = codegen_mem_late_rout(rout, uop);
    slow->lazy         = codegen_lazy_site;
    slow->fm_insn_rip  = (uintptr_t) insn_rip;
    slow->kind         = kind;
    slow->dest_reg     = dest_reg;
    slow->addr_reg     = slow_addr_reg;
    slow->addr_disp    = slow_addr_disp;
    slow->src_reg      = -1;
    slow->store        = 0;
    slow->add          = uop->imm_data2;
    slow->late_limits  = (uint8_t) uop->late_limits;
    slow->late_is_ss   = (uint8_t) ((uop->src_reg_a.reg == IREG_SS_base) || (ir_reg_is_invalid(uop->src_reg_a) && (uop->mem_seg == 2)));
    slow->mxcsr_state  = (uint8_t) codegen_mxcsr_is_new;
    slow->align16      = uop->mem_align16;
    slow->fused_align  = 0;
    slow->l0_mode       = (uop->mem_l0_tlb == MEM_L0_CLOBBER_SLOW) ? MEM_L0_CLOBBER_SLOW : MEM_L0_NONE;
    slow->fastmem       = 1;
    slow->has_store_imm = 0;
    slow->store_imm     = 0;
    return 1;
}

int
codegen_uop_fastmem_write_ok(const codeblock_t *block, const uop_t *uop)
{
    uint32_t t;
    int      src_size;

    if (!mem_fastmem_active || UNLIKELY(mem_fastmem_sites_full))
        return 0;
    if ((block->status & (CPU_STATUS_PMODE | CPU_STATUS_V86 | CPU_STATUS_USE32))
        != (CPU_STATUS_PMODE | CPU_STATUS_USE32))
        return 0;
    if (!ir_reg_is_invalid(uop->src_reg_a) || uop->is_a16)
        return 0;

    t = uop->type & UOP_MASK;
    if (t == (UOP_MEM_STORE_REG & UOP_MASK)) {
        if (ir_reg_is_invalid(uop->src_reg_b) || (IREG_GET_SIZE(uop->src_reg_b.reg) != IREG_SIZE_L))
            return 0;
        src_size = IREG_GET_SIZE(uop->src_reg_c.reg);
        if (src_size == IREG_SIZE_BH)
            return 0;
        if ((src_size == IREG_SIZE_X) && uop->mem_align16)
            return 0;
        return 1;
    }
    if (t == (UOP_MEM_STORE_ABS & UOP_MASK)) {
        src_size = IREG_GET_SIZE(uop->src_reg_b.reg);
        if (src_size == IREG_SIZE_BH)
            return 0;
        return 1;
    }
    if ((t == (UOP_MEM_STORE_IMM_8 & UOP_MASK))
        || (t == (UOP_MEM_STORE_IMM_16 & UOP_MASK))
        || (t == (UOP_MEM_STORE_IMM_32 & UOP_MASK))) {
        if (ir_reg_is_invalid(uop->src_reg_b) || (IREG_GET_SIZE(uop->src_reg_b.reg) != IREG_SIZE_L))
            return 0;
        return 1;
    }
    if ((t == (UOP_MEM_STORE_SINGLE & UOP_MASK)) || (t == (UOP_MEM_STORE_DOUBLE & UOP_MASK))) {
        if (!ir_reg_is_invalid(uop->src_reg_b) && (IREG_GET_SIZE(uop->src_reg_b.reg) != IREG_SIZE_L))
            return 0;
        return 1;
    }
    return 0;
}

static int
codegen_mem_store_fastmem(codeblock_t *block, uop_t *uop, int kind, int addr_reg, uint32_t addr_imm,
                          int val_reg, int has_imm_val, uint32_t imm_val, void *rout)
{
    int         base_reg;
    int         idx_reg;
    int32_t     eff_disp;
    int         slow_addr_reg;
    int32_t     slow_addr_disp;
    int         slow_src_reg;
    uint8_t    *insn_rip;
    mem_slow_t *slow;

    if (!codegen_uop_fastmem_write_ok(block, uop))
        return 0;
    if (nr_mem_slow >= MEM_SLOW_MAX)
        return 0;
    if (!has_imm_val && (kind == MEM_B) && (val_reg >= 4) && (val_reg < 8))
        return 0;
    if ((kind == MEM_X) && uop->mem_align16)
        return 0;

    if (addr_reg >= 0) {
        const int32_t sdisp = (int32_t) addr_imm;

        if ((sdisp >= -65520) && (sdisp <= 65520)) {
            idx_reg        = addr_reg;
            eff_disp       = sdisp;
            slow_addr_reg  = addr_reg;
            slow_addr_disp = sdisp;
        } else {
            host_x86_LEA_REG_IMM(block, REG_EDI, addr_reg, addr_imm);
            idx_reg        = REG_EDI;
            eff_disp       = 0;
            slow_addr_reg  = REG_EDI;
            slow_addr_disp = 0;
        }
    } else if (addr_imm <= 0x7fffffffu) {
        idx_reg        = -1;
        eff_disp       = (int32_t) addr_imm;
        slow_addr_reg  = -1;
        slow_addr_disp = (int32_t) addr_imm;
    } else {
        host_x86_MOV32_REG_IMM(block, REG_EDI, addr_imm);
        idx_reg        = REG_EDI;
        eff_disp       = 0;
        slow_addr_reg  = REG_EDI;
        slow_addr_disp = 0;
    }

    if (codegen_fastmem_r12_active) {
        base_reg = REG_R12;
    } else {
        host_x86_MOV64_REG_ABS(block, REG_RSI, &mem_fastmem_read_base);
        base_reg = REG_RSI;
    }

    /* Guarantee insn_rip, the faulting store, and any NOP padding up to 5 bytes
       stay inside the same code chunk for in-place JMP rel32 backpatching. */
    codegen_alloc(block, 24);
    insn_rip = &block_write_data[block_pos];

    if (has_imm_val) {
        if (idx_reg < 0) {
            if (kind == MEM_B)
                host_x86_MOV8_BASE_DISP_IMM(block, base_reg, eff_disp, (uint8_t) imm_val);
            else if (kind == MEM_W)
                host_x86_MOV16_BASE_DISP_IMM(block, base_reg, eff_disp, (uint16_t) imm_val);
            else
                host_x86_MOV32_BASE_DISP_IMM(block, base_reg, eff_disp, imm_val);
        } else {
            if (kind == MEM_B)
                host_x86_MOV8_BASE_INDEX_DISP_IMM(block, base_reg, idx_reg, eff_disp, (uint8_t) imm_val);
            else if (kind == MEM_W)
                host_x86_MOV16_BASE_INDEX_DISP_IMM(block, base_reg, idx_reg, eff_disp, (uint16_t) imm_val);
            else
                host_x86_MOV32_BASE_INDEX_DISP_IMM(block, base_reg, idx_reg, eff_disp, imm_val);
        }
        slow_src_reg = -1;
    } else {
        if (idx_reg < 0) {
            switch (kind) {
                case MEM_B:
                    host_x86_MOV8_BASE_DISP_REG(block, base_reg, eff_disp, val_reg);
                    break;
                case MEM_W:
                    host_x86_MOV16_BASE_DISP_REG(block, base_reg, eff_disp, val_reg);
                    break;
                case MEM_L:
                    host_x86_MOV32_BASE_DISP_REG(block, base_reg, eff_disp, val_reg);
                    break;
                case MEM_SINGLE:
                    host_x86_MOVD_BASE_DISP_XREG(block, base_reg, eff_disp, REG_XMM_TEMP);
                    break;
                case MEM_SS:
                    host_x86_MOVSS_BASE_DISP_XREG(block, base_reg, eff_disp, val_reg);
                    break;
                case MEM_X:
                    host_x86_MOVUPS_BASE_DISP_XREG(block, base_reg, eff_disp, val_reg);
                    break;
                default: /* MEM_Q / MEM_DOUBLE */
                    host_x86_MOVQ_BASE_OFFSET_XREG(block, base_reg, eff_disp, val_reg);
                    break;
            }
        } else {
            switch (kind) {
                case MEM_B:
                    host_x86_MOV8_BASE_INDEX_DISP_REG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
                case MEM_W:
                    host_x86_MOV16_BASE_INDEX_DISP_REG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
                case MEM_L:
                    host_x86_MOV32_BASE_INDEX_DISP_REG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
                case MEM_SINGLE:
                    host_x86_MOVD_BASE_INDEX_DISP_XREG(block, base_reg, idx_reg, eff_disp, REG_XMM_TEMP);
                    break;
                case MEM_SS:
                    host_x86_MOVSS_BASE_INDEX_DISP_XREG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
                case MEM_X:
                    host_x86_MOVUPS_BASE_INDEX_DISP_XREG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
                default: /* MEM_Q / MEM_DOUBLE */
                    host_x86_MOVQ_BASE_INDEX_DISP_XREG(block, base_reg, idx_reg, eff_disp, val_reg);
                    break;
            }
        }

        if ((kind == MEM_B) || (kind == MEM_W) || (kind == MEM_L))
            slow_src_reg = (val_reg == REG_ECX) ? -1 : val_reg;
        else if (kind == MEM_SINGLE)
            slow_src_reg = -1;
        else if (kind == MEM_SS)
            slow_src_reg = val_reg;
        else
            slow_src_reg = (val_reg == REG_XMM_TEMP) ? -1 : val_reg;
    }

    while ((&block_write_data[block_pos] - insn_rip) < 5)
        block_write_data[block_pos++] = 0x90; /* NOP padding for 5-byte JMP rel32 */

    slow                = &mem_slow[nr_mem_slow++];
    slow->misaligned_p  = NULL;
    slow->miss_p        = NULL;
    slow->ret           = &block_write_data[block_pos];
    slow->rout          = rout;
    slow->late          = NULL;
    slow->lazy          = codegen_lazy_site;
    slow->fm_insn_rip   = (uintptr_t) insn_rip;
    slow->kind          = kind;
    slow->dest_reg      = -1;
    slow->addr_reg      = slow_addr_reg;
    slow->addr_disp     = slow_addr_disp;
    slow->src_reg       = slow_src_reg;
    slow->store_imm     = imm_val;
    slow->store         = 1;
    slow->add           = uop->imm_data2;
    slow->late_limits   = (uint8_t) uop->late_limits;
    slow->late_is_ss    = (uint8_t) ((uop->src_reg_a.reg == IREG_SS_base) || (ir_reg_is_invalid(uop->src_reg_a) && (uop->mem_seg == 2)));
    slow->mxcsr_state   = (uint8_t) codegen_mxcsr_is_new;
    slow->align16       = uop->mem_align16;
    slow->fused_align   = 0;
    slow->l0_mode       = (uop->mem_l0_tlb == MEM_L0_CLOBBER_SLOW) ? MEM_L0_CLOBBER_SLOW : MEM_L0_NONE;
    slow->fastmem       = 1;
    slow->has_store_imm = has_imm_val ? 1u : 0u;
    return 1;
}

static int
codegen_MEM_LOAD_ABS(codeblock_t *block, uop_t *uop)
{
    int   dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int   dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int   kind;
    void *rout;

    if (REG_IS_B(dest_size)) {
        kind = MEM_B;
        rout = codegen_mem_load_byte;
    } else if (REG_IS_W(dest_size)) {
        kind = MEM_W;
        rout = codegen_mem_load_word;
    } else if (REG_IS_L(dest_size)) {
        kind = MEM_L;
        rout = codegen_mem_load_long;
    } else {
#    ifdef RECOMPILER_DEBUG
        fatal("MEM_LOAD_ABS - %02x\n", uop->dest_reg_a_real);
#    endif
        return 0;
    }

    if (codegen_mem_load_fastmem(block, uop, kind, dest_reg, -1, uop->imm_data, rout))
        return 0;

    if (ir_reg_is_invalid(uop->src_reg_a) && ((uop->imm_data & 0xfff) <= (uint32_t) (0x1000 - mem_access_size(kind)))) {
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? readlookup2_hi : readlookup2)[uop->imm_data >> 12]);
        codegen_mem_load_tail(block, uop, kind, dest_reg, REG_ECX, rout, 1);
    } else {
        if (ir_reg_is_invalid(uop->src_reg_a)) {
            host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
            host_x86_MOV32_REG_IMM(block, REG_ESI, uop->imm_data);
        } else {
            host_x86_LEA_REG_IMM(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), uop->imm_data);
            host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
        }
        codegen_mem_load_tail(block, uop, kind, dest_reg, REG_ECX, rout, 0);
    }

    return 0;
}
static int
codegen_MEM_LOAD_REG(codeblock_t *block, uop_t *uop)
{
    int   dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int   addr_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int   dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int   kind;
    void *rout;
    int   idx_reg;

    if (REG_IS_B(dest_size)) {
        kind = MEM_B;
        rout = codegen_mem_load_byte;
    } else if (REG_IS_W(dest_size)) {
        kind = MEM_W;
        rout = codegen_mem_load_word;
    } else if (REG_IS_L(dest_size)) {
        kind = MEM_L;
        rout = codegen_mem_load_long;
    } else if (REG_IS_Q(dest_size)) {
        kind = MEM_Q;
        rout = codegen_mem_load_quad;
    } else if (REG_IS_X(dest_size)) {
        kind = MEM_X;
        rout = codegen_mem_load_xmm;
    } else {
#    ifdef RECOMPILER_DEBUG
        fatal("MEM_LOAD_REG - %02x\n", uop->dest_reg_a_real);
#    endif
        return 0;
    }

    if (codegen_mem_load_fastmem(block, uop, kind, dest_reg, addr_reg, uop->imm_data, rout))
        return 0;

    if ((uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME)
        && ((kind == MEM_W) || (kind == MEM_L) || ((kind == MEM_X) && uop->mem_align16)
            || ((kind == MEM_B) && !((dest_reg >= 4) && (dest_reg < 8))))) {
        codegen_mem_load_range_consume(block, uop, kind, dest_reg, addr_reg, (int32_t) uop->imm_data, rout);
        return 0;
    }

    idx_reg = codegen_mem_load_addr_setup(block, uop, kind, dest_reg, addr_reg);
    codegen_mem_load_tail(block, uop, kind, dest_reg, idx_reg, rout, 0);

    return 0;
}
static int
codegen_MEM_LOAD_REG_EA(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int addr_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (ir_reg_is_invalid(uop->src_reg_a))
        host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
    else
        host_x86_LEA_REG_REG(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), addr_reg);
    if (REG_IS_W(dest_size))
        host_x86_CALL(block, codegen_mem_load_word_ea);
    else if (REG_IS_L(dest_size))
        host_x86_CALL(block, codegen_mem_load_long_ea);
    else
        fatal("MEM_LOAD_REG_EA - %02x\n", uop->dest_reg_a_real);
    host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
    codegen_exit_Jcc(block, uop, codegen_exit_rout, host_x86_JNZ_long, host_x86_JZ_long);
    if (REG_IS_W(dest_size))
        host_x86_MOV16_REG_REG(block, dest_reg, REG_ECX);
    else
        host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_MEM_LOAD_SINGLE(codeblock_t *block, uop_t *uop)
{
    int   dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int   dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int   is_f32    = REG_IS_X(dest_size) || ((uop->f32_flags & UOP_F32_DEST) != 0);
    int   kind      = is_f32 ? MEM_SS : MEM_SINGLE;
    void *rout      = is_f32 ? codegen_mem_load_long : codegen_mem_load_single;

#    ifdef RECOMPILER_DEBUG
    if (!REG_IS_D(dest_size) && !REG_IS_X(dest_size))
        fatal("MEM_LOAD_SINGLE - %02x\n", uop->dest_reg_a_real);
#    endif
    if (ir_reg_is_invalid(uop->src_reg_b) && ir_reg_is_invalid(uop->src_reg_a)) {
        if (codegen_mem_load_fastmem(block, uop, kind, dest_reg, -1, uop->imm_data, rout))
            return 0;
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? readlookup2_hi : readlookup2)[uop->imm_data >> 12]);
        codegen_mem_load_tail(block, uop, kind, dest_reg, REG_ECX, rout, 1);
    } else {
        int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

        if (codegen_mem_load_fastmem(block, uop, kind, dest_reg, addr_reg, uop->imm_data, rout))
            return 0;
        if (uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME) {
            codegen_mem_load_range_consume(block, uop, kind, dest_reg, addr_reg, (int32_t) uop->imm_data, rout);
            return 0;
        }
        int idx_reg = codegen_mem_load_addr_setup(block, uop, kind, dest_reg, addr_reg);

        codegen_mem_load_tail(block, uop, kind, dest_reg, idx_reg, rout, 0);
    }

    return 0;
}
static int
codegen_MEM_LOAD_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_D(dest_size))
        fatal("MEM_LOAD_DOUBLE - %02x\n", uop->dest_reg_a_real);
#    endif
    if (ir_reg_is_invalid(uop->src_reg_b) && ir_reg_is_invalid(uop->src_reg_a)) {
        if (codegen_mem_load_fastmem(block, uop, MEM_DOUBLE, dest_reg, -1, uop->imm_data, codegen_mem_load_double))
            return 0;
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? readlookup2_hi : readlookup2)[uop->imm_data >> 12]);
        codegen_mem_load_tail(block, uop, MEM_DOUBLE, dest_reg, REG_ECX, codegen_mem_load_double, 1);
    } else {
        int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

        if (codegen_mem_load_fastmem(block, uop, MEM_DOUBLE, dest_reg, addr_reg, uop->imm_data, codegen_mem_load_double))
            return 0;
        int idx_reg  = codegen_mem_load_addr_setup(block, uop, MEM_DOUBLE, dest_reg, addr_reg);

        codegen_mem_load_tail(block, uop, MEM_DOUBLE, dest_reg, idx_reg, codegen_mem_load_double, 0);
    }

    return 0;
}

static int
codegen_MEM_STORE_ABS(codeblock_t *block, uop_t *uop)
{
    int   src_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int   src_size = IREG_GET_SIZE(uop->src_reg_b_real);
    int   kind;
    void *rout;

    if (REG_IS_B(src_size)) {
        kind = MEM_B;
        rout = codegen_mem_store_byte;
    } else if (REG_IS_W(src_size)) {
        kind = MEM_W;
        rout = codegen_mem_store_word;
    } else if (REG_IS_L(src_size)) {
        kind = MEM_L;
        rout = codegen_mem_store_long;
    } else {
#    ifdef RECOMPILER_DEBUG
        fatal("MEM_STORE_ABS - %02x\n", uop->src_reg_b_real);
#    endif
        return 0;
    }

    if (codegen_mem_store_fastmem(block, uop, kind, -1, uop->imm_data, src_reg, 0, 0, rout))
        return 0;

    if (ir_reg_is_invalid(uop->src_reg_a) && ((uop->imm_data & 0xfff) <= (uint32_t) (0x1000 - mem_access_size(kind)))) {
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? writelookup2_hi : writelookup2)[uop->imm_data >> 12]);
        codegen_mem_store_tail(block, uop, kind, REG_EDI, src_reg, rout, 1);
    } else {
        if (ir_reg_is_invalid(uop->src_reg_a)) {
            host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
            host_x86_MOV32_REG_IMM(block, REG_ESI, uop->imm_data);
        } else {
            host_x86_LEA_REG_IMM(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), uop->imm_data);
            host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
        }
        codegen_mem_store_tail(block, uop, kind, REG_EDI, src_reg, rout, 0);
    }

    return 0;
}

static int
codegen_MEM_STORE_IMM_8(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    if (codegen_mem_store_fastmem(block, uop, MEM_B, addr_reg, (uint32_t) uop->mem_off, -1, 1, uop->imm_data, codegen_mem_store_byte))
        return 0;

    if (uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME) {
        host_x86_MOV8_REG_IMM(block, REG_ECX, uop->imm_data);
        codegen_mem_store_range_consume(block, uop, MEM_B, addr_reg, uop->mem_off, REG_ECX, codegen_mem_store_byte);
        return 0;
    }
    int idx_reg = codegen_mem_store_addr_setup(block, uop, addr_reg, 0);

    host_x86_MOV8_REG_IMM(block, REG_ECX, uop->imm_data);
    codegen_mem_store_tail(block, uop, MEM_B, idx_reg, REG_ECX, codegen_mem_store_byte, 0);

    return 0;
}
static int
codegen_MEM_STORE_IMM_16(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    if (codegen_mem_store_fastmem(block, uop, MEM_W, addr_reg, (uint32_t) uop->mem_off, -1, 1, uop->imm_data & 0xffffu, codegen_mem_store_word))
        return 0;

    if (uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME) {
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data & 0xffff);
        codegen_mem_store_range_consume(block, uop, MEM_W, addr_reg, uop->mem_off, REG_ECX, codegen_mem_store_word);
        return 0;
    }
    int idx_reg = codegen_mem_store_addr_setup(block, uop, addr_reg, 0);

    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data & 0xffff); /*only CX is stored*/
    codegen_mem_store_tail(block, uop, MEM_W, idx_reg, REG_ECX, codegen_mem_store_word, 0);

    return 0;
}
static int
codegen_MEM_STORE_IMM_32(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    if (codegen_mem_store_fastmem(block, uop, MEM_L, addr_reg, (uint32_t) uop->mem_off, -1, 1, uop->imm_data, codegen_mem_store_long))
        return 0;

    if (uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME) {
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
        codegen_mem_store_range_consume(block, uop, MEM_L, addr_reg, uop->mem_off, REG_ECX, codegen_mem_store_long);
        return 0;
    }
    int idx_reg = codegen_mem_store_addr_setup(block, uop, addr_reg, 0);

    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
    codegen_mem_store_tail(block, uop, MEM_L, idx_reg, REG_ECX, codegen_mem_store_long, 0);

    return 0;
}

static int
codegen_MEM_STORE_REG(codeblock_t *block, uop_t *uop)
{
    int   addr_reg = HOST_REG_GET(uop->src_reg_b_real);
    int   src_reg  = HOST_REG_GET(uop->src_reg_c_real);
    int   src_size = IREG_GET_SIZE(uop->src_reg_c_real);
    int   idx_reg;
    int   val_reg  = src_reg;
    int   kind;
    void *rout;

    if (REG_IS_B(src_size)) {
        kind = MEM_B;
        rout = codegen_mem_store_byte;
    } else if (REG_IS_W(src_size)) {
        kind = MEM_W;
        rout = codegen_mem_store_word;
    } else if (REG_IS_L(src_size)) {
        kind = MEM_L;
        rout = codegen_mem_store_long;
    } else if (REG_IS_Q(src_size)) {
        kind = MEM_Q;
        rout = codegen_mem_store_quad;
    } else if (REG_IS_X(src_size)) {
        kind = MEM_X;
        rout = codegen_mem_store_xmm;
    } else {
#    ifdef RECOMPILER_DEBUG
        fatal("MEM_STORE_REG - %02x\n", uop->src_reg_b_real);
#    endif
        return 0;
    }
    if (codegen_mem_store_fastmem(block, uop, kind, addr_reg, uop->imm_data, src_reg, 0, 0, rout))
        return 0;
    if ((uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME)
        && ((kind == MEM_W) || (kind == MEM_L) || ((kind == MEM_X) && uop->mem_align16)
            || ((kind == MEM_B) && !((src_reg >= 4) && (src_reg < 8))))) {
        codegen_mem_store_range_consume(block, uop, kind, addr_reg, (int32_t) uop->imm_data, src_reg, rout);
        return 0;
    }
    idx_reg = codegen_mem_store_addr_setup(block, uop, addr_reg, 1);
    if ((kind == MEM_B) && (src_reg >= 4) && (src_reg < 8) && (idx_reg >= 8)) {
        host_x86_MOV8_REG_REG(block, REG_ECX, src_reg);
        val_reg = REG_ECX;
    }
    codegen_mem_store_tail(block, uop, kind, idx_reg, val_reg, rout, 0);

    return 0;
}

static int
codegen_MEM_STORE_SINGLE(codeblock_t *block, uop_t *uop)
{
    int   src_reg  = HOST_REG_GET(uop->src_reg_c_real);
    int   src_size = IREG_GET_SIZE(uop->src_reg_c_real);
    int   kind;
    int   val_reg;
    void *rout;

    if (REG_IS_X(src_size) || (uop->f32_flags & UOP_F32_SRCC)) {
        kind    = MEM_SS;
        val_reg = src_reg;
        rout    = codegen_mem_store_long;
    } else {
#    ifdef RECOMPILER_DEBUG
        if (!REG_IS_D(src_size))
            fatal("MEM_STORE_SINGLE - %02x\n", uop->src_reg_c_real);
#    endif
        codegen_mxcsr_use_new(block);
        host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, src_reg);
        codegen_backend_mxcsr_flush(block);
        kind    = MEM_SINGLE;
        val_reg = REG_XMM_TEMP;
        rout    = codegen_mem_store_single;
    }
    if (ir_reg_is_invalid(uop->src_reg_b) && ir_reg_is_invalid(uop->src_reg_a)) {
        if (codegen_mem_store_fastmem(block, uop, kind, -1, uop->imm_data, val_reg, 0, 0, rout))
            return 0;
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? writelookup2_hi : writelookup2)[uop->imm_data >> 12]);
        codegen_mem_store_tail(block, uop, kind, REG_EDI, val_reg, rout, 1);
    } else {
        int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

        if (codegen_mem_store_fastmem(block, uop, kind, addr_reg, uop->imm_data, val_reg, 0, 0, rout))
            return 0;
        if (uop->mem_l0_tlb == MEM_L0_RANGE_CONSUME) {
            codegen_mem_store_range_consume(block, uop, kind, addr_reg, (int32_t) uop->imm_data, val_reg, rout);
            return 0;
        }
        int idx_reg = codegen_mem_store_addr_setup(block, uop, addr_reg, 1);

        codegen_mem_store_tail(block, uop, kind, idx_reg, val_reg, rout, 0);
    }

    return 0;
}
static int
codegen_MEM_STORE_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_c_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_c_real);
    if (!REG_IS_D(src_size))
        fatal("MEM_STORE_DOUBLE - %02x\n", uop->src_reg_b_real);
#    endif
    if (uop->f32_flags & UOP_F32_SRCC) {
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg);
        src_reg = REG_XMM_TEMP;
    }
    if (ir_reg_is_invalid(uop->src_reg_b) && ir_reg_is_invalid(uop->src_reg_a)) {
        if (codegen_mem_store_fastmem(block, uop, MEM_DOUBLE, -1, uop->imm_data, src_reg, 0, 0, codegen_mem_store_double))
            return 0;
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
        host_x86_MOV64_REG_ABS(block, REG_RSI, &((uop->late_limits & LATE_LIMIT_LOW) ? writelookup2_hi : writelookup2)[uop->imm_data >> 12]);
        codegen_mem_store_tail(block, uop, MEM_DOUBLE, REG_EDI, src_reg, codegen_mem_store_double, 1);
    } else {
        int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

        if (codegen_mem_store_fastmem(block, uop, MEM_DOUBLE, addr_reg, uop->imm_data, src_reg, 0, 0, codegen_mem_store_double))
            return 0;
        int idx_reg  = codegen_mem_store_addr_setup(block, uop, addr_reg, 1);

        codegen_mem_store_tail(block, uop, MEM_DOUBLE, idx_reg, src_reg, codegen_mem_store_double, 0);
    }

    return 0;
}

static int
codegen_MOV(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_D(dest_size) && REG_IS_D(src_size)) {
        host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg);
    } else if (REG_IS_Q(dest_size) && REG_IS_Q(src_size)) {
        host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg);
    } else if (REG_IS_X(dest_size) && REG_IS_X(src_size)) {
        host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        if (uop->imm_data == 0)
            host_x86_XOR32_REG_REG(block, dest_reg, dest_reg);
        else
            host_x86_MOV32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size)) {
        host_x86_MOV16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size)) {
        host_x86_MOV8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_IMM %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_PTR(codeblock_t *block, uop_t *uop)
{
    if (uop->p == NULL) {
        int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
        host_x86_XOR32_REG_REG(block, dest_reg, dest_reg);
    } else
        host_x86_MOV64_REG_IMM(block, uop->dest_reg_a_real, (uint64_t) uop->p);
    return 0;
}
static int
codegen_LOAD_PTR_IDX(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int idx_reg   = HOST_REG_GET(uop->src_reg_a_real);

    /*The pointer may be anywhere in the address space. The index register
      holds a 32-bit value, zero-extended, as every 32-bit op leaves it*/
    host_x86_MOV64_REG_IMM(block, REG_ECX, (uint64_t) (uintptr_t) uop->p);
    if ((uop->imm_data == 8) && (REG_IS_Q(dest_size) || REG_IS_D(dest_size)))
        host_x86_MOVQ_XREG_BASE_INDEX(block, dest_reg, REG_ECX, idx_reg);
    else if ((uop->imm_data == 4) && REG_IS_L(dest_size))
        host_x86_MOV32_REG_BASE_INDEX(block, dest_reg, REG_ECX, idx_reg);
    else if ((uop->imm_data == 2) && REG_IS_L(dest_size))
        host_x86_MOVZX_BASE_INDEX_32_16(block, dest_reg, REG_ECX, idx_reg);
    else if ((uop->imm_data == 1) && REG_IS_L(dest_size))
        host_x86_MOVZX_BASE_INDEX_32_8(block, dest_reg, REG_ECX, idx_reg);
    else
        fatal("LOAD_PTR_IDX %02x %i\n", uop->dest_reg_a_real, (int) uop->imm_data);

    return 0;
}
static int
codegen_STORE_PTR_IDX(codeblock_t *block, uop_t *uop)
{
    int idx_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_b_real);

    host_x86_MOV64_REG_IMM(block, REG_ECX, (uint64_t) (uintptr_t) uop->p);
    if ((uop->imm_data == 8) && (REG_IS_Q(src_size) || REG_IS_D(src_size)))
        host_x86_MOVQ_BASE_INDEX_XREG(block, REG_ECX, idx_reg, src_reg);
    else if ((uop->imm_data == 4) && REG_IS_L(src_size))
        host_x86_MOV32_BASE_INDEX_REG(block, REG_ECX, idx_reg, src_reg);
    else if ((uop->imm_data == 2) && REG_IS_L(src_size))
        host_x86_MOV16_BASE_INDEX_REG(block, REG_ECX, idx_reg, src_reg);
    else if ((uop->imm_data == 1) && REG_IS_L(src_size))
        host_x86_MOV8_BASE_INDEX_REG(block, REG_ECX, idx_reg, src_reg);
    else
        fatal("STORE_PTR_IDX %02x %i\n", uop->src_reg_b_real, (int) uop->imm_data);

    return 0;
}
static int
codegen_STORE_PTR_REG(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if ((uop->imm_data == 8) && (REG_IS_Q(src_size) || REG_IS_D(src_size))) {
        host_x86_MOV64_REG_IMM(block, REG_ECX, (uint64_t) (uintptr_t) uop->p);
        host_x86_MOVQ_BASE_OFFSET_XREG(block, REG_ECX, 0, src_reg);
    } else if ((uop->imm_data == 4) && REG_IS_L(src_size))
        host_x86_MOV32_ABS_REG(block, uop->p, src_reg);
    else if ((uop->imm_data == 2) && REG_IS_L(src_size))
        host_x86_MOV16_ABS_REG(block, uop->p, src_reg);
    else if ((uop->imm_data == 1) && REG_IS_L(src_size))
        host_x86_MOV8_ABS_REG(block, uop->p, src_reg);
    else
        fatal("STORE_PTR_REG %02x %i\n", uop->src_reg_a_real, (int) uop->imm_data);

    return 0;
}

static int
codegen_MOV_REG_PTR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOV32_REG_ABS(block, dest_reg, uop->p);
    } else if (REG_IS_Q(dest_size) || REG_IS_D(dest_size)) {
        /*The pointer may be anywhere in the address space*/
        host_x86_MOV64_REG_IMM(block, REG_ECX, (uint64_t) (uintptr_t) uop->p);
        host_x86_MOVQ_XREG_BASE_OFFSET(block, dest_reg, REG_ECX, 0);
    } else
        fatal("MOV_REG_PTR %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVZX_REG_PTR_8(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOVZX_REG_ABS_32_8(block, dest_reg, uop->p);
    } else if (REG_IS_W(dest_size)) {
        host_x86_MOVZX_REG_ABS_16_8(block, dest_reg, uop->p);
    } else if (REG_IS_B(dest_size)) {
        host_x86_MOV8_REG_ABS(block, dest_reg, uop->p);
    } else
        fatal("MOVZX_REG_PTR_8 %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVZX_REG_PTR_16(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOVZX_REG_ABS_32_16(block, dest_reg, uop->p);
    } else if (REG_IS_W(dest_size)) {
        host_x86_MOV16_REG_ABS(block, dest_reg, uop->p);
    } else
        fatal("MOVZX_REG_PTR_16 %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVSX(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_W(src_size)) {
        host_x86_MOVSX_REG_32_16(block, dest_reg, src_reg);
    } else if (REG_IS_BH(src_size) && (dest_reg & 8)) {
        /*AH-BH and R8-R15 can't share an instruction: extend into ECX*/
        host_x86_MOVSX_REG_32_8(block, REG_ECX, src_reg);
        if (REG_IS_L(dest_size))
            host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);
        else
            host_x86_MOV16_REG_REG(block, dest_reg, REG_ECX);
    } else if (REG_IS_L(dest_size) && REG_IS_B(src_size)) {
        host_x86_MOVSX_REG_32_8(block, dest_reg, src_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_B(src_size)) {
        host_x86_MOVSX_REG_16_8(block, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOVSX %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOVZX(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_L(src_size)) {
        host_x86_MOVD_XREG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_L(dest_size) && REG_IS_Q(src_size)) {
        host_x86_MOVD_REG_XREG(block, dest_reg, src_reg);
    } else if (REG_IS_L(dest_size) && REG_IS_W(src_size)) {
        host_x86_MOVZX_REG_32_16(block, dest_reg, src_reg);
    } else if (REG_IS_BH(src_size) && (dest_reg & 8)) {
        /*AH-BH and R8-R15 can't share an instruction: extend into ECX*/
        host_x86_MOVZX_REG_32_8(block, REG_ECX, src_reg);
        if (REG_IS_L(dest_size))
            host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);
        else
            host_x86_MOV16_REG_REG(block, dest_reg, REG_ECX);
    } else if (REG_IS_L(dest_size) && REG_IS_B(src_size)) {
        host_x86_MOVZX_REG_32_8(block, dest_reg, src_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_B(src_size)) {
        host_x86_MOVZX_REG_16_8(block, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOVZX %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_MOV_DOUBLE_INT(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_L(src_size)) {
        if (uop->f32_flags & UOP_F32_DEST)
            host_x86_CVTSI2SS_XREG_REG(block, dest_reg, src_reg);
        else
            host_x86_CVTSI2SD_XREG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_D(dest_size) && REG_IS_W(src_size)) {
        host_x86_MOVSX_REG_32_16(block, REG_ECX, src_reg);
        if (uop->f32_flags & UOP_F32_DEST)
            host_x86_CVTSI2SS_XREG_REG(block, dest_reg, REG_ECX);
        else
            host_x86_CVTSI2SD_XREG_REG(block, dest_reg, REG_ECX);
    } else if (REG_IS_D(dest_size) && REG_IS_Q(src_size)) {
        host_x86_MOVQ_REG_XREG(block, REG_RCX, src_reg);
        host_x86_CVTSI2SD_XREG_REG64(block, dest_reg, REG_RCX);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_DOUBLE_INT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
/*dest_reg = src_reg converted in the guest's RC. uop->imm_data is the hinted
  RC: both nearest (0x0000 -> CVTSD2SI) and chop (0x6000 -> CVTTSD2SI) execute
  without serializing LDMXCSR instructions, with the hinted mode placed on the
  fallthrough path so in-block FLDCW+FISTP+FLDCW (_ftol) never triggers LDMXCSR.*/
static void
codegen_fp_to_int(codeblock_t *block, uop_t *uop, int dest_reg, int src_reg, int is_64)
{
    uint32_t *not_first;
    uint32_t *slow;
    uint32_t *done1;
    uint32_t *done2;

    codegen_alloc(block, 128);
    host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.new_fp_control);
    host_x86_AND32_REG_IMM(block, REG_ESI, 0x6000);
    if (uop->imm_data == X87_ROUNDING_CHOP) {
        host_x86_CMP32_REG_IMM(block, REG_ESI, 0x6000);
        not_first = host_x86_JNZ_long(block);
        if (is_64)
            host_x86_CVTTSD2SI_REG64_XREG(block, dest_reg, src_reg);
        else
            host_x86_CVTTSD2SI_REG_XREG(block, dest_reg, src_reg);
        done1      = host_x86_JMP_long(block);
        *not_first = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) not_first) - 4;
        host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
        slow = host_x86_JNZ_long(block);
        if (is_64)
            host_x86_CVTSD2SI_REG64_XREG(block, dest_reg, src_reg);
        else
            host_x86_CVTSD2SI_REG_XREG(block, dest_reg, src_reg);
        done2 = host_x86_JMP_long(block);
    } else {
        not_first = host_x86_JNZ_long(block);
        if (is_64)
            host_x86_CVTSD2SI_REG64_XREG(block, dest_reg, src_reg);
        else
            host_x86_CVTSD2SI_REG_XREG(block, dest_reg, src_reg);
        done1      = host_x86_JMP_long(block);
        *not_first = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) not_first) - 4;
        host_x86_CMP32_REG_IMM(block, REG_ESI, 0x6000);
        slow = host_x86_JNZ_long(block);
        if (is_64)
            host_x86_CVTTSD2SI_REG64_XREG(block, dest_reg, src_reg);
        else
            host_x86_CVTTSD2SI_REG_XREG(block, dest_reg, src_reg);
        done2 = host_x86_JMP_long(block);
    }
    *slow = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) slow) - 4;
    host_x86_LDMXCSR(block, &cpu_state.new_fp_control);
    if (is_64)
        host_x86_CVTSD2SI_REG64_XREG(block, dest_reg, src_reg);
    else
        host_x86_CVTSD2SI_REG_XREG(block, dest_reg, src_reg);
    host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
    *done1 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) done1) - 4;
    *done2 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) done2) - 4;
}
static int
codegen_MOV_INT_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(src_size) && (uop->f32_flags & UOP_F32_SRCA)) {
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg);
        src_reg = REG_XMM_TEMP;
    }

    if (REG_IS_L(dest_size) && REG_IS_D(src_size)) {
        codegen_fp_to_int(block, uop, dest_reg, src_reg, 0);
    } else if (REG_IS_W(dest_size) && REG_IS_D(src_size)) {
        codegen_fp_to_int(block, uop, REG_ECX, src_reg, 0);
        /* A word overflow stores the integer indefinite, not the low
           word of the dword conversion. This also catches NaN/infinity. */
        host_x86_MOVSX_REG_32_16(block, REG_ESI, REG_ECX);
        host_x86_CMP32_REG_REG(block, REG_ESI, REG_ECX);
        uint32_t *in_range = host_x86_JZ_long(block);
        host_x86_MOV32_REG_IMM(block, REG_ECX, 0x8000);
        *in_range = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) in_range) - 4;
        host_x86_MOV16_REG_REG(block, dest_reg, REG_ECX);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_INT_DOUBLE %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_INT_DOUBLE_64(codeblock_t *block, uop_t *uop)
{
    int dest_reg    = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg     = HOST_REG_GET(uop->src_reg_a_real);
    int src_64_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int tag_reg     = HOST_REG_GET(uop->src_reg_c_real);
    int dest_size   = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size    = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_64_size = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_D(src_size) && REG_IS_Q(src_64_size)) {
        uint32_t *branch_offset;

        /*If TAG_UINT64 is set then the source is MM[]. Otherwise it is a double in ST()*/
        host_x86_MOVQ_XREG_XREG(block, dest_reg, src_64_reg);
        host_x86_TEST8_REG(block, tag_reg, tag_reg);
        branch_offset = host_x86_JS_long(block);

        codegen_fp_to_int(block, uop, REG_RCX, src_reg, 1);
        host_x86_MOVQ_XREG_REG(block, dest_reg, REG_RCX);

        *branch_offset = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 4;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_INT_DOUBLE_64 %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_NOP(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
    return 0;
}

static int
codegen_SSE_ENTER(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_TEST8_REG_IMM(block, REG_ECX, 0xc);
    if (nr_fp_nm_slow < FP_NM_SLOW_MAX) {
        fp_nm_slow_t *s = &fp_nm_slow[nr_fp_nm_slow++];

        s->branch1 = host_x86_JNZ_long(block);
        host_x86_MOV32_REG_ABS(block, REG_ECX, &cr4);
        host_x86_TEST32_REG_IMM(block, REG_ECX, CR4_OSFXSR);
        s->branch2 = host_x86_JZ_long(block);
        s->oldpc   = uop->imm_data;
        s->add     = uop->imm_data2;
        s->kind    = FP_NM_KIND_SSE;
    } else {
        uint32_t *fault1 = host_x86_JNZ_long(block);
        uint32_t *ok;

        host_x86_MOV32_REG_ABS(block, REG_ECX, &cr4);
        host_x86_TEST32_REG_IMM(block, REG_ECX, CR4_OSFXSR);
        ok = host_x86_JNZ_long(block);

        *fault1 = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) fault1) - 4;
        codegen_fp_nm_slow_body(block, uop->imm_data, uop->imm_data2, FP_NM_KIND_SSE);
        *ok = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) ok) - 4;
    }
    return 0;
}

static int
codegen_SSE_BINOP(codeblock_t *block, uop_t *uop)
{
    int     dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int     src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    int     src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
    int     rhs       = src_reg_b;
    uint8_t op        = (uint8_t) (uop->imm_data & 0xffu);
    uint8_t imm8      = (uint8_t) ((uop->imm_data >> 8) & 0xffu);

    if (dest_reg != src_reg_a) {
        if (dest_reg == src_reg_b) {
            host_x86_MOVAPS_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
            rhs = REG_XMM_TEMP;
        }
        host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg_a);
    }

    switch (op) {
        case SSE_BINOP_ADDPS:    codegen_mxcsr_use_sse(block); host_x86_ADDPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_SUBPS:    codegen_mxcsr_use_sse(block); host_x86_SUBPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MULPS:    codegen_mxcsr_use_sse(block); host_x86_MULPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_DIVPS:    codegen_mxcsr_use_sse(block); host_x86_DIVPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MINPS:    host_x86_MINPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MAXPS:    host_x86_MAXPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_ADDSS:    codegen_mxcsr_use_sse(block); host_x86_ADDSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_SUBSS:    codegen_mxcsr_use_sse(block); host_x86_SUBSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MULSS:    codegen_mxcsr_use_sse(block); host_x86_MULSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_DIVSS:    codegen_mxcsr_use_sse(block); host_x86_DIVSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MINSS:    host_x86_MINSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MAXSS:    host_x86_MAXSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_ANDPS:    host_x86_ANDPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_ANDNPS:   host_x86_ANDNPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_ORPS:     host_x86_ORPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_XORPS:    host_x86_XORPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MOVSS:    host_x86_MOVSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MOVHLPS:  host_x86_MOVHLPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_MOVLHPS:  host_x86_MOVLHPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_UNPCKLPS: host_x86_UNPCKLPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_UNPCKHPS: host_x86_UNPCKHPS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_SQRTSS:   codegen_mxcsr_use_sse(block); host_x86_SQRTSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_RSQRTSS:  host_x86_RSQRTSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_RCPSS:    host_x86_RCPSS_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_CMPPS:    host_x86_CMPPS_XREG_XREG(block, dest_reg, rhs, imm8 & 7u); break;
        case SSE_BINOP_CMPSS:    host_x86_CMPSS_XREG_XREG(block, dest_reg, rhs, imm8 & 7u); break;
        case SSE_BINOP_SHUFPS:   host_x86_SHUFPS_XREG_XREG(block, dest_reg, rhs, imm8); break;
        case SSE_BINOP_PMINUB:   host_x86_PMINUB_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PMAXUB:   host_x86_PMAXUB_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PAVGB:    host_x86_PAVGB_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PAVGW:    host_x86_PAVGW_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PMULHUW:  host_x86_PMULHUW_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PMINSW:   host_x86_PMINSW_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PMAXSW:   host_x86_PMAXSW_XREG_XREG(block, dest_reg, rhs); break;
        case SSE_BINOP_PSADBW:   host_x86_PSADBW_XREG_XREG(block, dest_reg, rhs); break;
        default:
            fatal("codegen_SSE_BINOP: unknown op %u\n", op);
    }
    return 0;
}

static int
codegen_SSE_UNOP(codeblock_t *block, uop_t *uop)
{
    int     dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int     src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    uint8_t op        = (uint8_t) (uop->imm_data & 0xffu);
    uint8_t imm8      = (uint8_t) ((uop->imm_data >> 8) & 0xffu);

    switch (op) {
        case SSE_UNOP_SQRTPS:  codegen_mxcsr_use_sse(block); host_x86_SQRTPS_XREG_XREG(block, dest_reg, src_reg_a); break;
        case SSE_UNOP_RSQRTPS: host_x86_RSQRTPS_XREG_XREG(block, dest_reg, src_reg_a); break;
        case SSE_UNOP_RCPPS:   host_x86_RCPPS_XREG_XREG(block, dest_reg, src_reg_a); break;
        case SSE_UNOP_PSHUFW:  host_x86_PSHUFLW_XREG_XREG(block, dest_reg, src_reg_a, imm8); break;
        default:
            fatal("codegen_SSE_UNOP: unknown op %u\n", op);
    }
    return 0;
}

static int
codegen_SSE_PACK64(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
    int hi        = src_reg_b;

    if (dest_reg != src_reg_a) {
        if (dest_reg == src_reg_b) {
            host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
            hi = REG_XMM_TEMP;
        }
        host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
    }
    host_x86_MOVLHPS_XREG_XREG(block, dest_reg, hi);
    return 0;
}

static int
codegen_SSE_LANE(codeblock_t *block, uop_t *uop)
{
    int     dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int     src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    uint8_t op        = (uint8_t) (uop->imm_data & 0xffu);
    uint8_t imm8      = (uint8_t) ((uop->imm_data >> 8) & 0xffu);

    switch (op) {
        case SSE_LANE_EXTRACT_LO64:
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_EXTRACT_HI64:
            host_x86_MOVHLPS_XREG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_INSERT_LO64: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            int rhs       = src_reg_b;
            if (dest_reg != src_reg_a) {
                if (dest_reg == src_reg_b) {
                    host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
                    rhs = REG_XMM_TEMP;
                }
                host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg_a);
            }
            host_x86_MOVSD_XREG_XREG(block, dest_reg, rhs);
            break;
        }
        case SSE_LANE_INSERT_HI64: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            int rhs       = src_reg_b;
            if (dest_reg != src_reg_a) {
                if (dest_reg == src_reg_b) {
                    host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
                    rhs = REG_XMM_TEMP;
                }
                host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg_a);
            }
            host_x86_MOVLHPS_XREG_XREG(block, dest_reg, rhs);
            break;
        }
        case SSE_LANE_LOAD_LO32_ZERO:
            host_x86_MOVD_XREG_REG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_EXTRACT_LO32:
            host_x86_MOVD_REG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_MOVMSKPS:
            host_x86_MOVMSKPS_REG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_CVTSI2SS: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            codegen_mxcsr_use_sse(block);
            if (dest_reg != src_reg_a)
                host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg_a);
            host_x86_CVTSI2SS_XREG_REG(block, dest_reg, src_reg_b);
            break;
        }
        case SSE_LANE_CVTSS2SI:
            codegen_mxcsr_use_sse(block);
            host_x86_CVTSS2SI_REG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_CVTTSS2SI:
            host_x86_CVTTSS2SI_REG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_COMISS:
        case SSE_LANE_UCOMISS: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            if (dest_reg != REG_EAX)
                host_x86_MOV64_REG_REG(block, REG_RCX, REG_RAX);
            host_x86_XOR32_REG_REG(block, REG_EAX, REG_EAX);
            if (op == SSE_LANE_COMISS)
                host_x86_COMISS_XREG_XREG(block, src_reg_a, src_reg_b);
            else
                host_x86_UCOMISS_XREG_XREG(block, src_reg_a, src_reg_b);
            host_x86_LAHF(block);
            host_x86_SHR32_IMM(block, REG_EAX, 8);
            host_x86_AND32_REG_IMM(block, REG_EAX, Z_FLAG | P_FLAG | C_FLAG);
            if (op == SSE_LANE_COMISS) {
                host_x86_TEST32_REG_IMM(block, REG_EAX, P_FLAG);
                uint8_t *no_nan = host_x86_JZ_short(block);
                host_x86_MOV32_REG_ABS(block, REG_ESI, &cpu_state.mxcsr);
                host_x86_OR32_REG_IMM(block, REG_ESI, MXCSR_IE);
                host_x86_MOV32_ABS_REG(block, &cpu_state.mxcsr, REG_ESI);
                *no_nan = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) no_nan) - 1;
            }
            if (dest_reg != REG_EAX) {
                host_x86_MOV32_REG_REG(block, dest_reg, REG_EAX);
                host_x86_MOV64_REG_REG(block, REG_RAX, REG_RCX);
            }
            break;
        }
        case SSE_LANE_PMOVMSKB:
            host_x86_PMOVMSKB_REG_XREG(block, dest_reg, src_reg_a);
            host_x86_AND32_REG_IMM(block, dest_reg, 0xff);
            break;
        case SSE_LANE_PEXTRW:
            host_x86_PEXTRW_REG_XREG(block, dest_reg, src_reg_a, imm8 & 3u);
            break;
        case SSE_LANE_PINSRW: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            if (dest_reg != src_reg_a)
                host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
            host_x86_PINSRW_XREG_REG(block, dest_reg, src_reg_b, imm8 & 3u);
            break;
        }
        case SSE_LANE_CVTPI2PS: {
            int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
            codegen_mxcsr_use_sse(block);
            host_x86_CVTDQ2PS_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
            if (dest_reg != src_reg_a)
                host_x86_MOVAPS_XREG_XREG(block, dest_reg, src_reg_a);
            host_x86_MOVSD_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
            break;
        }
        case SSE_LANE_CVTTPS2PI:
            host_x86_CVTTPS2DQ_XREG_XREG(block, dest_reg, src_reg_a);
            break;
        case SSE_LANE_CVTPS2PI:
            codegen_mxcsr_use_sse(block);
            host_x86_CVTPS2DQ_XREG_XREG(block, dest_reg, src_reg_a);
            break;
        default:
            fatal("codegen_SSE_LANE: unknown op %u\n", op);
    }
    return 0;
}

static int
codegen_ADD_CYCLES_COLD(codeblock_t *block, uop_t *uop)
{
    if ((int) uop->imm_data)
        codegen_exit_add(block, (int) uop->imm_data);
    return 0;
}

static int
codegen_OR(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    /*dest == src_b: moving src_a into dest first would clobber src_b; the
      operation commutes, so take the sources the other way round*/
    if ((dest_reg == src_reg_b) && (dest_reg != src_reg_a)) {
        int t     = src_reg_a;
        src_reg_a = src_reg_b;
        src_reg_b = t;
    }

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_POR_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
        host_x86_OR32_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg_a);
        host_x86_OR16_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg_a);
        host_x86_OR8_REG_REG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("OR %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_OR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        host_x86_OR32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        host_x86_OR16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        host_x86_OR8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("OR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PACKSSWB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKSSWB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKSSWB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PACKSSDW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKSSDW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKSSDW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PACKUSWB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKUSWB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKUSWB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PADDB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDUSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDUSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDUSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDUSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDUSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDUSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PCMPEQB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPEQW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPEQD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PF2ID(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_LDMXCSR(block, &cpu_state.trunc_fp_control);
        host_x86_CVTPS2DQ_XREG_XREG(block, dest_reg, src_reg_a);
        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
        /* AMD 21928 PF2ID, Table 5: positive overflow (>= 2^31) saturates to
           0x7FFFFFFF. CVTPS2DQ yields 0x80000000 (sign=1) from a non-negative
           source (sign=0); flip all bits in those lanes (0x80000000 -> 0x7FFFFFFF). */
        host_x86_PANDN_XREG_XREG(block, REG_XMM_TEMP, dest_reg);
        host_x86_PSRAD_XREG_IMM(block, REG_XMM_TEMP, 31);
        host_x86_PXOR_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PF2ID %02x %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_ADDPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPEQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_EQ);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPEQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPGE(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_NLT);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPGE %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPGT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_NLE);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPGT %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMAX(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        /*MAXPS returns its second operand on a tie or a NaN; the interpreter
          keeps the destination unless the source is greater, which is MAXPS
          with the operands the other way round*/
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MAXPS_XREG_XREG(block, REG_XMM_TEMP, dest_reg);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMAX %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMIN(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        /*As PFMAX: the destination unless the source is smaller*/
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MINPS_XREG_XREG(block, REG_XMM_TEMP, dest_reg);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMIN %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_MULPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFRCP(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        /*TODO: This could be improved (use RCPSS + iteration)*/
        host_x86_MOV32_REG_IMM(block, REG_ECX, 1);
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_CVTSI2SS_XREG_REG(block, dest_reg, REG_ECX);
        host_x86_DIVSS_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        host_x86_UNPCKLPS_XREG_XREG(block, dest_reg, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFRCP %02x %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFRSQRT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        /*1.0 / sqrt(x) in double precision, rounded to single once, as the
          interpreter does it; in single precision it rounds twice*/
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_SQRTSD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_MOV32_REG_IMM(block, REG_ECX, 1);
        host_x86_CVTSI2SD_XREG_REG(block, dest_reg, REG_ECX);
        host_x86_DIVSD_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        host_x86_CVTSD2SS_XREG_XREG(block, dest_reg, dest_reg);
        host_x86_UNPCKLPS_XREG_XREG(block, dest_reg, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFRSQRT %02x %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFSUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_SUBPS_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_SUBPS_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFSUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PI2FD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        host_x86_CVTDQ2PS_XREG_XREG(block, dest_reg, src_reg_a);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PI2FD %02x %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PMADDWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMADDWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULHW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PMULHW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMULHW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULHW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PMULLW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMULLW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULLW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PSLLW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSLLD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSLLQ_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLQ_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLQ_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRAW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRAD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRLW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRLD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRLQ_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLQ_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLQ_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PSUBB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBUSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBUSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBUSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBUSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBUSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBUSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PUNPCKHBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKHWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHWD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKHDQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHDQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHDQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLWD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLDQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLDQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLDQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_ROL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL32_CL(block, dest_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL16_CL(block, dest_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL8_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROL %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROL_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL32_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL16_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL8_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROL_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR32_CL(block, dest_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR16_CL(block, dest_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR8_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR32_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR16_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR8_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_SAR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR32_CL(block, dest_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR16_CL(block, dest_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR8_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SAR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SAR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR32_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR16_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR8_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SAR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHIFT_CL_FLAGS(codeblock_t *block, uop_t *uop)
{
    int      old_reg = HOST_REG_GET(uop->src_reg_a_real);
    int      new_reg = HOST_REG_GET(uop->src_reg_b_real);
    int      cnt_reg = HOST_REG_GET(uop->src_reg_c_real);
    uint8_t *j_zero;

    codegen_alloc(block, 48);
    host_x86_TEST32_REG(block, cnt_reg, cnt_reg);
    j_zero = host_x86_JZ_short(block);
    host_x86_MOV32_ABS_REG(block, &cpu_state.flags_op1, old_reg);
    host_x86_MOV32_ABS_REG(block, &cpu_state.flags_res, new_reg);
    host_x86_MOV32_ABS_REG(block, &cpu_state.flags_op2, cnt_reg);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.flags_op, uop->imm_data);
    *j_zero = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) j_zero + 1));
    return 0;
}

static int
codegen_ADD_DF_STEP(codeblock_t *block, uop_t *uop)
{
    int      dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int      src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int      flags_reg = HOST_REG_GET(uop->src_reg_b_real);
    int      dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    uint32_t step      = uop->imm_data;

    host_x86_LEA_REG_IMM(block, REG_ESI, src_reg, step);
    host_x86_LEA_REG_IMM(block, REG_EDI, src_reg, (uint32_t) (-(int32_t) step));
    host_x86_TEST32_REG_IMM(block, flags_reg, D_FLAG);
    host_x86_CMOVNZ32_REG_REG(block, REG_ESI, REG_EDI);
    if (REG_IS_L(dest_size))
        host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);
    else if (REG_IS_W(dest_size))
        host_x86_MOV16_REG_REG(block, dest_reg, REG_ESI);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ADD_DF_STEP %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}

static int
codegen_SHL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL32_CL(block, dest_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL16_CL(block, dest_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL8_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHL %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHL_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL32_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL16_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL8_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHL_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR32_CL(block, dest_reg);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR16_CL(block, dest_reg);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR8_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR32_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR16_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR8_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

/*The emitters address cpu_state, wherever it is, relative to RBP, and fail
  on a pointer they cannot reach*/
static int
codegen_STORE_PTR_IMM(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV32_ABS_IMM(block, uop->p, uop->imm_data);
    return 0;
}
static int
codegen_STORE_PTR_IMM_8(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV8_ABS_IMM(block, uop->p, uop->imm_data);
    return 0;
}

static int
codegen_SUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    /*dest == src_b: moving src_a into dest first would clobber src_b, so
      src_b goes to the scratch register first*/
    if ((dest_reg == src_reg_b) && (dest_reg != src_reg_a)) {
        if (REG_IS_L(src_size_b))
            host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_b);
        else if (REG_IS_W(src_size_b))
            host_x86_MOV16_REG_REG(block, REG_ECX, src_reg_b);
        else
            host_x86_MOV8_REG_REG(block, REG_ECX, src_reg_b);
        src_reg_b = REG_ECX;
    }

    if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
        host_x86_SUB32_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg_a);
        host_x86_SUB16_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg_a);
        host_x86_SUB8_REG_REG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_SUB_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_LEA_REG_IMM(block, dest_reg, src_reg, (uint32_t) (-(int32_t) uop->imm_data));
        else if (uop->imm_data != 0)
            host_x86_SUB32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg);
        host_x86_SUB16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg);
        host_x86_SUB8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SUB_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_TEST_JNS_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_TEST32_REG(block, src_reg, src_reg);
    } else if (REG_IS_W(src_size)) {
        host_x86_TEST16_REG(block, src_reg, src_reg);
    } else if (REG_IS_B(src_size)) {
        host_x86_TEST8_REG(block, src_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JNS_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNS_long(block);

    return 0;
}
static int
codegen_TEST_JS_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_TEST32_REG(block, src_reg, src_reg);
    } else if (REG_IS_W(src_size)) {
        host_x86_TEST16_REG(block, src_reg, src_reg);
    } else if (REG_IS_B(src_size)) {
        host_x86_TEST8_REG(block, src_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JS_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JS_long(block);

    return 0;
}
static int
codegen_TEST_JP_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_B(src_size))
        host_x86_TEST8_REG(block, src_reg, src_reg);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JP_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JP_long(block);

    return 0;
}
static int
codegen_TEST_JNP_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_B(src_size))
        host_x86_TEST8_REG(block, src_reg, src_reg);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JNP_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNP_long(block);

    return 0;
}

/*The condition goes through CL, which the allocator never hands out, so the
  destination can be any host register*/
static int
codegen_CMP_SET(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        host_x86_CMP16_REG_REG(block, src_reg_a, src_reg_b);
    } else if (REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        host_x86_CMP8_REG_REG(block, src_reg_a, src_reg_b);
    } else
        fatal("CMP_SET %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
    if (!REG_IS_L(dest_size))
        fatal("CMP_SET dest %02x\n", uop->dest_reg_a_real);

    host_x86_SETcc_REG(block, uop->imm_data, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_TEST_SET(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_TEST32_REG(block, src_reg, src_reg);
    } else if (REG_IS_W(src_size)) {
        host_x86_TEST16_REG(block, src_reg, src_reg);
    } else if (REG_IS_B(src_size)) {
        host_x86_TEST8_REG(block, src_reg, src_reg);
    } else
        fatal("TEST_SET %02x\n", uop->src_reg_a_real);
    if (!REG_IS_L(dest_size))
        fatal("TEST_SET dest %02x\n", uop->dest_reg_a_real);

    host_x86_SETcc_REG(block, uop->imm_data, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_BSWAP(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size))
        fatal("BSWAP %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);

    if (dest_reg != src_reg)
        host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
    host_x86_BSWAP32_REG(block, dest_reg);

    return 0;
}
static int
codegen_IMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("IMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);

    if (dest_reg == src_reg_a)
        host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_b);
    else if (dest_reg == src_reg_b)
        host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_a);
    else {
        host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
        host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_b);
    }

    return 0;
}
static int
codegen_IMUL_OV(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("IMUL_OV %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);

    /*The product is thrown away; OF says whether it fit*/
    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_a);
    host_x86_IMUL32_REG_REG(block, REG_ECX, src_reg_b);
    host_x86_SETcc_REG(block, UOP_CC_O, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_MUL_HI_common(codeblock_t *block, uop_t *uop, int is_signed)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("MUL_HI %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);

    /*Both operands widened to 64 bits in RCX and RSI, which the allocator
      never hands out; the low 64 bits of that product are the whole product*/
    if (is_signed) {
        host_x86_MOVSXD_REG_REG(block, REG_RCX, src_reg_a);
        host_x86_MOVSXD_REG_REG(block, REG_RSI, src_reg_b);
    } else {
        host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_a);
        host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_b);
    }
    host_x86_IMUL64_REG_REG(block, REG_RCX, REG_RSI);
    host_x86_SHR64_IMM(block, REG_RCX, 32);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_MUL_HI(codeblock_t *block, uop_t *uop)
{
    return codegen_MUL_HI_common(block, uop, 0);
}
static int
codegen_IMUL_HI(codeblock_t *block, uop_t *uop)
{
    return codegen_MUL_HI_common(block, uop, 1);
}
static int
codegen_BS_common(codeblock_t *block, uop_t *uop, int reverse)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("BSF/BSR %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);

    /*The scan's result when the source is zero is not relied on: the old
      value is kept unless ZF says a bit was found*/
    if (reverse)
        host_x86_BSR32_REG_REG(block, REG_ESI, src_reg_a);
    else
        host_x86_BSF32_REG_REG(block, REG_ESI, src_reg_a);
    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_b);
    host_x86_CMOVNZ32_REG_REG(block, REG_ECX, REG_ESI);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);

    return 0;
}
static int
codegen_BSF(codeblock_t *block, uop_t *uop)
{
    return codegen_BS_common(block, uop, 0);
}
static int
codegen_BSR(codeblock_t *block, uop_t *uop)
{
    return codegen_BS_common(block, uop, 1);
}

static int
codegen_DIV32(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real); /* low32 (EAX) */
    int src_reg_b = HOST_REG_GET(uop->src_reg_b_real); /* high32 (EDX) */
    int src_reg_c = HOST_REG_GET(uop->src_reg_c_real); /* divisor */
#    ifdef RECOMPILER_DEBUG
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    int src_size_c = IREG_GET_SIZE(uop->src_reg_c_real);
    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b) || !REG_IS_L(src_size_c))
        fatal("DIV32 %02x %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif

    /* Unsigned (EDX >= divisor) catches both divisor == 0 and quotient >= 2^32
       in one compare, before any host register is modified so lazy-writeback
       on #DE sees exact pre-instruction state. */
    host_x86_CMP32_REG_REG(block, src_reg_b, src_reg_c);
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JNB_long, host_x86_JB_long);

    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_c);
    host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_a);
    host_x86_MOV32_REG_REG(block, REG_EDI, src_reg_b);
    host_x86_MOV64_REG_REG(block, REG_R8, REG_RAX);
    host_x86_MOV64_REG_REG(block, REG_R9, REG_RDX);
    host_x86_MOV32_REG_REG(block, REG_EAX, REG_ESI);
    host_x86_MOV32_REG_REG(block, REG_EDX, REG_EDI);
    host_x86_DIV32_REG(block, REG_ECX);
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EAX);
    host_x86_MOV64_REG_REG(block, REG_RAX, REG_R8);
    host_x86_MOV64_REG_REG(block, REG_RDX, REG_R9);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);

    return 0;
}

static int
codegen_IDIV32(codeblock_t *block, uop_t *uop)
{
    int       dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int       src_reg_a = HOST_REG_GET(uop->src_reg_a_real); /* low32 (EAX) */
    int       src_reg_b = HOST_REG_GET(uop->src_reg_b_real); /* high32 (EDX) */
    int       src_reg_c = HOST_REG_GET(uop->src_reg_c_real); /* divisor */
    uint32_t *j_zero;
    uint32_t *j_neg1;
    uint32_t *j_done;
    uint32_t *j_neg1_done;
#    ifdef RECOMPILER_DEBUG
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    int src_size_c = IREG_GET_SIZE(uop->src_reg_c_real);
    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b) || !REG_IS_L(src_size_c))
        fatal("IDIV32 %02x %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif

    /* Widen divisor to int64 in RCX and build 64-bit dividend in RSI.
       All allocated host regs (including RAX/RDX/dest_reg) remain untouched
       at the #DE exit branch below. */
    host_x86_MOVSXD_REG_REG(block, REG_RCX, src_reg_c);
    host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_b);
    host_x86_SHL64_IMM(block, REG_RSI, 32);
    host_x86_MOV32_REG_REG(block, REG_EDI, src_reg_a);
    host_x86_OR64_REG_REG(block, REG_RSI, REG_RDI);

    host_x86_TEST64_REG(block, REG_RCX, REG_RCX);
    j_zero = host_x86_JZ_long(block);
    host_x86_CMP64_REG_IMM(block, REG_RCX, (uint32_t) -1);
    j_neg1 = host_x86_JZ_long(block);

    /* General path (divisor != 0 && divisor != -1): host 64-bit IDIV cannot trap. */
    host_x86_MOV64_REG_REG(block, REG_R8, REG_RAX);
    host_x86_MOV64_REG_REG(block, REG_R9, REG_RDX);
    host_x86_MOV64_REG_REG(block, REG_RAX, REG_RSI);
    host_x86_CQO(block);
    host_x86_IDIV64_REG(block, REG_RCX);
    host_x86_MOV64_REG_REG(block, REG_RSI, REG_RAX);
    host_x86_MOV64_REG_REG(block, REG_RAX, REG_R8);
    host_x86_MOV64_REG_REG(block, REG_RDX, REG_R9);
    j_done = host_x86_JMP_long(block);

    /* divisor == -1: NEG64 wraps INT64_MIN to INT64_MIN, caught by range check. */
    jump_here(j_neg1);
    host_x86_NEG64_REG(block, REG_RSI);
    j_neg1_done = host_x86_JMP_long(block);

    /* divisor == 0: force RSI = (1ULL << 32) so MOVSXD(ESI) != RSI triggers #DE. */
    jump_here(j_zero);
    host_x86_MOV32_REG_IMM(block, REG_ESI, 1);
    host_x86_SHL64_IMM(block, REG_RSI, 32);

    /* Check that 64-bit quotient in RSI fits in signed 32-bit int32_t. */
    jump_here(j_done);
    jump_here(j_neg1_done);
    host_x86_MOVSXD_REG_REG(block, REG_RDI, REG_ESI);
    host_x86_CMP64_REG_REG(block, REG_RSI, REG_RDI);
    codegen_exit_Jcc(block, uop, uop->p, host_x86_JNZ_long, host_x86_JZ_long);

    host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);

    return 0;
}

static int
codegen_XOR(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    /*dest == src_b: moving src_a into dest first would clobber src_b; the
      operation commutes, so take the sources the other way round*/
    if ((dest_reg == src_reg_b) && (dest_reg != src_reg_a)) {
        int t     = src_reg_a;
        src_reg_a = src_reg_b;
        src_reg_b = t;
    }

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PXOR_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
        host_x86_XOR32_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size_a) && REG_IS_W(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV16_REG_REG(block, dest_reg, src_reg_a);
        host_x86_XOR16_REG_REG(block, dest_reg, src_reg_b);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size_a) && REG_IS_B(src_size_b)) {
        if (dest_reg != src_reg_a)
            host_x86_MOV8_REG_REG(block, dest_reg, src_reg_a);
        host_x86_XOR8_REG_REG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("XOR %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_XOR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        host_x86_XOR32_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_W(dest_size) && REG_IS_W(src_size)) {
        host_x86_XOR16_REG_IMM(block, dest_reg, uop->imm_data);
    } else if (REG_IS_B(dest_size) && REG_IS_B(src_size)) {
        host_x86_XOR8_REG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("XOR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

const uOpFn uop_handlers[UOP_MAX] = {
    [UOP_CALL_FUNC & UOP_MASK] = codegen_CALL_FUNC,
    [UOP_CALL_FUNC_ORDERED &
        UOP_MASK]
    = codegen_CALL_FUNC_ORDERED,
    [UOP_CALL_FUNC_RESULT_ORDERED &
        UOP_MASK]
    = codegen_CALL_FUNC_RESULT_ORDERED,
    [UOP_CALL_REP_STRING &
        UOP_MASK]
    = codegen_CALL_REP_STRING,
    [UOP_SMI_EXIT_IMM &
        UOP_MASK]
    = codegen_SMI_EXIT_IMM,
    [UOP_SMI_EXIT &
        UOP_MASK]
    = codegen_SMI_EXIT_IMM,
    [UOP_CALL_FUNC_RESULT &
        UOP_MASK]
    = codegen_CALL_FUNC_RESULT,
    [UOP_CALL_INSTRUCTION_FUNC &
        UOP_MASK]
    = codegen_CALL_INSTRUCTION_FUNC,

    [UOP_JMP &
        UOP_MASK]
    = codegen_JMP,
    [UOP_JMP_DEST &
        UOP_MASK]
    = codegen_JMP_DEST,

    [UOP_LOAD_SEG &
        UOP_MASK]
    = codegen_LOAD_SEG,

    [UOP_LOAD_FUNC_ARG_0 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG0,
    [UOP_LOAD_FUNC_ARG_1 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG1,
    [UOP_LOAD_FUNC_ARG_2 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG2,
    [UOP_LOAD_FUNC_ARG_3 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG3,

    [UOP_LOAD_FUNC_ARG_0_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG0_IMM,
    [UOP_LOAD_FUNC_ARG_1_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG1_IMM,
    [UOP_LOAD_FUNC_ARG_2_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG2_IMM,
    [UOP_LOAD_FUNC_ARG_3_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG3_IMM,

    [UOP_STORE_P_IMM &
        UOP_MASK]
    = codegen_STORE_PTR_IMM,
    [UOP_STORE_P_IMM_8 &
        UOP_MASK]
    = codegen_STORE_PTR_IMM_8,
    [UOP_ADD_CYCLES_COLD &
        UOP_MASK]
    = codegen_ADD_CYCLES_COLD,

    [UOP_MEM_LOAD_ABS &
        UOP_MASK]
    = codegen_MEM_LOAD_ABS,
    [UOP_MEM_LOAD_REG &
        UOP_MASK]
    = codegen_MEM_LOAD_REG,
    [UOP_MEM_LOAD_REG_EA &
        UOP_MASK]
    = codegen_MEM_LOAD_REG_EA,
    [UOP_MEM_LOAD_SINGLE &
        UOP_MASK]
    = codegen_MEM_LOAD_SINGLE,
    [UOP_MEM_LOAD_DOUBLE &
        UOP_MASK]
    = codegen_MEM_LOAD_DOUBLE,

    [UOP_MEM_STORE_ABS &
        UOP_MASK]
    = codegen_MEM_STORE_ABS,
    [UOP_MEM_STORE_REG &
        UOP_MASK]
    = codegen_MEM_STORE_REG,
    [UOP_MEM_STORE_IMM_8 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_8,
    [UOP_MEM_STORE_IMM_16 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_16,
    [UOP_MEM_STORE_IMM_32 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_32,
    [UOP_MEM_STORE_SINGLE &
        UOP_MASK]
    = codegen_MEM_STORE_SINGLE,
    [UOP_MEM_STORE_DOUBLE &
        UOP_MASK]
    = codegen_MEM_STORE_DOUBLE,

    [UOP_MOV &
        UOP_MASK]
    = codegen_MOV,
    [UOP_MOV_PTR &
        UOP_MASK]
    = codegen_MOV_PTR,
    [UOP_MOV_IMM &
        UOP_MASK]
    = codegen_MOV_IMM,
    [UOP_MOVSX &
        UOP_MASK]
    = codegen_MOVSX,
    [UOP_MOVZX &
        UOP_MASK]
    = codegen_MOVZX,
    [UOP_MOV_DOUBLE_INT &
        UOP_MASK]
    = codegen_MOV_DOUBLE_INT,
    [UOP_MOV_INT_DOUBLE &
        UOP_MASK]
    = codegen_MOV_INT_DOUBLE,
    [UOP_MOV_INT_DOUBLE_64 &
        UOP_MASK]
    = codegen_MOV_INT_DOUBLE_64,
    [UOP_MOV_REG_PTR &
        UOP_MASK]
    = codegen_MOV_REG_PTR,
    [UOP_LOAD_PTR_IDX & UOP_MASK]  = codegen_LOAD_PTR_IDX,
    [UOP_STORE_PTR_IDX & UOP_MASK] = codegen_STORE_PTR_IDX,
    [UOP_STORE_PTR_REG & UOP_MASK] = codegen_STORE_PTR_REG,
    [UOP_MOVZX_REG_PTR_8 &
        UOP_MASK]
    = codegen_MOVZX_REG_PTR_8,
    [UOP_MOVZX_REG_PTR_16 &
        UOP_MASK]
    = codegen_MOVZX_REG_PTR_16,

    [UOP_ADD &
        UOP_MASK]
    = codegen_ADD,
    [UOP_ADD_IMM &
        UOP_MASK]
    = codegen_ADD_IMM,
    [UOP_ADD_LSHIFT &
        UOP_MASK]
    = codegen_ADD_LSHIFT,
    [UOP_AND &
        UOP_MASK]
    = codegen_AND,
    [UOP_ANDN &
        UOP_MASK]
    = codegen_ANDN,
    [UOP_AND_IMM &
        UOP_MASK]
    = codegen_AND_IMM,
    [UOP_OR &
        UOP_MASK]
    = codegen_OR,
    [UOP_OR_IMM &
        UOP_MASK]
    = codegen_OR_IMM,
    [UOP_SUB &
        UOP_MASK]
    = codegen_SUB,
    [UOP_SUB_IMM &
        UOP_MASK]
    = codegen_SUB_IMM,
    [UOP_XOR &
        UOP_MASK]
    = codegen_XOR,
    [UOP_XOR_IMM &
        UOP_MASK]
    = codegen_XOR_IMM,

    [UOP_SAR &
        UOP_MASK]
    = codegen_SAR,
    [UOP_SAR_IMM &
        UOP_MASK]
    = codegen_SAR_IMM,
    [UOP_SHL &
        UOP_MASK]
    = codegen_SHL,
    [UOP_SHL_IMM &
        UOP_MASK]
    = codegen_SHL_IMM,
    [UOP_SHR &
        UOP_MASK]
    = codegen_SHR,
    [UOP_SHR_IMM &
        UOP_MASK]
    = codegen_SHR_IMM,
    [UOP_ROL &
        UOP_MASK]
    = codegen_ROL,
    [UOP_ROL_IMM &
        UOP_MASK]
    = codegen_ROL_IMM,
    [UOP_ROR &
        UOP_MASK]
    = codegen_ROR,
    [UOP_ROR_IMM &
        UOP_MASK]
    = codegen_ROR_IMM,

    [UOP_CMP_IMM_JZ &
        UOP_MASK]
    = codegen_CMP_IMM_JZ,

    [UOP_CMP_JB &
        UOP_MASK]
    = codegen_CMP_JB,
    [UOP_CMP_JNBE &
        UOP_MASK]
    = codegen_CMP_JNBE,
    [UOP_FCMP_JWITHIN_DEST &
        UOP_MASK]
    = codegen_FCMP_JWITHIN_DEST,
    [UOP_FCMP_JWITHIN_DEST_COLD &
        UOP_MASK]
    = codegen_FCMP_JWITHIN_DEST,
    [UOP_CMP_JNWITHIN &
        UOP_MASK]
    = codegen_CMP_JNWITHIN,
    [UOP_CMN_IMM_JC &
        UOP_MASK]
    = codegen_CMN_IMM_JC,
    [UOP_CMP_JNWITHIN_TOP &
        UOP_MASK]
    = codegen_CMP_JNWITHIN_TOP,

    [UOP_CMP_JNB_DEST &
        UOP_MASK]
    = codegen_CMP_JNB_DEST,
    [UOP_CMP_JNBE_DEST &
        UOP_MASK]
    = codegen_CMP_JNBE_DEST,
    [UOP_CMP_JNL_DEST &
        UOP_MASK]
    = codegen_CMP_JNL_DEST,
    [UOP_CMP_JNLE_DEST &
        UOP_MASK]
    = codegen_CMP_JNLE_DEST,
    [UOP_CMP_JNO_DEST &
        UOP_MASK]
    = codegen_CMP_JNO_DEST,
    [UOP_CMP_JNZ_DEST &
        UOP_MASK]
    = codegen_CMP_JNZ_DEST,
    [UOP_CMP_JB_DEST &
        UOP_MASK]
    = codegen_CMP_JB_DEST,
    [UOP_CMP_JBE_DEST &
        UOP_MASK]
    = codegen_CMP_JBE_DEST,
    [UOP_CMP_JL_DEST &
        UOP_MASK]
    = codegen_CMP_JL_DEST,
    [UOP_CMP_JLE_DEST &
        UOP_MASK]
    = codegen_CMP_JLE_DEST,
    [UOP_CMP_JO_DEST &
        UOP_MASK]
    = codegen_CMP_JO_DEST,
    [UOP_CMP_JZ_DEST &
        UOP_MASK]
    = codegen_CMP_JZ_DEST,

    [UOP_CMP_IMM_JNZ_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JNZ_DEST,
    [UOP_CMP_IMM_JZ_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JZ_DEST,
    [UOP_CMP_IMM_JZ_DEST_COLD &
        UOP_MASK]
    = codegen_CMP_IMM_JZ_DEST,
    [UOP_CMP_IMM_JNZ_DEST_COLD &
        UOP_MASK]
    = codegen_CMP_IMM_JNZ_DEST,
    [UOP_TEST_IMM_JZ_DEST_COLD &
        UOP_MASK]
    = codegen_TEST_IMM_JZ_DEST,
    [UOP_TEST_IMM_JNZ_DEST_COLD &
        UOP_MASK]
    = codegen_TEST_IMM_JNZ_DEST,
    [UOP_TEST_JZ_DEST_COLD &
        UOP_MASK]
    = codegen_TEST_JZ_DEST,
    [UOP_TEST_JNZ_DEST_COLD &
        UOP_MASK]
    = codegen_TEST_JNZ_DEST,
    [UOP_CMP_IMM_JCC_DEST_COLD &
        UOP_MASK]
    = codegen_CMP_IMM_JCC_DEST,

    [UOP_TEST_JNS_DEST &
        UOP_MASK]
    = codegen_TEST_JNS_DEST,
    [UOP_TEST_JS_DEST &
        UOP_MASK]
    = codegen_TEST_JS_DEST,
    [UOP_TEST_JP_DEST &
        UOP_MASK]
    = codegen_TEST_JP_DEST,
    [UOP_TEST_JNP_DEST &
        UOP_MASK]
    = codegen_TEST_JNP_DEST,
    [UOP_CMP_SET &
        UOP_MASK]
    = codegen_CMP_SET,
    [UOP_TEST_SET &
        UOP_MASK]
    = codegen_TEST_SET,
    [UOP_BSWAP &
        UOP_MASK]
    = codegen_BSWAP,
    [UOP_IMUL &
        UOP_MASK]
    = codegen_IMUL,
    [UOP_IMUL_OV &
        UOP_MASK]
    = codegen_IMUL_OV,
    [UOP_MUL_HI &
        UOP_MASK]
    = codegen_MUL_HI,
    [UOP_IMUL_HI &
        UOP_MASK]
    = codegen_IMUL_HI,
    [UOP_BSF &
        UOP_MASK]
    = codegen_BSF,
    [UOP_BSR &
        UOP_MASK]
    = codegen_BSR,
    [UOP_DIV32 &
        UOP_MASK]
    = codegen_DIV32,
    [UOP_IDIV32 &
        UOP_MASK]
    = codegen_IDIV32,

    [UOP_FP_ENTER &
        UOP_MASK]
    = codegen_FP_ENTER,
    [UOP_FP_ENTER_ORDERED &
        UOP_MASK]
    = codegen_FP_ENTER,
    [UOP_FP_CONTROL_SET &
        UOP_MASK]
    = codegen_FP_CONTROL_SET,
    [UOP_MMX_ENTER &
        UOP_MASK]
    = codegen_MMX_ENTER,
    [UOP_EMMS &
        UOP_MASK]
    = codegen_EMMS,

    [UOP_FADD &
        UOP_MASK]
    = codegen_FADD,
    [UOP_FADD_RC_S &
        UOP_MASK]
    = codegen_FADD_RC_S,
    [UOP_FCOM &
        UOP_MASK]
    = codegen_FCOM,
    [UOP_FCOM_SIGNED_ZERO &
        UOP_MASK]
    = codegen_FCOM_SIGNED_ZERO,
    [UOP_FCOM_CHKCOP &
        UOP_MASK]
    = codegen_FCOM_CHKCOP,
    [UOP_FDIV &
        UOP_MASK]
    = codegen_FDIV,
    [UOP_FDIV_JSLOW_DEST &
        UOP_MASK]
    = codegen_FDIV_JSLOW_DEST,
    [UOP_FDIV_FLAGS_JSLOW_DEST &
        UOP_MASK]
    = codegen_FDIV_FLAGS_JSLOW_DEST,
    [UOP_FMUL &
        UOP_MASK]
    = codegen_FMUL,
    [UOP_FSUB &
        UOP_MASK]
    = codegen_FSUB,

    [UOP_FABS &
        UOP_MASK]
    = codegen_FABS,
    [UOP_FCHS &
        UOP_MASK]
    = codegen_FCHS,
    [UOP_FSQRT &
        UOP_MASK]
    = codegen_FSQRT,
    [UOP_FRNDINT &
        UOP_MASK]
    = codegen_FRNDINT,
    [UOP_FPU_CALL &
        UOP_MASK]
    = codegen_FPU_CALL,
    [UOP_FROUND_S &
        UOP_MASK]
    = codegen_FROUND_S,
    [UOP_FTST &
        UOP_MASK]
    = codegen_FTST,

    [UOP_PACKSSWB &
        UOP_MASK]
    = codegen_PACKSSWB,
    [UOP_PACKSSDW &
        UOP_MASK]
    = codegen_PACKSSDW,
    [UOP_PACKUSWB &
        UOP_MASK]
    = codegen_PACKUSWB,

    [UOP_PADDB &
        UOP_MASK]
    = codegen_PADDB,
    [UOP_PADDW &
        UOP_MASK]
    = codegen_PADDW,
    [UOP_PADDD &
        UOP_MASK]
    = codegen_PADDD,
    [UOP_PADDSB &
        UOP_MASK]
    = codegen_PADDSB,
    [UOP_PADDSW &
        UOP_MASK]
    = codegen_PADDSW,
    [UOP_PADDUSB &
        UOP_MASK]
    = codegen_PADDUSB,
    [UOP_PADDUSW &
        UOP_MASK]
    = codegen_PADDUSW,

    [UOP_PCMPEQB &
        UOP_MASK]
    = codegen_PCMPEQB,
    [UOP_PCMPEQW &
        UOP_MASK]
    = codegen_PCMPEQW,
    [UOP_PCMPEQD &
        UOP_MASK]
    = codegen_PCMPEQD,
    [UOP_PCMPGTB &
        UOP_MASK]
    = codegen_PCMPGTB,
    [UOP_PCMPGTW &
        UOP_MASK]
    = codegen_PCMPGTW,
    [UOP_PCMPGTD &
        UOP_MASK]
    = codegen_PCMPGTD,

    [UOP_PF2ID &
        UOP_MASK]
    = codegen_PF2ID,
    [UOP_PFADD &
        UOP_MASK]
    = codegen_PFADD,
    [UOP_PFCMPEQ &
        UOP_MASK]
    = codegen_PFCMPEQ,
    [UOP_PFCMPGE &
        UOP_MASK]
    = codegen_PFCMPGE,
    [UOP_PFCMPGT &
        UOP_MASK]
    = codegen_PFCMPGT,
    [UOP_PFMAX &
        UOP_MASK]
    = codegen_PFMAX,
    [UOP_PFMIN &
        UOP_MASK]
    = codegen_PFMIN,
    [UOP_PFMUL &
        UOP_MASK]
    = codegen_PFMUL,
    [UOP_PFRCP &
        UOP_MASK]
    = codegen_PFRCP,
    [UOP_PFRSQRT &
        UOP_MASK]
    = codegen_PFRSQRT,
    [UOP_PFSUB &
        UOP_MASK]
    = codegen_PFSUB,
    [UOP_PI2FD &
        UOP_MASK]
    = codegen_PI2FD,

    [UOP_PMADDWD &
        UOP_MASK]
    = codegen_PMADDWD,
    [UOP_PMULHW &
        UOP_MASK]
    = codegen_PMULHW,
    [UOP_PMULLW &
        UOP_MASK]
    = codegen_PMULLW,

    [UOP_PSLLW_IMM &
        UOP_MASK]
    = codegen_PSLLW_IMM,
    [UOP_PSLLD_IMM &
        UOP_MASK]
    = codegen_PSLLD_IMM,
    [UOP_PSLLQ_IMM &
        UOP_MASK]
    = codegen_PSLLQ_IMM,
    [UOP_PSRAW_IMM &
        UOP_MASK]
    = codegen_PSRAW_IMM,
    [UOP_PSRAD_IMM &
        UOP_MASK]
    = codegen_PSRAD_IMM,
    [UOP_PSRLW_IMM &
        UOP_MASK]
    = codegen_PSRLW_IMM,
    [UOP_PSRLD_IMM &
        UOP_MASK]
    = codegen_PSRLD_IMM,
    [UOP_PSRLQ_IMM &
        UOP_MASK]
    = codegen_PSRLQ_IMM,

    [UOP_PSUBB &
        UOP_MASK]
    = codegen_PSUBB,
    [UOP_PSUBW &
        UOP_MASK]
    = codegen_PSUBW,
    [UOP_PSUBD &
        UOP_MASK]
    = codegen_PSUBD,
    [UOP_PSUBSB &
        UOP_MASK]
    = codegen_PSUBSB,
    [UOP_PSUBSW &
        UOP_MASK]
    = codegen_PSUBSW,
    [UOP_PSUBUSB &
        UOP_MASK]
    = codegen_PSUBUSB,
    [UOP_PSUBUSW &
        UOP_MASK]
    = codegen_PSUBUSW,

    [UOP_PUNPCKHBW &
        UOP_MASK]
    = codegen_PUNPCKHBW,
    [UOP_PUNPCKHWD &
        UOP_MASK]
    = codegen_PUNPCKHWD,
    [UOP_PUNPCKHDQ &
        UOP_MASK]
    = codegen_PUNPCKHDQ,
    [UOP_PUNPCKLBW &
        UOP_MASK]
    = codegen_PUNPCKLBW,
    [UOP_PUNPCKLWD &
        UOP_MASK]
    = codegen_PUNPCKLWD,
    [UOP_PUNPCKLDQ &
        UOP_MASK]
    = codegen_PUNPCKLDQ,

    [UOP_NOP_BARRIER &
        UOP_MASK]
    = codegen_NOP,

    [UOP_SSE_ENTER &
        UOP_MASK]
    = codegen_SSE_ENTER,
    [UOP_SSE_BINOP &
        UOP_MASK]
    = codegen_SSE_BINOP,
    [UOP_SSE_UNOP &
        UOP_MASK]
    = codegen_SSE_UNOP,
    [UOP_SSE_PACK64 &
        UOP_MASK]
    = codegen_SSE_PACK64,
    [UOP_SSE_LANE &
        UOP_MASK]
    = codegen_SSE_LANE,
    [UOP_SHIFT_CL_FLAGS &
        UOP_MASK]
    = codegen_SHIFT_CL_FLAGS,
    [UOP_ADD_DF_STEP &
        UOP_MASK]
    = codegen_ADD_DF_STEP
};

/*MOVZX, as a load into part of a register makes Zen 5 restart its pipeline when
  a neighbouring byte, such as the tag of another x87 register, was just stored*/
void
codegen_direct_read_8(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVZX_REG_ABS_32_8(block, host_reg, p);
}
void
codegen_direct_read_16(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVZX_REG_ABS_32_16(block, host_reg, p);
}
void
codegen_direct_read_32(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOV32_REG_ABS(block, host_reg, p);
}
void
codegen_direct_read_64(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVQ_XREG_ABS(block, host_reg, p);
}
void
codegen_direct_read_128(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVUPS_XREG_ABS(block, host_reg, p);
}
void
codegen_direct_read_pointer(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOV64_REG_ABS(block, host_reg, p);
}
void
codegen_direct_read_double(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVQ_XREG_ABS(block, host_reg, p);
}
void
codegen_direct_read_st_8(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVZX_REG_ABS_REG_REG_SHIFT_32_8(block, host_reg, offset, REG_RBP, REG_ECX, 0);
}
void
codegen_direct_read_st_64(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_XREG_ABS_REG_REG_SHIFT(block, host_reg, offset, REG_RBP, REG_ECX, 3);
}
void
codegen_direct_read_st_double(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_XREG_ABS_REG_REG_SHIFT(block, host_reg, offset, REG_RBP, REG_ECX, 3);
}

void
codegen_direct_write_8(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV8_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_16(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV16_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_32(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV32_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_64(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOVQ_ABS_XREG(block, p, host_reg);
}
void
codegen_direct_write_128(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOVUPS_ABS_XREG(block, p, host_reg);
}
void
codegen_direct_write_pointer(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV64_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_double(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOVQ_ABS_XREG(block, p, host_reg);
}
void
codegen_direct_write_st_8(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOV8_ABS_REG_REG_SHIFT_REG(block, offset, REG_RBP, REG_ECX, 0, host_reg);
}
void
codegen_direct_write_st_64(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_ABS_REG_REG_SHIFT_XREG(block, offset, REG_RBP, REG_ECX, 3, host_reg);
}
void
codegen_direct_write_st_double(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_ABS_REG_REG_SHIFT_XREG(block, offset, REG_RBP, REG_ECX, 3, host_reg);
}
void
codegen_direct_read_double_as_f32(codeblock_t *block, int host_reg, void *p)
{
    codegen_direct_read_double(block, host_reg, p);
    host_x86_CVTSD2SS_XREG_XREG(block, host_reg, host_reg);
}
void
codegen_direct_read_st_double_as_f32(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    codegen_direct_read_st_double(block, host_reg, base, reg_idx);
    host_x86_CVTSD2SS_XREG_XREG(block, host_reg, host_reg);
}
void
codegen_direct_write_f32_as_double(codeblock_t *block, void *p, int host_reg)
{
    host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, host_reg);
    codegen_direct_write_double(block, p, REG_XMM_TEMP);
}
void
codegen_direct_write_st_f32_as_double(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, host_reg);
    codegen_direct_write_st_double(block, base, reg_idx, REG_XMM_TEMP);
}

void
codegen_direct_write_ptr(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV64_ABS_REG(block, p, host_reg);
}

void
codegen_direct_read_16_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV16_REG_BASE_OFFSET(block, host_reg, REG_ESP, stack_offset);
}
void
codegen_direct_read_32_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV32_REG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_64_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOVQ_XREG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_pointer_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV64_REG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_double_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOVQ_XREG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}

void
codegen_direct_write_32_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_64_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOVQ_BASE_OFFSET_XREG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_pointer_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOV64_BASE_OFFSET_REG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_double_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOVQ_BASE_OFFSET_XREG(block, REG_RSP, stack_offset, host_reg);
}

void
codegen_set_jump_dest(UNUSED(codeblock_t *block), void *p)
{
    *(uint32_t *) p = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) p + 4);
}

void
codegen_direct_write_8_imm(codeblock_t *block, void *p, uint8_t imm_data)
{
    host_x86_MOV8_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_st_8_imm(codeblock_t *block, void *base, int reg_idx, uint8_t imm_data)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    if (reg_idx)
        host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOV8_BASE_INDEX_DISP_IMM(block, REG_RBP, REG_ECX, offset, imm_data);
}
void
codegen_direct_write_16_imm(codeblock_t *block, void *p, uint16_t imm_data)
{
    host_x86_MOV16_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_32_imm(codeblock_t *block, void *p, uint32_t imm_data)
{
    host_x86_MOV32_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_32_imm_stack(codeblock_t *block, int stack_offset, uint32_t imm_data)
{
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_ESP, stack_offset, imm_data);
}

#endif
