#include "codegen_backend_x86-64_defs.h"
#include <86box/mem_fastmem.h>

/* Raised from 0x4000 - too small to hold both status variants (16/32-bit,
   flat/non-flat) of hot code at once, causing recompile thrash - and from
   0x10000, which Windows 2000's boot overran: it evicted and compiled again
   15-30 thousand blocks a second. Block indices are 32-bit. */
#define BLOCK_SIZE  0x20000
#define BLOCK_MASK  0x1ffff
#define BLOCK_START 0

#define CODEGEN_HASH_2WAY
#define HASH_SIZE     0x20000
#define HASH_MASK     0x1ffff
#define HASH_SET_MASK 0xffff

/* Tagged two-way set-associative block hash (64K sets x 2 ways x 8 B = 1 MB,
   L2-resident): storing a phys+status tag beside nr picks way 0 vs way 1 from
   the same 16-byte cache line without dereferencing 25 MB codeblock[].
   PC24/RC_NZ are omitted from the hash key/tag so non-NPXC-dependent blocks
   share a single cached entry across FLDCW PC/RC toggles while NPXC-dependent
   pairs coexist cleanly across the 2 ways of the same set. */
#define CPU_STATUS_HASH_FLAGS (CPU_STATUS_FLAGS & ~(CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ))
#define HASH_BASE(phys, status)                                                                 \
    (((((uint32_t) (phys)) ^ (((uint32_t) (phys)) >> 16)                                        \
       ^ (((uint32_t) ((status) & CPU_STATUS_HASH_FLAGS)) << 8)                                 \
       ^ (((uint32_t) ((status) & CPU_STATUS_HASH_FLAGS)) >> 8))                                \
      & HASH_SET_MASK)                                                                          \
     << 1)
#define HASH_TAG(phys, status)                                                                  \
    (((uint32_t) (phys)) ^ (((uint32_t) ((status) & CPU_STATUS_HASH_FLAGS)) << 16))
#define HASH(l) (((l) ^ ((l) >> 16)) & 0xffff)

#define BLOCK_MAX   0x3c0

#define CODEGEN_BACKEND_HAS_MOV_IMM
#define CODEGEN_BACKEND_HAS_MOV_IMM_ST_BYTE
#define CODEGEN_BACKEND_HAS_ADD_CYCLES_MEM
void codegen_backend_add_cycles_mem(codeblock_t *block, int32_t delta);
/* Native x86-64 SSE1 JIT: 128-bit XMM registers (IREG_XMM0..7) and SSE1 uops. */
#define CODEGEN_BACKEND_HAS_SSE
/* The integer uops of the SETcc, BSWAP, BSF/BSR, CMPXCHG and multiply
   handlers: CMP_SET, TEST_SET, BSF, BSR, BSWAP, IMUL, IMUL_HI, IMUL_OV and
   MUL_HI. A backend without them leaves those instructions to the
   interpreter. */
#define CODEGEN_BACKEND_HAS_INT_UOPS
/* DIV32 and IDIV32, the 32-bit unsigned and signed divide uops with inline
   #DE trap handling (codegen_de_rout). */
#define CODEGEN_BACKEND_HAS_DIV32_UOPS
/* FCOM_SIGNED_ZERO, the FCOMPP compare that tells -0 from +0. A backend
   without it leaves FCOMPP to the interpreter on a 287XL or later. */
#define CODEGEN_BACKEND_HAS_FCOM_SIGNED_ZERO
/* FCOM_CHKCOP, the FCOM, FCOMP and FCOMPP compare with x87_compare()'s
   CHKCOP case. A backend without it compiles them with FCOM (FCOMPP with
   FCOM_SIGNED_ZERO), which leave that case out. */
#define CODEGEN_BACKEND_HAS_FCOM_CHKCOP
/* FADD_RC_S, FADD of memory with RC other than nearest at 24-bit precision.
   A backend without it leaves that to the interpreter. */
#define CODEGEN_BACKEND_HAS_FADD_RC_S
/* The exits of the uops that can leave the block charge what imm_data2 adds
   to cycles on their exit path (codegen_exit_cycles). A backend without it
   leaves those cycles uncharged there, but for codegen_exit_on_one's, which
   it charges in the IR. */
#define CODEGEN_BACKEND_HAS_EXIT_CYCLES
/* CMN_IMM_JC and CMP_JNWITHIN_TOP, the SS limit tests of a push or pop on a
   flat or wide 32-bit stack with the carry of its end. A backend without
   them makes those tests with an add and a compare (CHECK_STACK_LIMITS). */
#define CODEGEN_BACKEND_HAS_STACK_LIMIT_UOPS
/* codegen_retf_rout and codegen_call_far_rout, the protected-mode RETF and
   CALL far at the same level on cs_load_cache. A backend without them calls
   pmoderetf_pm_fast() and dynarec_call_far_w/l(). */
#define CODEGEN_BACKEND_HAS_FAR_ROUT
/* CALL far in real and virtual 8086 mode compiled in the IR (call_far_rm(),
   codegen_ops_jump.c). A backend without it calls dynarec_call_far_w/l. */
#define CODEGEN_BACKEND_HAS_CALL_FAR_RM
/* The accesses and checks whose only way out of the block is a fault
   (codegen_uop_is_lazy) leave the dirty integer registers and the pending
   immediates in place and store them on that way out only, in a stub after
   the block (codegen_lazy_stubs_emit). A backend without it writes them
   back before each of those uops. */
#define CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
/* Accesses can make the limit test of a segment with base 0 on their slow
   path (uop_t's late_limits). A backend without it makes every test before
   the access. */
#define CODEGEN_BACKEND_HAS_LATE_LIMITS
void codegen_lazy_stubs_emit(codeblock_t *block);
/* CMP_IMM_JZ_DEST_COLD, TEST_IMM_JZ_DEST_COLD and FCMP_JWITHIN_DEST_COLD, the
   branches over a cold region (UOP_TYPE_COLD). A backend without them writes
   back before those branches (CMP_IMM_JZ_DEST, FCMP_JWITHIN_DEST), and makes
   the no-wait FERR# call unconditionally. */
#define CODEGEN_BACKEND_HAS_COLD_REGION
/* Out-of-line cold regions: invert UOP_TYPE_COLD branches to jump past the
   block epilogue, keeping the hot path straight-line and compact. */
#define CODEGEN_BACKEND_HAS_OOL_COLD
struct uop_t;
void  codegen_cold_branch_emit(codeblock_t *block, const struct uop_t *uop, uint32_t **patch1, uint32_t **patch2);
void *codegen_cold_cur_addr(void);
void  codegen_cold_patch(codeblock_t *block, uint32_t *patch);
void  codegen_cold_emit_jmp(codeblock_t *block, void *target);
void  codegen_ir_emit_cold_regions(codeblock_t *block);

/* Shared block-entry trampoline in Block 0: saves callee-saved registers,
   sets RBP = &cpu_state + 128, and jumps to the block entry (removing 78
   bytes of duplicate Win64 prologue / 24 bytes SysV from every block). */
#define CODEGEN_BACKEND_HAS_ENTER_ROUT
#define CODEGEN_BACKEND_HAS_EMMS_UOP
#define CODEGEN_BACKEND_HAS_FRNDINT_UOP
#define CODEGEN_BACKEND_HAS_FPU_CALL_UOP
#define CODEGEN_BACKEND_HAS_FPU_F32
#define CODEGEN_BACKEND_HAS_SHIFT_CL_FLAGS
#define CODEGEN_BACKEND_HAS_DF_STEP
extern int codegen_has_sse41;
extern int codegen_has_fma;
extern int codegen_has_avx2;
extern int codegen_fastmem_r12_active;
int        codegen_uop_fastmem_read_ok(const codeblock_t *block, const struct uop_t *uop);
int        codegen_uop_fastmem_write_ok(const codeblock_t *block, const struct uop_t *uop);
extern void *(*codegen_enter_rout)(const void *entry);
/*LOAD_PTR_IDX, STORE_PTR_IDX and STORE_PTR_REG: what compiles softfloat x87
  instructions (codegen_ops_fpu_sf.c)*/
#define CODEGEN_BACKEND_HAS_PTR_IDX

/* Blocks jump straight to their successor when nothing between them needs
   the C loop (codegen_link.h). The option below adds work to every loop
   iteration that the link routine does not repeat; so do the debug registers
   on 486 and later processors, which turn linking off at run time
   (codegen_init(), codegen_reset()). */
#if !defined(USE_GDBSTUB)
#    define CODEGEN_BACKEND_HAS_BLOCK_LINK
/* A slot whose target changes keeps the targets it held before in a set,
   tried after a key mismatch (codegen_link.h). */
#    define CODEGEN_BACKEND_HAS_LINK_SETS
/* A block whose bytes writes do not track (CODEBLOCK_CHECKED) starts with a
   compare of those bytes with memory, which every entry, the dispatcher's
   and a link's, goes through (codegen_entry_check). A backend without it
   leaves every block tracked by writes. */
#    define CODEGEN_BACKEND_HAS_ENTRY_CHECK
/* Direct intra-page block chaining: eligible constant-PC intra-page exits
   bypass link_rout via a patched JMP rel32 after checking cycles > chain_stop,
   and are unlinked on block invalidation/eviction/reset. */
#    define CODEGEN_BACKEND_HAS_DIRECT_CHAIN
void codegen_link_exit(codeblock_t *block);
void codegen_direct_exit_set(int valid, uint32_t target_pc);
void codegen_direct_init(void);
void codegen_direct_reset_all(void);
void codegen_direct_unlink_all(void);
void codegen_direct_unlink_xpage(void);
void codegen_direct_unlink_xpage_vpage(uint32_t vpage);
void codegen_direct_revalidate_xpage(const uint32_t *const *pde_pt, const uint8_t *pde_fl, const uint32_t *pde_val);
void codegen_direct_unlink_target(uint32_t dst_nr);
void codegen_direct_clear_block(uint32_t src_nr);
void codegen_ras_compile_reset(void);
void codegen_ras_call_set(uint32_t ret_pc);
void codegen_ras_ret_set(void);
void codegen_ras_exit_ok(int call_ok, int ret_ok);
void codegen_ras_flush(void);
void codegen_ras_flush_vpage(uint32_t vpage);
void codegen_ibtc_insert(const codeblock_t *block, uint32_t nr, uint16_t dirty_bit);
void codegen_ibtc_insert_nr(uint32_t nr, uint16_t dirty_bit);
#    define CODEGEN_RAS_SIZE      64
#    define CODEGEN_RAS_MASK      (CODEGEN_RAS_SIZE - 1)
#    define CODEGEN_RAS_STEP      32u
#    define CODEGEN_RAS_BYTE_MASK ((CODEGEN_RAS_SIZE - 1u) * CODEGEN_RAS_STEP)
#    define CODEGEN_RAS_SKIP      ((uint8_t *) (uintptr_t) 1)
typedef struct codegen_ras_entry_t {
    uint64_t key;     /* 0..7:   (cs_base << 32) | ret_pc */
    uint8_t *entry;   /* 8..15:  codegen_direct_entry[ret_nr], NULL, or CODEGEN_RAS_SKIP */
    uint32_t status;  /* 16..19: expected (cpu_cur_status & ~(PC24|RC_NZ)) | (cpl << 21) */
    uint32_t call_nr; /* 20..23: caller block_nr */
    uint64_t pad;     /* 24..31: pad to 32 bytes (2 entries per cache line, step 32) */
} codegen_ras_entry_t;
typedef struct codegen_ras_state_t {
    codegen_ras_entry_t entries[CODEGEN_RAS_SIZE];
    uint32_t            tos;         /* byte offset into entries[] (0..CODEGEN_RAS_BYTE_MASK, step 32) */
    uint32_t            npxc_class;  /* ((npxc | (npxc >> 1)) & 0x0500u); aligns link_status + ibtc_gen to 8B */
    uint32_t            link_status; /* (cpu_cur_status & ~(PC24|RC_NZ)) | ((cpl) << 21) */
    uint32_t            ibtc_gen;    /* codegen_ibtc_gen epoch (paired with link_status as 64-bit word) */
    uint32_t            pad[12];
} codegen_ras_state_t;
extern uint64_t            codegen_direct_eligible[];
extern uint64_t            codegen_direct_patched[];
extern codegen_ras_state_t codegen_ras_state;
#    define codegen_ras      (codegen_ras_state.entries)
#    define codegen_ras_tos  (codegen_ras_state.tos)
#    define codegen_ibtc_gen (codegen_ras_state.ibtc_gen)
static inline codegen_ras_entry_t *
codegen_ras_top(void)
{
    return (codegen_ras_entry_t *) ((uint8_t *) codegen_ras_state.entries + codegen_ras_state.tos);
}
static inline int
codegen_ras_needs_bind(const codegen_ras_entry_t *ras)
{
    return (ras->entry == NULL)
           || ((ras->entry > CODEGEN_RAS_SKIP) && (ras->status != codegen_ras_state.link_status));
}
void codegen_ras_try_bind(codeblock_t *block, uint32_t nr);
static inline void
codegen_prepare_chain_state(void)
{
    codegen_ras_state.link_status = ((uint32_t) cpu_cur_status & ~(uint32_t) (CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ))
                                    | ((uint32_t) (cpu_state.seg_cs.access & 0x60u) << 16);
    codegen_ras_state.npxc_class  = (uint32_t) ((cpu_state.npxc | (cpu_state.npxc >> 1)) & 0x0500u);
#    ifdef USE_FASTMEM
    if (UNLIKELY(mem_fastmem_active)) {
        const uint32_t cur_cpl3 = ((cpu_state.seg_cs.access & 0x60u) == 0x60u) ? 1u : 0u;
        if (UNLIKELY(cur_cpl3 != mem_fastmem_active_cpl3))
            mem_fastmem_sync_cpl(cur_cpl3);
    }
#    endif
}
/* 0: blocks end with the plain return and the loop never links them. */
extern int codegen_block_link;
/* On x86-64 direct chaining uses chain_stop/codegen_ras_state instead of
   link_short, so block emitters do not need link_short clearing hooks. */
#    define codegen_link_call(block, dest, is_local) ((void) 0)
#    define codegen_link_store(block, p, size)       ((void) 0)
#else
#    define codegen_link_call(block, dest, is_local) ((void) 0)
#    define codegen_link_store(block, p, size)       ((void) 0)
#endif
