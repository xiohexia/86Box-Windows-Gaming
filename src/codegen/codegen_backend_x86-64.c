#if defined __amd64__ || defined _M_X64

#    include <stddef.h>
#    include <stdlib.h>
#    include <stdint.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/mem_fastmem.h>
#    include <86box/plat.h>
#    include <86box/cpu_profile.h>

#    include "codegen.h"
#    include "codegen_allocator.h"
#    include "codegen_backend.h"
#    include "codegen_backend_x86-64_defs.h"
#    include "codegen_backend_x86-64_ops.h"
#    include "codegen_backend_x86-64_ops_helpers.h"
#    include "codegen_backend_x86-64_ops_sse.h"
#    include "codegen_ir.h"
#    include "codegen_link.h"
#    include "codegen_ops_rep.h"
#    include "codegen_reg.h"
#    include "x86.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
#        include <86box/nmi.h>
#        include <86box/timer.h>
#    endif

#    if defined(__linux__) || defined(__APPLE__)
#        include <sys/mman.h>
#        include <unistd.h>
#    endif
#    if defined WIN32 || defined _WIN32 || defined _WIN32
#        include <windows.h>
#    endif
#    include <string.h>

void *codegen_mem_load_byte;
void *codegen_mem_load_word;
void *codegen_mem_load_long;
void *codegen_mem_load_quad;
void *codegen_mem_load_xmm;
void *codegen_mem_load_single;
void *codegen_mem_load_double;
void *codegen_mem_load_byte_miss;
void *codegen_mem_load_word_miss;
void *codegen_mem_load_long_miss;
void *codegen_mem_load_quad_miss;
void *codegen_mem_load_single_miss;
void *codegen_mem_load_double_miss;
void *codegen_mem_load_word_misaligned;
void *codegen_mem_load_long_misaligned;
void *codegen_mem_load_quad_misaligned;
void *codegen_mem_load_single_misaligned;
void *codegen_mem_load_double_misaligned;

void *codegen_mem_store_byte;
void *codegen_mem_store_word;
void *codegen_mem_store_long;
void *codegen_mem_store_byte_tracked;
void *codegen_mem_store_word_tracked;
void *codegen_mem_store_long_tracked;
void *codegen_mem_load_word_ea;
void *codegen_mem_load_long_ea;

void *codegen_mem_store_quad;
void *codegen_mem_store_xmm;
void *codegen_mem_store_single;
void *codegen_mem_store_double;

void *codegen_gpf_rout;
void *codegen_ss_rout;
void *codegen_de_rout;
void *codegen_exit_rout;
void *codegen_rep_rout[2][3][2];
void *codegen_load_seg_rout[5];
void *codegen_retf_rout[2][2];
void *codegen_call_far_rout[2][2];

/*Entries to the exit routines that take 1..n cycles off cycles first, one
  per routine and count, so an exit that charges them keeps its single
  branch and changes only its target (codegen_exit_dest). Nearly every
  exit's charge is the instruction's own cycles and those of the few before
  it; a larger one gets an arm in the block.*/
#    define EXIT_CHARGED_EXIT 128
#    define EXIT_CHARGED_GPF  64
#    define EXIT_CHARGED_SS   32
#    define EXIT_CHARGED_DE   32
static void *codegen_exit_charged[EXIT_CHARGED_EXIT];
static void *codegen_gpf_charged[EXIT_CHARGED_GPF];
static void *codegen_ss_charged[EXIT_CHARGED_SS];
static void *codegen_de_charged[EXIT_CHARGED_DE];

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
codegen_link_slot_t codegen_link_slots[BLOCK_SIZE][CODEGEN_LINK_SLOTS] __attribute__((aligned(64)));

static void *codegen_link_rout;
static void *codegen_link_rout_end;
static void *codegen_rep_movsl_end;
static void *codegen_link_miss_dest;
/*Exits emitted so far for the block being compiled; each gets its own slot*/
static int link_site;
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
#            define CODEGEN_DIRECT_NONE 0xffffffffu

typedef struct codegen_ras_call_link_t {
    uint8_t *entry_imm;  /* 8-byte imm64 inside CALL block's MOV RAX, imm64 */
    uint8_t *status_imm; /* low 4 bytes inside CALL block's MOV RDX, imm64 */
    uint32_t target_nr;
    uint32_t prev_in;
    uint32_t next_in;
    uint32_t rebind_cnt;
} codegen_ras_call_link_t;

_Static_assert(sizeof(codegen_ras_entry_t) == 32
                   && offsetof(codegen_ras_entry_t, key) == 0
                   && offsetof(codegen_ras_entry_t, entry) == 8
                   && offsetof(codegen_ras_entry_t, status) == 16
                   && offsetof(codegen_ras_entry_t, call_nr) == 20,
               "codegen_ras_entry_t layout mismatch for JIT RAS stubs");

#            define CODEGEN_DIRECT_SEC_WAYS      7
#            define CODEGEN_DIRECT_PRIMARY_SITES (BLOCK_SIZE * CODEGEN_LINK_SLOTS)
#            define CODEGEN_DIRECT_TOTAL_SITES   (BLOCK_SIZE * (CODEGEN_LINK_SLOTS + CODEGEN_DIRECT_SEC_WAYS))

typedef struct codegen_direct_site_t {
    uint8_t *patch_addr;   /* 0xE9 JMP rel32 in source block, or NULL */
    uint8_t *cmp_imm_addr; /* 4-byte imm32 in CMP EAX, imm32 for indirect sites, or NULL */
    uint32_t target_pc;    /* compile-time constant exit_pc (or cached indirect target_pc) */
    uint32_t target_block; /* currently patched target block_nr, or NONE */
    uint32_t prev_in;      /* doubly-linked list on target_block */
    uint32_t next_in;
    uint32_t prev_xp;      /* doubly-linked list on codegen_xpage_pages[xpage_idx] */
    uint32_t next_xp;
    uint32_t primary_site; /* owning primary site index (< CODEGEN_DIRECT_PRIMARY_SITES) */
    uint16_t xpage_idx;    /* index into codegen_xpage_pages[], or CODEGEN_XPAGE_PAGE_NONE */
} codegen_direct_site_t;

static codegen_direct_site_t codegen_direct_sites[CODEGEN_DIRECT_TOTAL_SITES];
static uint8_t              *codegen_direct_tail_jmp[CODEGEN_DIRECT_PRIMARY_SITES];
uint64_t                     codegen_direct_eligible[(CODEGEN_DIRECT_PRIMARY_SITES + 63) / 64];
uint64_t                     codegen_direct_patched[(CODEGEN_DIRECT_PRIMARY_SITES + 63) / 64];
static uint64_t              codegen_direct_full[(CODEGEN_DIRECT_PRIMARY_SITES + 63) / 64];
static uint64_t              codegen_direct_has_sec[(BLOCK_SIZE + 63) / 64];
static uint32_t              codegen_direct_in_head[BLOCK_SIZE];

static inline uint32_t
codegen_direct_site_src_nr(uint32_t site)
{
    return (site < CODEGEN_DIRECT_PRIMARY_SITES)
        ? (site / CODEGEN_LINK_SLOTS)
        : ((site - CODEGEN_DIRECT_PRIMARY_SITES) / CODEGEN_DIRECT_SEC_WAYS);
}
#            define CODEGEN_XPAGE_MAX_PAGES  2048
#            define CODEGEN_XPAGE_PAGE_NONE  0xffffu
#            define CODEGEN_XPAGE_SUP_BIT    0x8000u
#            define CODEGEN_XPAGE_IDX_MASK   0x7fffu
#            define CODEGEN_XPAGE_VHASH_SZ   1024
#            define CODEGEN_XPAGE_SRC_POOL   8192
#            define CODEGEN_XPAGE_SRC_NONE   0xffffu
#            define CODEGEN_XPAGE_INLINE_PDE 8
#            define CODEGEN_XPAGE_INLINE_SRC 10
typedef struct codegen_xpage_src_node_t {
    uint32_t vpage;
    uint32_t phys_page;
    uint16_t next;
    uint16_t pad;
} codegen_xpage_src_node_t;
typedef struct codegen_xpage_hot_t {
    uint32_t vpage;
    uint32_t phys_page;
    uint16_t page_idx;
    uint16_t sole_src_pde; /* 0..1023 when nr_pde==1, else 0xffffu */
} codegen_xpage_hot_t;
typedef struct codegen_xpage_page_t {
    uint32_t vpage;
    uint32_t phys_page;
    uint32_t site_head;
    uint16_t hot_pos;
    uint16_t next_free;
    uint16_t prev_vhash;
    uint16_t next_vhash;
    uint16_t src_pde[CODEGEN_XPAGE_INLINE_PDE];
    uint16_t src_extra_head;
    uint8_t  nr_pde;
    uint8_t  nr_src;
    uint8_t  src_overflow;
    uint8_t  pad[3];
    uint32_t src_vp[CODEGEN_XPAGE_INLINE_SRC];
    uint32_t src_pp[CODEGEN_XPAGE_INLINE_SRC];
    uint32_t pad2;
} codegen_xpage_page_t;
static codegen_xpage_hot_t      codegen_xpage_hot[CODEGEN_XPAGE_MAX_PAGES] __attribute__((aligned(64)));
static uint16_t                 codegen_xpage_active_cnt = 0;
uint64_t                        codegen_xpage_pidx_mask[16];
int                             codegen_xpage_new_since_cr3 = 0;
static uint64_t                 codegen_xpage_last_unlink_tsc    = 0;
static uint64_t                 codegen_xpage_suppress_until_tsc = 0;
static int                      codegen_xpage_suppressed_dirty   = 0;
static int                      codegen_xpage_rm_any             = 0;
static uint32_t                 codegen_xpage_rm_exec_gen        = 0;
static codegen_xpage_page_t     codegen_xpage_pages[CODEGEN_XPAGE_MAX_PAGES];
static codegen_xpage_src_node_t codegen_xpage_src_pool[CODEGEN_XPAGE_SRC_POOL];
static uint16_t                 codegen_xpage_src_free_head = CODEGEN_XPAGE_SRC_NONE;
static uint16_t                 codegen_xpage_vhash[CODEGEN_XPAGE_VHASH_SZ];
static uint16_t                 codegen_xpage_free_head   = CODEGEN_XPAGE_PAGE_NONE;
static uint8_t                *codegen_direct_entry[BLOCK_SIZE];
void                          *codegen_disarm_if_events_rout;
codegen_ras_state_t            codegen_ras_state __attribute__((aligned(64))) = { .ibtc_gen = 1u };
static codegen_ras_call_link_t codegen_ras_call_links[BLOCK_SIZE];
static uint32_t                codegen_ras_in_head[BLOCK_SIZE];
#define CODEGEN_IBTC_SET_BITS 12
#define CODEGEN_IBTC_SETS     (1u << CODEGEN_IBTC_SET_BITS)
#define CODEGEN_IBTC_SET_MASK (CODEGEN_IBTC_SETS - 1u)
#define CODEGEN_IBTC_SIZE     (CODEGEN_IBTC_SETS * 2u)
typedef struct codegen_ibtc_entry_t {
    uint64_t key;       /* 0..7:   (cs_base << 32) | pc */
    uint8_t *entry;     /* 8..15:  codegen_direct_entry[nr] */
    uint32_t status;    /* 16..19: expected cpu_cur_status | (npxc << 16) | (cpl << 21) */
    uint32_t gen;       /* 20..23: codegen_ibtc_gen epoch */
    uint16_t dirty_bit; /* 24..25: 1-based bit in mem_page_dirty_bitmap[] (0 = sentinel) */
    uint16_t pad1;      /* 26..27 */
    uint32_t pad2;      /* 28..31: pad to 32 bytes (2 entries per cache line, 64 KB total) */
} codegen_ibtc_entry_t;
_Static_assert(sizeof(codegen_ibtc_entry_t) == 32
                   && offsetof(codegen_ibtc_entry_t, key) == 0
                   && offsetof(codegen_ibtc_entry_t, entry) == 8
                   && offsetof(codegen_ibtc_entry_t, status) == 16
                   && offsetof(codegen_ibtc_entry_t, gen) == 20
                   && offsetof(codegen_ibtc_entry_t, dirty_bit) == 24
                   && offsetof(codegen_ras_state_t, ibtc_gen) == offsetof(codegen_ras_state_t, link_status) + 4
                   && (offsetof(codegen_ras_state_t, link_status) & 7u) == 0u,
               "codegen_ibtc_entry_t / codegen_ras_state_t layout mismatch for JIT IBTC stub");
static codegen_ibtc_entry_t    codegen_ibtc[CODEGEN_IBTC_SIZE] __attribute__((aligned(64)));
static uint64_t                codegen_code_vpage_bloom[512];
static void                   *codegen_ibtc_link_rout;
static void                   *codegen_ibtc_from_ras;
static void                   *codegen_link_from_ibtc;
static void                   *codegen_ras_ret_rout;
static int                     direct_exit_valid;
static uint32_t                direct_exit_pc;
static int                     ras_call_valid;
static uint32_t                ras_call_ret_pc;
static int                     ras_ret_valid;
static int                     ras_epilogue_call_ok;
static int                     ras_epilogue_ret_ok;
static uint8_t                *block_direct_entry_base;
#        endif
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
static void emit_disarm_if_events(codeblock_t *block);
#        endif
#    endif

int codegen_has_sse41 = 0;
int codegen_has_fma   = 0;
int codegen_has_avx2  = 0;
int codegen_fastmem_r12_active = 0;

host_reg_def_t codegen_host_reg_list[CODEGEN_HOST_REGS] = {
  /*R12-R15 are callee-saved and already saved by the block prologue (R12 is
  reserved only on rare CODEBLOCK_NO_IMMEDIATES blocks). R10-R11 are caller-
  saved (zero prologue/epilogue cost), never used by inline hot uops, and
  explicitly preserved around non-barrier helper calls just like EAX/EDX.
  Put R14/R15/R10/R11 ahead of R13/R12 so the hottest non-byte registers avoid
  R13's forced disp8=0 and R12's forced SIB byte when used as a memory base.*/
    { REG_R14, HOST_REG_FLAG_NO_BYTE},
    { REG_R15, HOST_REG_FLAG_NO_BYTE},
    { REG_R10, HOST_REG_FLAG_NO_BYTE},
    { REG_R11, HOST_REG_FLAG_NO_BYTE},
    { REG_R13, HOST_REG_FLAG_NO_BYTE},
    { REG_R12, HOST_REG_FLAG_NO_BYTE},
  /*Note: while EAX and EDX are normally volatile registers under x86
  calling conventions, the recompiler will explicitly save and restore
  them across funcion calls*/
    { REG_EAX, 0},
    { REG_EBX, 0},
    { REG_EDX, 0}
};

/* The Windows x64 frame: the 32 bytes of home space a called function may
   store its arguments in, the block temporaries above them (codegen_reg.c,
   ending at 0x50), then XMM6..XMM15 as the caller left them. 0xf8 keeps
   RSP 16-byte aligned after the eight pushes and the return address. */
#define CODEGEN_WIN64_FRAME 0xf8
#define CODEGEN_XMM6_SAVE   0x50
#define CODEGEN_XMM7_SAVE   0x60
#define CODEGEN_XMM8_SAVE   0x70
#define CODEGEN_XMM9_SAVE   0x80
#define CODEGEN_XMM10_SAVE  0x90
#define CODEGEN_XMM11_SAVE  0xa0
#define CODEGEN_XMM12_SAVE  0xb0
#define CODEGEN_XMM13_SAVE  0xc0
#define CODEGEN_XMM14_SAVE  0xd0
#define CODEGEN_XMM15_SAVE  0xe0

void *(*codegen_enter_rout)(const void *entry);
static void *codegen_enter_rout_addr;
static void *codegen_late_rout_start;

host_reg_def_t codegen_host_fp_reg_list[CODEGEN_HOST_FP_REGS] = {
#    if _WIN64
    /*Windows x86-64 calling convention preserves XMM6-XMM15*/
    { REG_XMM6,  0                      },
    { REG_XMM7,  0                      },
    { REG_XMM8,  0                      },
    { REG_XMM9,  0                      },
    { REG_XMM10, 0                      },
    { REG_XMM11, 0                      },
    { REG_XMM12, 0                      },
    { REG_XMM13, 0                      },
    { REG_XMM14, 0                      },
    { REG_XMM15, 0                      },
#    else
    /*System V AMD64 calling convention does not preserve any XMM registers*/
    { REG_XMM6,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM7,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM8,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM9,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM10, HOST_REG_FLAG_VOLATILE },
    { REG_XMM11, HOST_REG_FLAG_VOLATILE },
    { REG_XMM12, HOST_REG_FLAG_VOLATILE },
    { REG_XMM13, HOST_REG_FLAG_VOLATILE },
    { REG_XMM14, HOST_REG_FLAG_VOLATILE },
    { REG_XMM15, HOST_REG_FLAG_VOLATILE },
#    endif
    { REG_XMM1,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM2,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM3,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM4,  HOST_REG_FLAG_VOLATILE },
    { REG_XMM5,  HOST_REG_FLAG_VOLATILE }
};

/*A misaligned load that stays inside its page and has a read lookup: what
  readmemwl(), readmemll() and readmemql() do on their in-page branch, the
  high_page clear they do on entry, the timing_misaligned charge under the
  same Cyrix alignment rule and the load through the lookup. A page crossing
  or a missing lookup jumps back to the C path at c_path.
  In - ECX = address, RSI = readlookup2[] entry
  Out - ECX or XMM_TEMP = data, ESI = 0
  Corrupts EDI*/
static void
build_load_misaligned(codeblock_t *block, int size, int is_float, uint8_t *c_path)
{
    uint32_t *to_c[2];
    uint8_t  *charge = NULL;
    uint8_t  *skip   = NULL;

    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ECX);
    host_x86_AND32_REG_IMM(block, REG_EDI, 0xfff);
    host_x86_CMP32_REG_IMM(block, REG_EDI, 0x1000 - size);
    to_c[0] = host_x86_JNBE_long(block);
    host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
    to_c[1] = host_x86_JZ_long(block);

    /*readmem*l() clears high_page on every call; checkio()'s I/O map read
      through readmemw_n() does not and would see a stale one*/
    host_x86_MOV8_ABS_IMM(block, &high_page, 0);

    /*The two globals are read through RDI: MOV32_REG_ABS may use R9*/
    if (size != 8) {
        host_x86_MOV64_REG_IMM(block, REG_RDI, (uint64_t) (uintptr_t) &cpu_cyrix_alignment);
        host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RDI, 0);
        host_x86_TEST32_REG(block, REG_EDI, REG_EDI);
        charge = host_x86_JZ_short(block);
        host_x86_MOV32_REG_REG(block, REG_EDI, REG_ECX);
        host_x86_AND32_REG_IMM(block, REG_EDI, 7);
        if (size == 2) {
            host_x86_CMP32_REG_IMM(block, REG_EDI, 7);
            skip = host_x86_JNZ_short(block);
        } else {
            host_x86_CMP32_REG_IMM(block, REG_EDI, 4);
            skip = host_x86_JBE_short(block);
        }
        *charge = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) charge) - 1;
    }
    host_x86_MOV64_REG_IMM(block, REG_RDI, (uint64_t) (uintptr_t) &timing_misaligned);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RDI, 0);
    host_x86_SUB32_ABS_REG(block, &cpu_state._cycles, REG_EDI);
    if (skip)
        *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) skip) - 1;

    if (size == 2 && !is_float)
        host_x86_MOVZX_BASE_INDEX_32_16(block, REG_ECX, REG_RSI, REG_RCX);
    else if (size == 4 && !is_float)
        host_x86_MOV32_REG_BASE_INDEX(block, REG_ECX, REG_RSI, REG_RCX);
    else if (size == 4 && is_float)
        host_x86_CVTSS2SD_XREG_BASE_INDEX(block, REG_XMM_TEMP, REG_RSI, REG_RCX);
    else
        host_x86_MOVQ_XREG_BASE_INDEX(block, REG_XMM_TEMP, REG_RSI, REG_RCX);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_RET(block);

    for (int c = 0; c < 2; c++)
        *to_c[c] = (uint32_t) ((uintptr_t) c_path - ((uintptr_t) to_c[c] + 4));
}

/*ea_rule: take the direct load whenever the address is aligned or at most
  0xffc into its page, as the interpreter's geteaw()/geteal() do (eal_r up
  to 0xffc, then the memory macro's test); readmemwl and readmemll charge
  timing_misaligned only on the slow path.*/
static void
build_load_routine(codeblock_t *block, int size, int is_float, int ea_rule, void **miss_out, void **misaligned_out)
{
    uint8_t  *branch_offset;
    uint8_t  *misaligned_offset = NULL;
    uint32_t *misaligned_long   = NULL;
    uint8_t  *aligned_offset;
    uint8_t  *c_path;

    /*In - ESI = address
      Out - ECX = data, ESI = abrt*/
    /*MOV ECX, ESI
      SHR ESI, 12
      MOV RSI, [readlookup2+ESI*4]
      CMP ESI, -1
      JNZ +
      MOVZX ECX, B[RSI+RCX]
      XOR ESI,ESI
      RET
    * PUSH EAX
      PUSH EDX
      PUSH ECX
      CALL readmembl
      POP ECX
      POP EDX
      POP EAX
      MOVZX ECX, AL
      RET
    */
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
    host_x86_SHR32_IMM(block, REG_ESI, 12);
    host_x86_MOV64_REG_IMM(block, REG_RDI, (uint64_t) (uintptr_t) readlookup2);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RSI, REG_RDI, REG_RSI, 3);
    if (ea_rule) {
        host_x86_TEST32_REG_IMM(block, REG_ECX, size - 1);
        aligned_offset = host_x86_JZ_short(block);
        host_x86_MOV32_REG_REG(block, REG_EDI, REG_ECX);
        host_x86_AND32_REG_IMM(block, REG_EDI, 0xfff);
        host_x86_CMP32_REG_IMM(block, REG_EDI, 0xffc);
        misaligned_offset = host_x86_JNBE_short(block);
        *aligned_offset   = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) aligned_offset) - 1;
    } else if (size != 1) {
        host_x86_TEST32_REG_IMM(block, REG_ECX, size - 1);
        misaligned_long = host_x86_JNZ_long(block);
    }
    host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
    branch_offset = host_x86_JZ_short(block);
    if (size == 1 && !is_float)
        host_x86_MOVZX_BASE_INDEX_32_8(block, REG_ECX, REG_RSI, REG_RCX);
    else if (size == 2 && !is_float)
        host_x86_MOVZX_BASE_INDEX_32_16(block, REG_ECX, REG_RSI, REG_RCX);
    else if (size == 4 && !is_float)
        host_x86_MOV32_REG_BASE_INDEX(block, REG_ECX, REG_RSI, REG_RCX);
    else if (size == 4 && is_float)
        host_x86_CVTSS2SD_XREG_BASE_INDEX(block, REG_XMM_TEMP, REG_RSI, REG_RCX);
    else if (size == 8)
        host_x86_MOVQ_XREG_BASE_INDEX(block, REG_XMM_TEMP, REG_RSI, REG_RCX);
    else
        fatal("build_load_routine: size=%i\n", size);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_RET(block);

    *branch_offset = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 1;
    if (ea_rule)
        *misaligned_offset = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) misaligned_offset) - 1;
    c_path = &block_write_data[block_pos];
    if (miss_out != NULL)
        *miss_out = c_path;
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    // host_x86_MOV32_REG_REG(block, REG_ECX, uop->imm_data);
#    else
    /* Align RSP to 16: entry RSP%16=8 (after CALL from JIT block), two PUSHes
       leave it at 8; subtract 8 more to satisfy the SysV ABI before calling C. */
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ECX);
#    endif
    if (size == 1 && !is_float) {
        host_x86_CALL(block, (void *) readmembl);
        host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_EAX);
    } else if (size == 2 && !is_float) {
        host_x86_CALL(block, ea_rule ? (void *) readmemwl_eam : (void *) readmemwl);
        host_x86_MOVZX_REG_32_16(block, REG_ECX, REG_EAX);
    } else if (size == 4 && !is_float) {
        host_x86_CALL(block, ea_rule ? (void *) readmemll_eam : (void *) readmemll);
        host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
    } else if (size == 4 && is_float) {
        host_x86_CALL(block, (void *) readmemll);
        host_x86_MOVD_XREG_REG(block, REG_XMM_TEMP, REG_EAX);
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
    } else if (size == 8) {
        host_x86_CALL(block, (void *) readmemql);
        host_x86_MOVQ_XREG_REG(block, REG_XMM_TEMP, REG_RAX);
    }
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#    else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#    endif
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_CALL(block, codegen_disarm_if_events_rout);
#    endif
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);

    if (!ea_rule && size != 1) {
        *misaligned_long = (uint32_t) ((uintptr_t) &block_write_data[block_pos] - ((uintptr_t) misaligned_long + 4));
        if (misaligned_out != NULL)
            *misaligned_out = &block_write_data[block_pos];
        build_load_misaligned(block, size, is_float, c_path);
    }
}

#    if !defined(USE_GDBSTUB)
static void
jump_long_here(uint32_t *jump_p)
{
    *jump_p = (uintptr_t) &block_write_data[block_pos] - ((uintptr_t) jump_p + 4);
}

/*R9 = page->mem: high_page = 0 as writemem*l() leaves it, the data stored at
  R9 + (EDI & 0xfff), ESI = 0 (no abort), return*/
static void
build_store_data(codeblock_t *block, int size)
{
    host_x86_MOV8_ABS_IMM(block, &high_page, 0);
    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfff);
    if (size == 1)
        host_x86_MOV8_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);
    else if (size == 2)
        host_x86_MOV16_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);
    else
        host_x86_MOV32_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_RET(block);
}

/*An aligned byte, word or dword store to a RAM page whose writes are tracked
  (page_lookup): what writemem*l() and mem_write_ram*_page() do, without the
  two calls. The store never reaches the next 64-byte chunk, so only one dirty
  bit and one byte-mask word change. writemem*l()'s addr64 and addr64a[] are
  left alone: every user fills them before reading them. Anything else jumps
  through to_c[] to the C path with EDI and ECX unchanged. All jumps are
  rel32, as this code may run across code chunks.
  In - EDI = address, ECX = data
  Corrupts RSI, R8-R11, and RCX and RDI once the data is stored.
  Returns the number of to_c[] jumps.*/
static int
build_store_tracked(codeblock_t *block, int size, uint32_t **to_c)
{
    uint32_t *done[3];
    uint32_t *marked[2];
    uint32_t *fast_skip[4];
    uint32_t *tier2;
    uint32_t *full_skip;
    uint32_t *add_evict;
#    ifdef CODEGEN_BACKEND_HAS_LINK_SHORT
    uint32_t *new_dirty;
    uint32_t *same_epoch;
#    endif
    int       nr_to_c   = 0;
    int       byte_mask = (1 << size) - 1;
    void     *write_fn;
    int       write_offset;

    if (size == 1) {
        write_fn     = (void *) mem_write_ramb_page;
        write_offset = offsetof(page_t, write_b);
    } else if (size == 2) {
        write_fn     = (void *) mem_write_ramw_page;
        write_offset = offsetof(page_t, write_w);
    } else {
        write_fn     = (void *) mem_write_raml_page;
        write_offset = offsetof(page_t, write_l);
    }

    /*Save allocated caller-saved R10/R11 across tracked-store scratch usage;
      two pushes keep RSP 16-byte aligned for page_add_to_evict_list.*/
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);

    /*No armed debug breakpoint is tested for: arming one empties page_lookup
      (cpu_dr7_update() -> flushmmucache_nopc()), and addwritelookup_remapped()
      makes no entry while one is armed, so a page found here has none.
      RSI = page*/
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EDI);
    host_x86_SHR32_IMM(block, REG_ESI, 12);
    host_x86_MOV64_REG_TABLE_INDEX(block, REG_RSI, REG_R8, page_lookup, REG_RSI);
    host_x86_TEST64_REG(block, REG_RSI, REG_RSI);
    to_c[nr_to_c++] = host_x86_JZ_long(block);

    /*A chunk in store_full_mask holds no code and all its bytes are dirty:
      the marking below would change nothing, so only the data is stored. A
      bit is only set on a RAM page with the RAM write handlers, and cleared
      before either changes (mem_set_page_byte_masks()), so neither needs
      testing here. Compiled code never runs while codegen_in_recompile is
      set. mem_logical_addr is not written: every reader of it is reached
      through a caller that writes it first.
      R9 = page->mem, R10 = chunk; BT takes its bit number modulo 64*/
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, mem));
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R8, REG_RSI, offsetof(page_t, store_full_mask));
    host_x86_MOV32_REG_REG(block, REG_R10, REG_EDI);
    host_x86_SHR32_IMM(block, REG_R10, 6);
    host_x86_BT64_REG_REG(block, REG_R8, REG_R10);
    tier2 = host_x86_JNB_long(block);
    build_store_data(block, size);

    /*A chunk in store_fast_mask holds no code and is dirty: when the store's
      bytes are dirty too, the same holds. R8 = the store's bits in the
      byte_dirty_mask dword holding them (SHL takes its count modulo 32; an
      aligned store never crosses a dword of the mask). ECX is kept in R11
      meanwhile.*/
    jump_long_here(tier2);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R8, REG_RSI, offsetof(page_t, store_fast_mask));
    host_x86_BT64_REG_REG(block, REG_R8, REG_R10);
    marked[0] = host_x86_JNB_long(block);
    host_x86_MOV32_REG_REG(block, REG_R11, REG_ECX);
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);
    host_x86_MOV32_REG_IMM(block, REG_R8, byte_mask);
    host_x86_SHL32_CL(block, REG_R8);
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_R11);
    /*R10 = (chunk * 8) + (bit 5 of the address) * 4*/
    host_x86_MOV32_REG_REG(block, REG_R10, REG_EDI);
    host_x86_SHR32_IMM(block, REG_R10, 3);
    host_x86_AND32_REG_IMM(block, REG_R10, 0x1fc);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, byte_dirty_mask));
    host_x86_MOV32_REG_BASE_INDEX(block, REG_R9, REG_R9, REG_R10);
    host_x86_OR32_REG_REG(block, REG_R8, REG_R9);
    host_x86_CMP32_REG_REG(block, REG_R8, REG_R9);
    marked[1] = host_x86_JNZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, mem));
    build_store_data(block, size);

    for (int c = 0; c < 2; c++)
        jump_long_here(marked[c]);
    host_x86_MOV32_REG_ABS(block, REG_R8, &codegen_in_recompile);
    host_x86_TEST32_REG(block, REG_R8, REG_R8);
    to_c[nr_to_c++] = host_x86_JNZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, write_offset);
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) write_fn);
    host_x86_CMP64_REG_REG(block, REG_R9, REG_R8);
    to_c[nr_to_c++] = host_x86_JNZ_long(block);

    /*R9 = page->mem*/
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, mem));
    host_x86_CMP64_REG_IMM(block, REG_R9, 0);
    to_c[nr_to_c++] = host_x86_JZ_long(block);
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) page_ff);
    host_x86_CMP64_REG_REG(block, REG_R9, REG_R8);
    to_c[nr_to_c++] = host_x86_JZ_long(block);

    host_x86_MOV32_ABS_REG(block, &mem_logical_addr, REG_EDI);
    host_x86_MOV8_ABS_IMM(block, &high_page, 0);

    /*Unchanged data: no store and no dirty bits. The callers leave the bits of
      ECX above a byte or word undefined, and the C functions take the data as
      uint8_t or uint16_t.*/
    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfff);
    if (size == 1) {
        host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);
        host_x86_MOVZX_BASE_INDEX_32_8(block, REG_R10, REG_R9, REG_R8);
    } else if (size == 2) {
        host_x86_MOVZX_REG_32_16(block, REG_ECX, REG_ECX);
        host_x86_MOVZX_BASE_INDEX_32_16(block, REG_R10, REG_R9, REG_R8);
    } else
        host_x86_MOV32_REG_BASE_INDEX(block, REG_R10, REG_R9, REG_R8);
    host_x86_CMP32_REG_REG(block, REG_R10, REG_ECX);
    done[0] = host_x86_JZ_long(block);
#    ifdef CODEGEN_BACKEND_HAS_LINK_SHORT
    /*A wrap of the link epoch is left to C*/
    host_x86_MOV32_REG_ABS(block, REG_R11, &cpu_state.link_epoch);
    host_x86_CMP32_REG_IMM(block, REG_R11, 0xffffffff);
    to_c[nr_to_c++] = host_x86_JZ_long(block);
#    endif
    if (size == 1)
        host_x86_MOV8_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);
    else if (size == 2)
        host_x86_MOV16_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);
    else
        host_x86_MOV32_BASE_INDEX_REG(block, REG_R9, REG_R8, REG_ECX);

    /*R8 = 64-byte chunk, R10 = its dirty_mask bit*/
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);
    host_x86_SHR32_IMM(block, REG_ECX, 6);
    host_x86_AND32_REG_IMM(block, REG_ECX, 63);
    host_x86_MOV32_REG_REG(block, REG_R8, REG_ECX);
    host_x86_MOV32_REG_IMM(block, REG_R10, 1);
    host_x86_SHL64_CL(block, REG_R10);

    /*Mark page in L1-hot mem_page_dirty_bitmap[] (bit 0 is already 1, so dirty_bit==0 is a no-op).*/
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSI, offsetof(page_t, dirty_bit));
    host_x86_MOV32_REG_IMM(block, REG_R11, 1);
    host_x86_SHL64_CL(block, REG_R11);
    host_x86_SHR32_IMM(block, REG_ECX, 6);
    host_x86_MOV64_REG_IMM(block, REG_R9, (uint64_t) (uintptr_t) mem_page_dirty_bitmap);
    host_x86_OR64_BASE_INDEX_SHIFT_REG(block, REG_R9, REG_RCX, 3, REG_R11);

    /*R11 = byte_mask*/
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_ECX, 63);
    host_x86_MOV32_REG_IMM(block, REG_R11, byte_mask);
    host_x86_SHL64_CL(block, REG_R11);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, byte_dirty_mask));
#    ifdef CODEGEN_BACKEND_HAS_LINK_SHORT
    /*The link epoch moves if either sets a bit that was clear*/
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RCX, REG_RSI, offsetof(page_t, dirty_mask));
    host_x86_AND64_REG_REG(block, REG_RCX, REG_R10);
    host_x86_CMP64_REG_REG(block, REG_RCX, REG_R10);
    new_dirty = host_x86_JNZ_long(block);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RCX, REG_R9, REG_R8, 3);
    host_x86_AND64_REG_REG(block, REG_RCX, REG_R11);
    host_x86_CMP64_REG_REG(block, REG_RCX, REG_R11);
    same_epoch = host_x86_JZ_long(block);
    jump_long_here(new_dirty);
    host_x86_ADD32_ABS_IMM(block, &cpu_state.link_epoch, 1);
    jump_long_here(same_epoch);
#    endif
    host_x86_OR64_BASE_OFFSET_REG(block, REG_RSI, offsetof(page_t, dirty_mask), REG_R10);
    host_x86_OR64_BASE_INDEX_SHIFT_REG(block, REG_R9, REG_R8, 3, REG_R11);

    /*The chunk's dirty bit is set now: one with no code of either kind, of a
      page with its own byte masks, goes into store_fast_mask*/
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, store_fast_mask));
    host_x86_TEST64_REG(block, REG_R9, REG_R10);
    fast_skip[0] = host_x86_JNZ_long(block);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSI, offsetof(page_t, byte_masks_own));
    host_x86_TEST8_REG_IMM(block, REG_ECX, 0xff);
    fast_skip[1] = host_x86_JZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RDI, REG_RSI, offsetof(page_t, code_present_mask));
    host_x86_TEST64_REG(block, REG_RDI, REG_R10);
    fast_skip[2] = host_x86_JNZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RDI, REG_RSI, offsetof(page_t, byte_code_present_mask));
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RDI, REG_RDI, REG_R8, 3);
    host_x86_TEST64_REG(block, REG_RDI, REG_RDI);
    fast_skip[3] = host_x86_JNZ_long(block);
    host_x86_OR64_BASE_OFFSET_REG(block, REG_RSI, offsetof(page_t, store_fast_mask), REG_R10);

    /*A chunk in store_fast_mask whose bytes are now all dirty goes into
      store_full_mask*/
    jump_long_here(fast_skip[0]);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, offsetof(page_t, byte_dirty_mask));
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_R9, REG_R9, REG_R8, 3);
    host_x86_CMP64_REG_IMM(block, REG_R9, (uint32_t) -1);
    full_skip = host_x86_JNZ_long(block);
    host_x86_OR64_BASE_OFFSET_REG(block, REG_RSI, offsetof(page_t, store_full_mask), REG_R10);
    jump_long_here(full_skip);
    for (int c = 1; c < 4; c++)
        jump_long_here(fast_skip[c]);

    /*Only disarm direct chaining and add to evict list when the store hits
      compiled code, not data sharing the same 4 KB page.*/
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RDI, REG_RSI, offsetof(page_t, code_present_mask));
    host_x86_TEST64_REG(block, REG_RDI, REG_R10);
    add_evict = host_x86_JNZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RDI, REG_RSI, offsetof(page_t, byte_code_present_mask));
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RDI, REG_RDI, REG_R8, 3);
    host_x86_TEST64_REG(block, REG_RDI, REG_R11);
    done[1] = host_x86_JZ_long(block);
    jump_long_here(add_evict);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RSI, offsetof(page_t, smc_queued));
    host_x86_TEST8_REG_IMM(block, REG_EDI, 0xff);
    done[2] = host_x86_JNZ_long(block);
#        else
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RSI, offsetof(page_t, evict_prev));
    host_x86_CMP32_REG_IMM(block, REG_EDI, EVICT_NOT_IN_LIST);
    done[2] = host_x86_JNZ_long(block);
#        endif
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
#        if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_MOV64_REG_REG(block, REG_RCX, REG_RSI);
#        else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV64_REG_REG(block, REG_RDI, REG_RSI);
#        endif
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_CALL(block, (void *) page_on_code_write);
#        else
    host_x86_CALL(block, (void *) page_add_to_evict_list);
#        endif
#        if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#        else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#        endif
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);

    for (int c = 0; c < 3; c++)
        jump_long_here(done[c]);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_RET(block);

    return nr_to_c;
}
#    endif

/*A misaligned store that stays inside its page and has a write lookup: what
  writememwl(), writememll() and writememql() do on their in-page branch,
  high_page cleared, the timing_misaligned charge under the same Cyrix
  alignment rule and the store through the lookup. The C functions store
  through a valid write lookup on this branch before any page_lookup test
  (a ring-3 held carry can have both), so nothing is marked dirty. A page
  crossing or a missing lookup jumps back to the C path at c_path with EDI and
  ECX unchanged; the lookup entry is loaded again, as the tracked entry is
  called without it.
  In - EDI = address, ECX or XMM_TEMP = data
  Out - ESI = 0
  Corrupts RSI, R8*/
static void
build_store_misaligned(codeblock_t *block, int size, int is_float, uint8_t *c_path)
{
    uint32_t *to_c[2];
    uint8_t  *charge = NULL;
    uint8_t  *skip   = NULL;

    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfff);
    host_x86_CMP32_REG_IMM(block, REG_R8, 0x1000 - size);
    to_c[0] = host_x86_JNBE_long(block);
    host_x86_MOV32_REG_REG(block, REG_ESI, REG_EDI);
    host_x86_SHR32_IMM(block, REG_ESI, 12);
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) writelookup2);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RSI, REG_R8, REG_RSI, 3);
    host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
    to_c[1] = host_x86_JZ_long(block);

    host_x86_MOV8_ABS_IMM(block, &high_page, 0);

    if (size != 8) {
        host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) &cpu_cyrix_alignment);
        host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_R8, 0);
        host_x86_TEST32_REG(block, REG_R8, REG_R8);
        charge = host_x86_JZ_short(block);
        host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
        host_x86_AND32_REG_IMM(block, REG_R8, 7);
        if (size == 2) {
            host_x86_CMP32_REG_IMM(block, REG_R8, 7);
            skip = host_x86_JNZ_short(block);
        } else {
            host_x86_CMP32_REG_IMM(block, REG_R8, 4);
            skip = host_x86_JBE_short(block);
        }
        *charge = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) charge) - 1;
    }
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) &timing_misaligned);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_R8, 0);
    host_x86_SUB32_ABS_REG(block, &cpu_state._cycles, REG_R8);
    if (skip)
        *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) skip) - 1;

    if (size == 2)
        host_x86_MOV16_BASE_INDEX_REG(block, REG_RSI, REG_RDI, REG_ECX);
    else if (size == 4 && !is_float)
        host_x86_MOV32_BASE_INDEX_REG(block, REG_RSI, REG_RDI, REG_ECX);
    else if (size == 4 && is_float)
        host_x86_MOVD_BASE_INDEX_XREG(block, REG_RSI, REG_RDI, REG_XMM_TEMP);
    else
        host_x86_MOVQ_BASE_INDEX_XREG(block, REG_RSI, REG_RDI, REG_XMM_TEMP);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_RET(block);

    for (int c = 0; c < 2; c++)
        *to_c[c] = (uintptr_t) c_path - ((uintptr_t) to_c[c] + 4);
}

static void
build_store_routine(codeblock_t *block, int size, int is_float)
{
    uint8_t  *branch_offset;
    uint8_t  *c_path;
#    if !defined(USE_GDBSTUB)
    uint32_t *misaligned_long  = NULL;
    uint32_t *misaligned_entry = NULL;
#    else
    uint8_t  *misaligned_offset = NULL;
#    endif

    /*In - ECX = data, ESI = address
      Out - ESI = abrt
      Corrupts EDI*/
    /*MOV EDI, ESI
      SHR ESI, 12
      MOV ESI, [writelookup2+ESI*4]
      CMP ESI, -1
      JNZ +
      MOV [RSI+RDI], ECX
      XOR ESI,ESI
      RET
    * PUSH EAX
      PUSH EDX
      PUSH ECX
      CALL writemembl
      POP ECX
      POP EDX
      POP EAX
      MOVZX ECX, AL
      RET
    */
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_SHR32_IMM(block, REG_ESI, 12);
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) writelookup2);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RSI, REG_R8, REG_RSI, 3);
    if (size != 1) {
        host_x86_TEST32_REG_IMM(block, REG_EDI, size - 1);
#    if !defined(USE_GDBSTUB)
        /*The tracked path or emit_disarm_if_events lies between this jump and
          the misaligned path; use rel32 so it never overflows int8_t.*/
        misaligned_long = host_x86_JNZ_long(block);
#    else
        misaligned_offset = host_x86_JNZ_short(block);
#    endif
    }
    host_x86_CMP64_REG_IMM(block, REG_RSI, (uint32_t) -1);
    branch_offset = host_x86_JZ_short(block);
    if (size == 1 && !is_float)
        host_x86_MOV8_BASE_INDEX_REG(block, REG_RSI, REG_RDI, REG_ECX);
    else if (size == 2 && !is_float)
        host_x86_MOV16_BASE_INDEX_REG(block, REG_RSI, REG_RDI, REG_ECX);
    else if (size == 4 && !is_float)
        host_x86_MOV32_BASE_INDEX_REG(block, REG_RSI, REG_RDI, REG_ECX);
    else if (size == 4 && is_float)
        host_x86_MOVD_BASE_INDEX_XREG(block, REG_RSI, REG_RDI, REG_XMM_TEMP);
    else if (size == 8)
        host_x86_MOVQ_BASE_INDEX_XREG(block, REG_RSI, REG_RDI, REG_XMM_TEMP);
    else
        fatal("build_store_routine: size=%i\n", size);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_RET(block);

#    if !defined(USE_GDBSTUB)
    if (size <= 4 && !is_float) {
        uint32_t *to_c[7];
        int       nr_to_c;

        /*The entry a block's store calls once its own writelookup2 test has
          failed, or its address is misaligned: In - EDI = address, ECX = data*/
        if (size == 1)
            codegen_mem_store_byte_tracked = &block_write_data[block_pos];
        else {
            if (size == 2)
                codegen_mem_store_word_tracked = &block_write_data[block_pos];
            else
                codegen_mem_store_long_tracked = &block_write_data[block_pos];
            host_x86_TEST32_REG_IMM(block, REG_EDI, size - 1);
            misaligned_entry = host_x86_JNZ_long(block);
        }
        *branch_offset = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 1;
        nr_to_c = build_store_tracked(block, size, to_c);

        for (int c = 0; c < nr_to_c; c++)
            jump_long_here(to_c[c]);
        host_x86_POP(block, REG_R11);
        host_x86_POP(block, REG_R10);
    } else
#    endif
        *branch_offset = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) branch_offset) - 1;
    c_path = &block_write_data[block_pos];
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    if (size == 4 && is_float)
        host_x86_MOVD_REG_XREG(block, REG_EDX, REG_XMM_TEMP); // data
    else if (size == 8)
        host_x86_MOVQ_REG_XREG(block, REG_RDX, REG_XMM_TEMP); // data
    else
        host_x86_MOV32_REG_REG(block, REG_EDX, REG_ECX); // data
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);     // address
#    else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    // host_x86_MOV32_REG_REG(block, REG_EDI, REG_ECX);  //address
    if (size == 4 && is_float)
        host_x86_MOVD_REG_XREG(block, REG_ESI, REG_XMM_TEMP); // data
    else if (size == 8)
        host_x86_MOVQ_REG_XREG(block, REG_RSI, REG_XMM_TEMP); // data
    else
        host_x86_MOV32_REG_REG(block, REG_ESI, REG_ECX); // data
#    endif
    if (size == 1)
        host_x86_CALL(block, (void *) writemembl);
    else if (size == 2)
        host_x86_CALL(block, (void *) writememwl);
    else if (size == 4)
        host_x86_CALL(block, (void *) writememll);
    else if (size == 8)
        host_x86_CALL(block, (void *) writememql);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#    else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#    endif
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_CALL(block, codegen_disarm_if_events_rout);
#    endif
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);

    if (size != 1) {
#    if !defined(USE_GDBSTUB)
        /*At most 117 bytes, in one chunk for the short jumps*/
        codegen_alloc(block, 0x90);
        jump_long_here(misaligned_long);
        if (misaligned_entry)
            jump_long_here(misaligned_entry);
#    else
        *misaligned_offset = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) misaligned_offset) - 1;
#    endif
        build_store_misaligned(block, size, is_float, c_path);
    }
}

/*The routines span more than one code chunk. Each routine starts in a chunk
  with room for its first size bytes, which hold all of its short branches,
  since those cannot cross the jump that links two chunks, and its address
  is taken from the chunk being written, not from the first one. A load
  routine with the misaligned path jumps back to its C path from its end,
  so all of it, at most 167 bytes, has to fit. So does a store routine whose
  misaligned path is reached by a short jump, at most 192 bytes.*/
static void *
routine_start(codeblock_t *block, int size)
{
    codegen_alloc(block, size);
    return &block_write_data[block_pos];
}

static uint64_t codegen_xmm_slow_buf[2];

static void
codegen_read_xmm_c(uint32_t addr)
{
    uint64_t lo = readmemql(addr);
    if (cpu_state.abrt)
        return;
    uint64_t hi = readmemql(addr + 8u);
    if (cpu_state.abrt)
        return;
    codegen_xmm_slow_buf[0] = lo;
    codegen_xmm_slow_buf[1] = hi;
}

static void
codegen_write_xmm_c(uint32_t addr)
{
    /* For 4 KB page-crossing 128-bit stores under paging, probe page 1 then page 2
       before writing page 1 so a page-2 #PF never partially corrupts page 1. */
    if ((((addr + 15u) ^ addr) & 0x1000u) && (cr0 & 1u)) {
        if (writelookup2[addr >> 12] == (uintptr_t) -1) {
            if (mmutranslatereal(addr, 1) == 0xffffffffu)
                return;
        }
        uint32_t hi_addr = addr + 15u;
        if (writelookup2[hi_addr >> 12] == (uintptr_t) -1) {
            if (mmutranslatereal(hi_addr, 1) == 0xffffffffu)
                return;
        }
    }
    writememql(addr, codegen_xmm_slow_buf[0]);
    if (cpu_state.abrt)
        return;
    writememql(addr + 8u, codegen_xmm_slow_buf[1]);
}

static void
build_xmm_load_routine(codeblock_t *block)
{
    /* In: ESI = linear address. Out: REG_XMM_TEMP = 128-bit value, ESI = abrt. */
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
#    else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) codegen_read_xmm_c);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#    else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#    endif
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_CALL(block, codegen_disarm_if_events_rout);
#    endif
    host_x86_MOVUPS_XREG_ABS(block, REG_XMM_TEMP, codegen_xmm_slow_buf);
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);
}

static void
build_xmm_store_routine(codeblock_t *block)
{
    /* In: ESI = linear address, REG_XMM_TEMP = 128-bit value. Out: ESI = abrt. */
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
    host_x86_MOVUPS_ABS_XREG(block, codegen_xmm_slow_buf, REG_XMM_TEMP);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
#    else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) codegen_write_xmm_c);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#    else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#    endif
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_CALL(block, codegen_disarm_if_events_rout);
#    endif
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);
}

static void
build_loadstore_routines(codeblock_t *block)
{
    codegen_mem_load_byte = routine_start(block, 0xc0);
    build_load_routine(block, 1, 0, 0, &codegen_mem_load_byte_miss, NULL);
    codegen_mem_load_word = routine_start(block, 0x100);
    build_load_routine(block, 2, 0, 0, &codegen_mem_load_word_miss, &codegen_mem_load_word_misaligned);
    codegen_mem_load_long = routine_start(block, 0x100);
    build_load_routine(block, 4, 0, 0, &codegen_mem_load_long_miss, &codegen_mem_load_long_misaligned);
    codegen_mem_load_quad = routine_start(block, 0x100);
    build_load_routine(block, 8, 0, 0, &codegen_mem_load_quad_miss, &codegen_mem_load_quad_misaligned);
    codegen_mem_load_xmm = routine_start(block, 0x80);
    build_xmm_load_routine(block);
    codegen_mem_load_single = routine_start(block, 0x100);
    build_load_routine(block, 4, 1, 0, &codegen_mem_load_single_miss, &codegen_mem_load_single_misaligned);
    codegen_mem_load_double = routine_start(block, 0x100);
    build_load_routine(block, 8, 1, 0, &codegen_mem_load_double_miss, &codegen_mem_load_double_misaligned);
    codegen_mem_load_word_ea = routine_start(block, 0xc0);
    build_load_routine(block, 2, 0, 1, NULL, NULL);
    codegen_mem_load_long_ea = routine_start(block, 0xc0);
    build_load_routine(block, 4, 0, 1, NULL, NULL);

    codegen_mem_store_byte = routine_start(block, 0x100);
    build_store_routine(block, 1, 0);
    codegen_mem_store_word = routine_start(block, 0x140);
    build_store_routine(block, 2, 0);
    codegen_mem_store_long = routine_start(block, 0x140);
    build_store_routine(block, 4, 0);
    codegen_mem_store_quad = routine_start(block, 0x140);
    build_store_routine(block, 8, 0);
    codegen_mem_store_xmm = routine_start(block, 0x80);
    build_xmm_store_routine(block);
    codegen_mem_store_single = routine_start(block, 0x140);
    build_store_routine(block, 4, 1);
    codegen_mem_store_double = routine_start(block, 0x140);
    build_store_routine(block, 8, 1);
    void *const late[LATE_ROUTINES] = {
        codegen_mem_load_byte, codegen_mem_load_word, codegen_mem_load_long, codegen_mem_load_quad,
        codegen_mem_load_single, codegen_mem_load_double, codegen_mem_store_byte, codegen_mem_store_word,
        codegen_mem_store_long, codegen_mem_store_quad, codegen_mem_store_single, codegen_mem_store_double
    };

    codegen_late_routines_init(block, late);
}

/*The REP routines need most of the host registers, R8-R15 included, which
  the general emitters do not take, so they use these encoders. Every memory
  operand is [base + disp32], and every branch has a 32-bit displacement, so
  a routine may run across code chunks.*/
static void
rx_bytes(codeblock_t *block, const uint8_t *b, int n)
{
    codegen_alloc_bytes(block, n);
    for (int c = 0; c < n; c++)
        codegen_addbyte(block, b[c]);
}

/*Operand-size prefix, REX and opcode for an instruction with ModRM reg field
  reg and rm register or base rm. op is one byte, or 0x0fxx for two.*/
static int
rx_head(uint8_t *b, int p66, int w, int reg, int rm, uint16_t op)
{
    int     n   = 0;
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((rm & 8) ? 1 : 0);

    if (p66)
        b[n++] = 0x66;
    if (rex != 0x40)
        b[n++] = rex;
    if (op > 0xff)
        b[n++] = op >> 8;
    b[n++] = op & 0xff;
    return n;
}

/*op reg, rm with a register rm*/
static void
rx_rr(codeblock_t *block, int p66, int w, uint16_t op, int reg, int rm)
{
    uint8_t b[8];
    int     n = rx_head(b, p66, w, reg, rm, op);

    b[n++] = 0xc0 | ((reg & 7) << 3) | (rm & 7);
    rx_bytes(block, b, n);
}

/*op reg, [base + disp]*/
static void
rx_rm(codeblock_t *block, int p66, int w, uint16_t op, int reg, int base, int32_t disp)
{
    uint8_t b[16];
    int     n = rx_head(b, p66, w, reg, base, op);

    if ((disp == 0) && ((base & 7) != 5)) {
        b[n++] = ((reg & 7) << 3) | (base & 7);
        if ((base & 7) == 4)
            b[n++] = 0x24; /*SIB with no index, for RSP and R12*/
        rx_bytes(block, b, n);
    } else if ((disp >= -128) && (disp <= 127)) {
        b[n++] = 0x40 | ((reg & 7) << 3) | (base & 7);
        if ((base & 7) == 4)
            b[n++] = 0x24; /*SIB with no index, for RSP and R12*/
        b[n++] = (uint8_t) (int8_t) disp;
        rx_bytes(block, b, n);
    } else {
        b[n++] = 0x80 | ((reg & 7) << 3) | (base & 7);
        if ((base & 7) == 4)
            b[n++] = 0x24; /*SIB with no index, for RSP and R12*/
        memcpy(&b[n], &disp, 4);
        rx_bytes(block, b, n + 4);
    }
}

/*Group-1 ALU op on a register with a 32-bit (or sign-extended 8-bit) immediate:
  ext 0 ADD, 1 OR, 4 AND, 5 SUB, 7 CMP*/
static void
rx_alu_ri(codeblock_t *block, int w, int ext, int rm, uint32_t imm)
{
    uint8_t b[12];

    if (((int32_t) imm >= -128) && ((int32_t) imm <= 127)) {
        int n = rx_head(b, 0, w, 0, rm, 0x83);

        b[n++] = 0xc0 | (ext << 3) | (rm & 7);
        b[n++] = (uint8_t) (int8_t) (int32_t) imm;
        rx_bytes(block, b, n);
    } else {
        int n = rx_head(b, 0, w, 0, rm, 0x81);

        b[n++] = 0xc0 | (ext << 3) | (rm & 7);
        memcpy(&b[n], &imm, 4);
        rx_bytes(block, b, n + 4);
    }
}

/*Group-1 ALU op on a 32-bit memory operand with a 32-bit immediate*/
static void
rx_alu_mi(codeblock_t *block, int ext, int base, int32_t disp, uint32_t imm)
{
    uint8_t b[16];
    int     n = rx_head(b, 0, 0, 0, base, 0x81);

    b[n++] = 0x80 | (ext << 3) | (base & 7);
    if ((base & 7) == 4)
        b[n++] = 0x24;
    memcpy(&b[n], &disp, 4);
    memcpy(&b[n + 4], &imm, 4);
    rx_bytes(block, b, n + 8);
}

/*TEST byte [base + disp], imm*/
static void
rx_testb_mi(codeblock_t *block, int base, int32_t disp, uint8_t imm)
{
    uint8_t b[16];
    int     n = rx_head(b, 0, 0, 0, base, 0xf6);

    b[n++] = 0x80 | (base & 7);
    if ((base & 7) == 4)
        b[n++] = 0x24;
    memcpy(&b[n], &disp, 4);
    b[n + 4] = imm;
    rx_bytes(block, b, n + 5);
}

/*TEST reg32, imm32*/
static void
rx_test_ri(codeblock_t *block, int rm, uint32_t imm)
{
    uint8_t b[12];
    int     n = rx_head(b, 0, 0, 0, rm, 0xf7);

    b[n++] = 0xc0 | (rm & 7);
    memcpy(&b[n], &imm, 4);
    rx_bytes(block, b, n + 4);
}

/*Shift reg32 by an immediate: ext 4 SHL, 5 SHR*/
static void
rx_shift_ri(codeblock_t *block, int ext, int rm, uint8_t imm)
{
    uint8_t b[8];
    int     n = rx_head(b, 0, 0, 0, rm, 0xc1);

    b[n++] = 0xc0 | (ext << 3) | (rm & 7);
    b[n++] = imm;
    rx_bytes(block, b, n);
}

/*MOV reg32, imm32*/
static void
rx_mov_ri(codeblock_t *block, int rm, uint32_t imm)
{
    uint8_t b[8];
    int     n = 0;

    if (rm & 8)
        b[n++] = 0x41;
    b[n++] = 0xb8 | (rm & 7);
    memcpy(&b[n], &imm, 4);
    rx_bytes(block, b, n + 4);
}

/*MOV reg64, imm64*/
static void
rx_mov_ri64(codeblock_t *block, int rm, uint64_t imm)
{
    uint8_t b[12];

    b[0] = 0x48 | ((rm & 8) ? 1 : 0);
    b[1] = 0xb8 | (rm & 7);
    memcpy(&b[2], &imm, 8);
    rx_bytes(block, b, 10);
}

static void
rx_push(codeblock_t *block, int reg)
{
    uint8_t b[2] = { 0x41, 0x50 | (reg & 7) };

    if (reg & 8)
        rx_bytes(block, b, 2);
    else
        rx_bytes(block, &b[1], 1);
}
static void
rx_pop(codeblock_t *block, int reg)
{
    uint8_t b[2] = { 0x41, 0x58 | (reg & 7) };

    if (reg & 8)
        rx_bytes(block, b, 2);
    else
        rx_bytes(block, &b[1], 1);
}

#    define RX_CC_B  0x2
#    define RX_CC_NB 0x3
#    define RX_CC_Z  0x4
#    define RX_CC_NZ 0x5
#    define RX_CC_BE 0x6
#    define RX_CC_A  0x7
#    define RX_CC_S  0x8
#    define RX_CC_NS 0x9
#    define RX_CC_L  0xc

/*Jcc rel32 to a target set later with rx_patch*/
static int32_t *
rx_jcc(codeblock_t *block, int cc)
{
    uint8_t b[6] = { 0x0f, 0x80 | cc, 0, 0, 0, 0 };

    rx_bytes(block, b, 6);
    return (int32_t *) &block_write_data[block_pos - 4];
}
/*JMP rel32 to a target set later with rx_patch*/
static int32_t *
rx_jmp(codeblock_t *block)
{
    uint8_t b[5] = { 0xe9, 0, 0, 0, 0 };

    rx_bytes(block, b, 5);
    return (int32_t *) &block_write_data[block_pos - 4];
}
static void
rx_patch(int32_t *p, void *dest)
{
    *p = (int32_t) ((intptr_t) dest - ((intptr_t) p + 4));
}
static void *
rx_here(void)
{
    return &block_write_data[block_pos];
}

#    define RX_CNT     REG_R8
#    define RX_SRC     REG_R9
#    define RX_DST     REG_R10
#    define RX_CYCLES  REG_R11
#    define RX_END     REG_R12
#    define RX_STEP    REG_R13
#    define RX_ELEMCYC REG_R14
#    define RX_SEG     REG_R15
#    define RX_SLOW    REG_RBX

#    define RX_MAX_PATCH 24

/*Displacement of a cpu_state field from RBP, which points 128 bytes in*/
static int32_t
rx_state(void *p)
{
    return (int32_t) ((uintptr_t) p - (uintptr_t) &cpu_state) - 128;
}

/*op reg, [base + (index << scale)]*/
static void
rx_rm_index(codeblock_t *block, int p66, int w, uint16_t op, int reg, int base, int index, int scale)
{
    uint8_t b[12];
    int     n   = 0;
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index & 8) ? 2 : 0) | ((base & 8) ? 1 : 0);

    if (p66)
        b[n++] = 0x66;
    if (rex != 0x40)
        b[n++] = rex;
    if (op > 0xff)
        b[n++] = op >> 8;
    b[n++] = op & 0xff;
    b[n++] = 0x44 | ((reg & 7) << 3); /*SIB and an 8-bit displacement of 0*/
    b[n++] = (scale << 6) | ((index & 7) << 3) | (base & 7);
    b[n++] = 0;
    rx_bytes(block, b, n);
}

/*op reg, [p] for a global p: RBP-relative when in reach, as globals in the
  image next to cpu_state are, otherwise through R11*/
static void
lx_abs(codeblock_t *block, int p66, int w, uint16_t op, int reg, void *p)
{
    intptr_t disp = (intptr_t) p - ((intptr_t) &cpu_state + 128);

    if (disp == (int32_t) disp)
        rx_rm(block, p66, w, op, reg, REG_RBP, (int32_t) disp);
    else {
        rx_mov_ri64(block, REG_R11, (uint64_t) (uintptr_t) p);
        rx_rm(block, p66, w, op, reg, REG_R11, 0);
    }
}

/*op reg, [p + index*(1<<scale)] for a global array p: single RBP-relative
  SIB+disp32 instruction when within +-2 GB of &cpu_state + 128, otherwise
  through R11. index must not be REG_RSP.*/
static void
lx_abs_index(codeblock_t *block, int p66, int w, uint16_t op, int reg, void *p, int index, int scale)
{
    intptr_t disp = (intptr_t) p - ((intptr_t) &cpu_state + 128);

    if (disp == (int32_t) disp) {
        uint8_t b[12];
        int     n   = 0;
        int32_t d32 = (int32_t) disp;
        uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index & 8) ? 2 : 0);

        if (p66)
            b[n++] = 0x66;
        if (rex != 0x40)
            b[n++] = rex;
        if (op > 0xff)
            b[n++] = op >> 8;
        b[n++] = op & 0xff;
        b[n++] = 0x84 | ((reg & 7) << 3); /*mod=2 (disp32), rm=4 (SIB)*/
        b[n++] = (scale << 6) | ((index & 7) << 3) | (REG_RBP & 7);
        memcpy(&b[n], &d32, 4);
        n += 4;
        rx_bytes(block, b, n);
    } else {
        rx_mov_ri64(block, REG_R11, (uint64_t) (uintptr_t) p);
        rx_rm_index(block, p66, w, op, reg, REG_R11, index, scale);
    }
}

/*In - the address in ECX (loads) or EDI (stores), where a block has it by
       now, a store's data as for routine
  Out - as routine*/
void *
codegen_build_late_routine(codeblock_t *block, void *routine, int kind, int size)
{
    const x86seg *seg      = (kind == LATE_DS) ? &cpu_state.seg_ds : &cpu_state.seg_ss;
    int           addr_reg = REG_EDI;
    void         *tracked  = NULL;
    int32_t      *fault[2];
    void         *entry;

    if (routine == codegen_mem_store_byte)
        tracked = codegen_mem_store_byte_tracked;
    else if (routine == codegen_mem_store_word)
        tracked = codegen_mem_store_word_tracked;
    else if (routine == codegen_mem_store_long)
        tracked = codegen_mem_store_long_tracked;
    else if ((routine != codegen_mem_store_quad) && (routine != codegen_mem_store_single) && (routine != codegen_mem_store_double))
        addr_reg = REG_ECX;

    entry = routine_start(block, 0xa0);
    if (codegen_late_rout_start == NULL)
        codegen_late_rout_start = entry;
    rx_rm(block, 0, 0, 0x3b, addr_reg, REG_RBP, rx_state((void *) &seg->limit_low));
    fault[0] = rx_jcc(block, RX_CC_B);
    if (kind == LATE_SS_TOP) {
        rx_alu_ri(block, 0, 7, addr_reg, ~(size - 1));
        fault[1] = rx_jcc(block, RX_CC_A);
    }
    if (tracked) {
        /*Above the pages the _hi table never holds the block's lookup was
          the routine's own*/
        rx_alu_ri(block, 0, 7, addr_reg, LOOKUP_HI_FIRST << 12);
        rx_patch(rx_jcc(block, RX_CC_NB), tracked);
    }
    host_x86_MOV32_REG_REG(block, REG_ESI, addr_reg);
    host_x86_JMP(block, routine);

    for (int c = 0; c < ((kind == LATE_SS_TOP) ? 2 : 1); c++)
        rx_patch(fault[c], rx_here());
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
#    if _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (kind == LATE_DS) ? (void *) x86gpf : (void *) x86ss);
#    if _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#    else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#    endif
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);
    return entry;
}

static void
rx_load_regs(codeblock_t *block, int is_stos, int a32)
{
    uint16_t op = a32 ? 0x8b : 0x0fb7; /*MOV or MOVZX from a word*/

    rx_rm(block, 0, 0, op, RX_CNT, REG_RBP, rx_state(a32 ? (void *) &ECX : (void *) &CX));
    if (!is_stos)
        rx_rm(block, 0, 0, op, RX_SRC, REG_RBP, rx_state(a32 ? (void *) &ESI : (void *) &SI));
    rx_rm(block, 0, 0, op, RX_DST, REG_RBP, rx_state(a32 ? (void *) &EDI : (void *) &DI));
    rx_rm(block, 0, 0, 0x8b, RX_CYCLES, REG_RBP, rx_state(&cpu_state._cycles));
}

static void
rx_writeback(codeblock_t *block, int is_stos, int a32)
{
    int p66 = !a32;

    rx_rm(block, p66, 0, 0x89, RX_CNT, REG_RBP, rx_state(a32 ? (void *) &ECX : (void *) &CX));
    if (!is_stos)
        rx_rm(block, p66, 0, 0x89, RX_SRC, REG_RBP, rx_state(a32 ? (void *) &ESI : (void *) &SI));
    rx_rm(block, p66, 0, 0x89, RX_DST, REG_RBP, rx_state(a32 ? (void *) &EDI : (void *) &DI));
    rx_rm(block, 0, 0, 0x89, RX_CYCLES, REG_RBP, rx_state(&cpu_state._cycles));
}

/*EAX = min(EAX, ECX), unsigned*/
static void
rx_min(codeblock_t *block)
{
    rx_rr(block, 0, 0, 0x39, REG_RCX, REG_RAX);   /*CMP EAX, ECX*/
    rx_rr(block, 0, 0, 0x0f47, REG_RAX, REG_RCX); /*CMOVA EAX, ECX*/
}

/*Sets RX_SLOW if the segment at [base + disp] has the base of a null
  selector (FFFFFFFFh: the interpreter's null_sel check decides) or would
  fail its not-present check, and for the segment written its
  writability check (SEG_NOT_WRITABLE: writable bit clear, or a code segment
  in protected mode), using EDX = (msw & 1) && !(eflags & VM)*/
static void
rx_seg_check(codeblock_t *block, int base, int32_t disp, int write)
{
    int32_t *skip;

    rx_alu_mi(block, 7, base, disp + (int32_t) offsetof(x86seg, base), 0xffffffff);
    skip = rx_jcc(block, RX_CC_NZ);
    rx_alu_ri(block, 0, 1, RX_SLOW, 1);
    rx_patch(skip, rx_here());
    rx_testb_mi(block, base, disp + (int32_t) offsetof(x86seg, access), 0x80);
    skip = rx_jcc(block, RX_CC_NZ);
    rx_rr(block, 0, 0, 0x09, REG_RDX, RX_SLOW); /*OR EBX, EDX*/
    rx_patch(skip, rx_here());
    if (write) {
        rx_testb_mi(block, base, disp + (int32_t) offsetof(x86seg, access), 0x02);
        skip = rx_jcc(block, RX_CC_NZ);
        rx_alu_ri(block, 0, 1, RX_SLOW, 1);
        rx_patch(skip, rx_here());
        rx_testb_mi(block, base, disp + (int32_t) offsetof(x86seg, access), 0x08);
        skip = rx_jcc(block, RX_CC_Z);
        rx_rr(block, 0, 0, 0x09, REG_RDX, RX_SLOW); /*OR EBX, EDX*/
        rx_patch(skip, rx_here());
    }
}

/*Forward run: clamp EAX to the elements left in the page at lin_reg*/
static void
rx_page_room_fwd(codeblock_t *block, int lin_reg, int shift)
{
    rx_rr(block, 0, 0, 0x89, lin_reg, REG_RCX);
    rx_rr(block, 0, 0, 0xf7, 2, REG_RCX); /*NOT ECX*/
    rx_alu_ri(block, 0, 4, REG_RCX, 0xfff);
    rx_alu_ri(block, 0, 0, REG_RCX, 1);
    if (shift)
        rx_shift_ri(block, 5, REG_RCX, shift);
    rx_min(block);
}

/*Backward run: clamp EAX to the elements down to the start of the page at
  lin_reg*/
static void
rx_page_room_bwd(codeblock_t *block, int lin_reg, int shift)
{
    rx_rr(block, 0, 0, 0x89, lin_reg, REG_RCX);
    rx_alu_ri(block, 0, 4, REG_RCX, 0xfff);
    if (shift)
        rx_shift_ri(block, 5, REG_RCX, shift);
    rx_alu_ri(block, 0, 0, REG_RCX, 1);
    rx_min(block);
}

/*Forward run: clamp EAX to the elements before the offset in off_reg wraps.
  Zero if the first element already straddles the wrap.*/
static void
rx_offset_room_fwd(codeblock_t *block, int off_reg, int shift, int a32)
{
    if (a32) {
        int32_t *nonzero;

        rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
        rx_rr(block, 0, 0, 0xf7, 3, REG_RCX); /*NEG ECX*/
        if (shift)
            rx_shift_ri(block, 5, REG_RCX, shift);
        /*Offset 0 has the whole 4 GB ahead of it*/
        rx_rr(block, 0, 0, 0x85, off_reg, off_reg);
        nonzero = rx_jcc(block, RX_CC_NZ);
        rx_rr(block, 0, 0, 0x89, RX_CNT, REG_RCX);
        rx_patch(nonzero, rx_here());
    } else {
        rx_mov_ri(block, REG_RCX, 0x10000);
        rx_rr(block, 0, 0, 0x29, off_reg, REG_RCX); /*SUB ECX, off_reg*/
        if (shift)
            rx_shift_ri(block, 5, REG_RCX, shift);
    }
    rx_min(block);
}

/*Backward run: clamp EAX to the elements down to offset 0, and branch to the
  slow path if the first element straddles the top of the offset range*/
static void
rx_offset_room_bwd(codeblock_t *block, int off_reg, int shift, int a32, int32_t **slow, int *nr_slow)
{
    int size = 1 << shift;

    rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
    if (shift)
        rx_shift_ri(block, 5, REG_RCX, shift);
    rx_alu_ri(block, 0, 0, REG_RCX, 1);
    rx_min(block);
    if (size > 1) {
        rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
        rx_alu_ri(block, 0, 0, REG_RCX, size - 1);
        if (a32)
            slow[(*nr_slow)++] = rx_jcc(block, RX_CC_B); /*carry out of bit 31*/
        else {
            rx_shift_ri(block, 5, REG_RCX, 16);
            slow[(*nr_slow)++] = rx_jcc(block, RX_CC_NZ);
        }
    }
}

/*Branches to the slow path unless every element of the run lies inside the
  segment's limits. EDX = run length in bytes.*/
static void
rx_limit_check(codeblock_t *block, int off_reg, int base, int32_t disp, int size, int32_t **slow, int *nr_slow)
{
    int32_t  limit_low  = disp + (int32_t) offsetof(x86seg, limit_low);
    int32_t  limit_high = disp + (int32_t) offsetof(x86seg, limit_high);
    int32_t *bwd;
    int32_t *done;

    rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
    bwd = rx_jcc(block, RX_CC_S);
    rx_rm(block, 0, 0, 0x3b, off_reg, base, limit_low); /*CMP off_reg, limit_low*/
    slow[(*nr_slow)++] = rx_jcc(block, RX_CC_B);
    rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
    rx_rr(block, 0, 0, 0x01, REG_RDX, REG_RCX);
    rx_alu_ri(block, 0, 5, REG_RCX, 1);
    rx_rm(block, 0, 0, 0x3b, REG_RCX, base, limit_high);
    slow[(*nr_slow)++] = rx_jcc(block, RX_CC_A);
    done = rx_jmp(block);

    rx_patch(bwd, rx_here());
    rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
    rx_rr(block, 0, 0, 0x29, REG_RDX, REG_RCX);
    rx_alu_ri(block, 0, 0, REG_RCX, size);
    rx_rm(block, 0, 0, 0x3b, REG_RCX, base, limit_low);
    slow[(*nr_slow)++] = rx_jcc(block, RX_CC_B);
    rx_rr(block, 0, 0, 0x89, off_reg, REG_RCX);
    rx_alu_ri(block, 0, 0, REG_RCX, size - 1);
    rx_rm(block, 0, 0, 0x3b, REG_RCX, base, limit_high);
    slow[(*nr_slow)++] = rx_jcc(block, RX_CC_A);

    rx_patch(done, rx_here());
}

/*off_reg += delta_reg, kept to 16 bits with 16-bit addressing*/
static void
rx_step_offset(codeblock_t *block, int off_reg, int delta_reg, int a32)
{
    rx_rr(block, 0, 0, 0x01, delta_reg, off_reg);
    if (!a32)
        rx_rr(block, 0, 0, 0x0fb7, off_reg, off_reg); /*MOVZX off_reg, off_reg16*/
}

/*host = lookup[lin >> 12] + lin for the linear address in lin_reg (RSI or
  RDI), branching to the slow path when the entry is -1. Uses ECX and RDX.*/
static void
rx_lookup(codeblock_t *block, int lin_reg, uintptr_t *lookup, int32_t **slow, int *nr_slow)
{
    static const uint8_t load[4] = { 0x48, 0x8b, 0x14, 0xca }; /*MOV RDX, [RDX + RCX*8]*/

    rx_rr(block, 0, 0, 0x89, lin_reg, REG_RCX);
    rx_shift_ri(block, 5, REG_RCX, 12);
    rx_mov_ri64(block, REG_RDX, (uint64_t) (uintptr_t) lookup);
    rx_bytes(block, load, 4);
    rx_alu_ri(block, 1, 7, REG_RDX, 0xffffffff);
    slow[(*nr_slow)++] = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 1, 0x01, REG_RDX, lin_reg); /*ADD lin_reg, RDX*/
}

static void
rx_epilogue(codeblock_t *block)
{
    static const uint8_t ret = 0xc3;

    rx_alu_ri(block, 1, 0, REG_RSP, 0x20);
    rx_pop(block, REG_R15);
    rx_pop(block, REG_R14);
    rx_pop(block, REG_R13);
    rx_pop(block, REG_R12);
    rx_pop(block, REG_RBX);
    rx_bytes(block, &ret, 1);
}

/*In-line forward memcpy for 1..4096 bytes using volatile XMM0..XMM3 / GP
  registers. For 1..64 bytes, all loads precede all stores so backward overlap
  (RSI >= RDI) is exact and only forward overlap (0 <= (RDI - RSI) < RCX) falls
  back to REP MOVSB. For > 64 bytes, a 64-byte unrolled SSE2 loop + overlapping
  64-byte tail avoids hardware REP MOVSB microcode startup latency whenever
  disjoint or backward-separated by >= 64 bytes; tighter overlaps fall through
  to REP MOVSB for exact byte-by-byte semantics.
  16..32 bytes (dominant copy size) is straight-line fall-through with zero
  taken branches; when inline_ret is set, each completed copy returns directly
  (XOR EAX, EAX; RET) instead of jumping to a shared epilogue.
  In:  RSI = host src, RDI = host dst, RCX = byte count (1..4096).
  Out: falls through to REP MOVSB only on overlapping copies; else returns 0
       (inline_ret) or jumps to done_out (patched by caller).
  Clobbers RAX, RDX, XMM0..XMM3 (all volatile on Win64 & SysV), plus RSI/RDI/RCX
  when > 64 bytes.*/
static void
rx_emit_small_memcpy(codeblock_t *block, int shift, int32_t **done_out, int *nr_done, int inline_ret)
{
    static const uint8_t ret                = 0xc3;
    static const uint8_t lea_eax_rcx_m16[3] = { 0x8d, 0x41, 0xf0 };                   /*LEA EAX, [RCX-16]*/
    static const uint8_t movdqu_ld0[4]      = { 0xf3, 0x0f, 0x6f, 0x06 };             /*MOVDQU XMM0, [RSI]*/
    static const uint8_t movdqu_ld16_x1[5]  = { 0xf3, 0x0f, 0x6f, 0x4e, 0x10 };       /*MOVDQU XMM1, [RSI+16]*/
    static const uint8_t movdqu_ld32_x2[5]  = { 0xf3, 0x0f, 0x6f, 0x56, 0x20 };       /*MOVDQU XMM2, [RSI+32]*/
    static const uint8_t movdqu_ld48_x3[5]  = { 0xf3, 0x0f, 0x6f, 0x5e, 0x30 };       /*MOVDQU XMM3, [RSI+48]*/
    static const uint8_t movdqu_ldm64_x0[6] = { 0xf3, 0x0f, 0x6f, 0x44, 0x0e, 0xc0 }; /*MOVDQU XMM0, [RSI+RCX-64]*/
    static const uint8_t movdqu_ldm48_x1[6] = { 0xf3, 0x0f, 0x6f, 0x4c, 0x0e, 0xd0 }; /*MOVDQU XMM1, [RSI+RCX-48]*/
    static const uint8_t movdqu_ldm32_x2[6] = { 0xf3, 0x0f, 0x6f, 0x54, 0x0e, 0xe0 }; /*MOVDQU XMM2, [RSI+RCX-32]*/
    static const uint8_t movdqu_ldm16_x3[6] = { 0xf3, 0x0f, 0x6f, 0x5c, 0x0e, 0xf0 }; /*MOVDQU XMM3, [RSI+RCX-16]*/
    static const uint8_t movdqu_ldm16_x1[6] = { 0xf3, 0x0f, 0x6f, 0x4c, 0x0e, 0xf0 }; /*MOVDQU XMM1, [RSI+RCX-16]*/
    static const uint8_t movdqu_st0[4]      = { 0xf3, 0x0f, 0x7f, 0x07 };             /*MOVDQU [RDI], XMM0*/
    static const uint8_t movdqu_st16_x1[5]  = { 0xf3, 0x0f, 0x7f, 0x4f, 0x10 };       /*MOVDQU [RDI+16], XMM1*/
    static const uint8_t movdqu_st32_x2[5]  = { 0xf3, 0x0f, 0x7f, 0x57, 0x20 };       /*MOVDQU [RDI+32], XMM2*/
    static const uint8_t movdqu_st48_x3[5]  = { 0xf3, 0x0f, 0x7f, 0x5f, 0x30 };       /*MOVDQU [RDI+48], XMM3*/
    static const uint8_t movdqu_stm64_x0[6] = { 0xf3, 0x0f, 0x7f, 0x44, 0x0f, 0xc0 }; /*MOVDQU [RDI+RCX-64], XMM0*/
    static const uint8_t movdqu_stm48_x1[6] = { 0xf3, 0x0f, 0x7f, 0x4c, 0x0f, 0xd0 }; /*MOVDQU [RDI+RCX-48], XMM1*/
    static const uint8_t movdqu_stm32_x2[6] = { 0xf3, 0x0f, 0x7f, 0x54, 0x0f, 0xe0 }; /*MOVDQU [RDI+RCX-32], XMM2*/
    static const uint8_t movdqu_stm16_x3[6] = { 0xf3, 0x0f, 0x7f, 0x5c, 0x0f, 0xf0 }; /*MOVDQU [RDI+RCX-16], XMM3*/
    static const uint8_t movdqu_stm16_x1[6] = { 0xf3, 0x0f, 0x7f, 0x4c, 0x0f, 0xf0 }; /*MOVDQU [RDI+RCX-16], XMM1*/
    static const uint8_t vmovdqu_ld0[4]     = { 0xc5, 0xfe, 0x6f, 0x06 };             /*VMOVDQU YMM0, [RSI]*/
    static const uint8_t vmovdqu_ld32_y1[5] = { 0xc5, 0xfe, 0x6f, 0x4e, 0x20 };       /*VMOVDQU YMM1, [RSI+32]*/
    static const uint8_t vmovdqu_st0[4]     = { 0xc5, 0xfe, 0x7f, 0x07 };             /*VMOVDQU [RDI], YMM0*/
    static const uint8_t vmovdqu_st32_y1[5] = { 0xc5, 0xfe, 0x7f, 0x4f, 0x20 };       /*VMOVDQU [RDI+32], YMM1*/
    static const uint8_t vmovdqu_ldm64[6]   = { 0xc5, 0xfe, 0x6f, 0x44, 0x0e, 0xc0 }; /*VMOVDQU YMM0, [RSI+RCX-64]*/
    static const uint8_t vmovdqu_ldm32[6]   = { 0xc5, 0xfe, 0x6f, 0x4c, 0x0e, 0xe0 }; /*VMOVDQU YMM1, [RSI+RCX-32]*/
    static const uint8_t vmovdqu_stm64[6]   = { 0xc5, 0xfe, 0x7f, 0x44, 0x0f, 0xc0 }; /*VMOVDQU [RDI+RCX-64], YMM0*/
    static const uint8_t vmovdqu_stm32[6]   = { 0xc5, 0xfe, 0x7f, 0x4c, 0x0f, 0xe0 }; /*VMOVDQU [RDI+RCX-32], YMM1*/
    static const uint8_t vzeroupper[3]      = { 0xc5, 0xf8, 0x77 };                   /*VZEROUPPER*/
    static const uint8_t mov64_ld0[3]       = { 0x48, 0x8b, 0x06 };                   /*MOV RAX, [RSI]*/
    static const uint8_t mov64_ldm8[5]      = { 0x48, 0x8b, 0x54, 0x0e, 0xf8 };       /*MOV RDX, [RSI+RCX-8]*/
    static const uint8_t mov64_st0[3]       = { 0x48, 0x89, 0x07 };                   /*MOV [RDI], RAX*/
    static const uint8_t mov64_stm8[5]      = { 0x48, 0x89, 0x54, 0x0f, 0xf8 };       /*MOV [RDI+RCX-8], RDX*/
    static const uint8_t mov32_ld0[2]       = { 0x8b, 0x06 };                         /*MOV EAX, [RSI]*/
    static const uint8_t mov32_ldm4[4]      = { 0x8b, 0x54, 0x0e, 0xfc };             /*MOV EDX, [RSI+RCX-4]*/
    static const uint8_t mov32_st0[2]       = { 0x89, 0x07 };                         /*MOV [RDI], EAX*/
    static const uint8_t mov32_stm4[4]      = { 0x89, 0x54, 0x0f, 0xfc };             /*MOV [RDI+RCX-4], EDX*/
    static const uint8_t mov16_ld0[3]       = { 0x66, 0x8b, 0x06 };                   /*MOV AX, [RSI]*/
    static const uint8_t mov8_ldm1[4]       = { 0x8a, 0x54, 0x0e, 0xff };             /*MOV DL, [RSI+RCX-1]*/
    static const uint8_t mov16_st0[3]       = { 0x66, 0x89, 0x07 };                   /*MOV [RDI], AX*/
    static const uint8_t mov8_stm1[4]       = { 0x88, 0x54, 0x0f, 0xff };             /*MOV [RDI+RCX-1], DL*/
    static const uint8_t mov8_ld0[2]        = { 0x8a, 0x06 };                         /*MOV AL, [RSI]*/
    static const uint8_t mov8_st0[2]        = { 0x88, 0x07 };                         /*MOV [RDI], AL*/
    int32_t *to_rep[4];
    int32_t *other_sizes;
    int32_t *copy_gt64;
    int32_t *copy_33_64;
    int32_t *lt8;
    int32_t *lt4 = NULL;
    int32_t *eq1 = NULL;
    void    *loop64;

    /*16..32 bytes straight-line fast path: (uint32_t)(RCX - 16) <= 16*/
    rx_bytes(block, lea_eax_rcx_m16, 3);
    rx_alu_ri(block, 0, 7, REG_RAX, 16);
    other_sizes = rx_jcc(block, RX_CC_A);
    /*Forward-overlap check only: reject if 0 <= (RDI - RSI) < RCX.
      Backward overlap (RSI > RDI) is exact because all loads precede all stores.*/
    rx_rr(block, 0, 1, 0x89, REG_RDI, REG_RAX);
    rx_rr(block, 0, 1, 0x29, REG_RSI, REG_RAX);
    rx_rr(block, 0, 1, 0x39, REG_RCX, REG_RAX);
    to_rep[0] = rx_jcc(block, RX_CC_B);
    rx_bytes(block, movdqu_ld0, 4);
    rx_bytes(block, movdqu_ldm16_x1, 6);
    rx_bytes(block, movdqu_st0, 4);
    rx_bytes(block, movdqu_stm16_x1, 6);
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*Other sizes: 1..15, 33..64, or >64 (64-byte unrolled SSE2 loop)*/
    rx_patch(other_sizes, rx_here());
    rx_alu_ri(block, 0, 7, REG_RCX, 64);
    copy_gt64 = rx_jcc(block, RX_CC_A);
    rx_rr(block, 0, 1, 0x89, REG_RDI, REG_RAX);
    rx_rr(block, 0, 1, 0x29, REG_RSI, REG_RAX);
    rx_rr(block, 0, 1, 0x39, REG_RCX, REG_RAX);
    to_rep[1] = rx_jcc(block, RX_CC_B);
    rx_alu_ri(block, 0, 7, REG_RCX, 32);
    copy_33_64 = rx_jcc(block, RX_CC_A);

    /*8..15 bytes*/
    rx_alu_ri(block, 0, 7, REG_RCX, 8);
    lt8 = rx_jcc(block, RX_CC_B);
    rx_bytes(block, mov64_ld0, 3);
    rx_bytes(block, mov64_ldm8, 5);
    rx_bytes(block, mov64_st0, 3);
    rx_bytes(block, mov64_stm8, 5);
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*33..64 bytes: load all before storing (2x 32B AVX2 or 4x 16B SSE2)*/
    rx_patch(copy_33_64, rx_here());
    if (codegen_has_avx2) {
        rx_bytes(block, vmovdqu_ld0, 4);
        rx_bytes(block, vmovdqu_ldm32, 6);
        rx_bytes(block, vmovdqu_st0, 4);
        rx_bytes(block, vmovdqu_stm32, 6);
        rx_bytes(block, vzeroupper, 3);
    } else {
        rx_bytes(block, movdqu_ld0, 4);
        rx_bytes(block, movdqu_ld16_x1, 5);
        rx_bytes(block, movdqu_ldm32_x2, 6);
        rx_bytes(block, movdqu_ldm16_x3, 6);
        rx_bytes(block, movdqu_st0, 4);
        rx_bytes(block, movdqu_st16_x1, 5);
        rx_bytes(block, movdqu_stm32_x2, 6);
        rx_bytes(block, movdqu_stm16_x3, 6);
    }
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*65..4096 bytes: 64-byte unrolled AVX2/SSE2 loop + final overlapping 64-byte tail.
      Reject forward overlap (0 <= RDI - RSI < RCX) and tight backward overlap
      (0 <= RSI - RDI < 64) to REP MOVSB.*/
    rx_patch(copy_gt64, rx_here());
    rx_rr(block, 0, 1, 0x89, REG_RDI, REG_RAX);
    rx_rr(block, 0, 1, 0x29, REG_RSI, REG_RAX);
    rx_rr(block, 0, 1, 0x39, REG_RCX, REG_RAX);
    to_rep[2] = rx_jcc(block, RX_CC_B);
    rx_rr(block, 0, 1, 0x89, REG_RSI, REG_RAX);
    rx_rr(block, 0, 1, 0x29, REG_RDI, REG_RAX);
    rx_alu_ri(block, 1, 7, REG_RAX, 64);
    to_rep[3] = rx_jcc(block, RX_CC_B);
    loop64    = rx_here();
    if (codegen_has_avx2) {
        rx_bytes(block, vmovdqu_ld0, 4);
        rx_bytes(block, vmovdqu_ld32_y1, 5);
        rx_bytes(block, vmovdqu_st0, 4);
        rx_bytes(block, vmovdqu_st32_y1, 5);
    } else {
        rx_bytes(block, movdqu_ld0, 4);
        rx_bytes(block, movdqu_ld16_x1, 5);
        rx_bytes(block, movdqu_ld32_x2, 5);
        rx_bytes(block, movdqu_ld48_x3, 5);
        rx_bytes(block, movdqu_st0, 4);
        rx_bytes(block, movdqu_st16_x1, 5);
        rx_bytes(block, movdqu_st32_x2, 5);
        rx_bytes(block, movdqu_st48_x3, 5);
    }
    rx_alu_ri(block, 1, 0, REG_RSI, 64);
    rx_alu_ri(block, 1, 0, REG_RDI, 64);
    rx_alu_ri(block, 1, 5, REG_RCX, 64);
    rx_alu_ri(block, 0, 7, REG_RCX, 64);
    rx_patch(rx_jcc(block, RX_CC_A), loop64);
    if (codegen_has_avx2) {
        rx_bytes(block, vmovdqu_ldm64, 6);
        rx_bytes(block, vmovdqu_ldm32, 6);
        rx_bytes(block, vmovdqu_stm64, 6);
        rx_bytes(block, vmovdqu_stm32, 6);
        rx_bytes(block, vzeroupper, 3);
    } else {
        rx_bytes(block, movdqu_ldm64_x0, 6);
        rx_bytes(block, movdqu_ldm48_x1, 6);
        rx_bytes(block, movdqu_ldm32_x2, 6);
        rx_bytes(block, movdqu_ldm16_x3, 6);
        rx_bytes(block, movdqu_stm64_x0, 6);
        rx_bytes(block, movdqu_stm48_x1, 6);
        rx_bytes(block, movdqu_stm32_x2, 6);
        rx_bytes(block, movdqu_stm16_x3, 6);
    }
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*4..7 bytes*/
    rx_patch(lt8, rx_here());
    if (shift < 2) {
        rx_alu_ri(block, 0, 7, REG_RCX, 4);
        lt4 = rx_jcc(block, RX_CC_B);
    }
    rx_bytes(block, mov32_ld0, 2);
    rx_bytes(block, mov32_ldm4, 4);
    rx_bytes(block, mov32_st0, 2);
    rx_bytes(block, mov32_stm4, 4);
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    if (shift < 2) {
        /*2..3 bytes*/
        rx_patch(lt4, rx_here());
        if (shift == 0) {
            rx_alu_ri(block, 0, 7, REG_RCX, 2);
            eq1 = rx_jcc(block, RX_CC_B);
        }
        rx_bytes(block, mov16_ld0, 3);
        rx_bytes(block, mov8_ldm1, 4);
        rx_bytes(block, mov16_st0, 3);
        rx_bytes(block, mov8_stm1, 4);
        if (inline_ret) {
            rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
            rx_bytes(block, &ret, 1);
        } else
            done_out[(*nr_done)++] = rx_jmp(block);

        if (shift == 0) {
            /*1 byte*/
            rx_patch(eq1, rx_here());
            rx_bytes(block, mov8_ld0, 2);
            rx_bytes(block, mov8_st0, 2);
            if (inline_ret) {
                rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
                rx_bytes(block, &ret, 1);
            } else
                done_out[(*nr_done)++] = rx_jmp(block);
        }
    }

    for (int c = 0; c < 4; c++)
        rx_patch(to_rep[c], rx_here());
}

/*In-line forward memset/fill for 1..4096 bytes using volatile XMM0/YMM0 and
  GP registers. Replaces hardware REP STOSD/STOSW/STOSB (which lack ERMSB for
  STOSD/STOSW on Skylake-X and incur ~35-45c microcode startup on small/medium
  fills) with branchless scalar/SSE2/AVX2 stores and a 64-byte unrolled loop +
  overlapping 64-byte tail for > 64 bytes.
  In:  RDI = host dst, RCX = byte count (1..4096, zero-extended),
       EAX = zero-extended element fill value (AL/AX/EAX).
  Out: handles ALL byte counts 1..4096 completely; returns 0 (inline_ret) or
       jumps to done_out / falls through on final path.
  Clobbers RAX, RCX, RDI, XMM0/YMM0 (all volatile on Win64 & SysV).*/
static void
rx_emit_fast_stos(codeblock_t *block, int shift, int32_t **done_out, int *nr_done, int inline_ret)
{
    static const uint8_t ret                 = 0xc3;
    static const uint8_t imul_bcast_b[6]     = { 0x69, 0xc0, 0x01, 0x01, 0x01, 0x01 }; /*IMUL EAX, EAX, 0x01010101*/
    static const uint8_t imul_bcast_w[6]     = { 0x69, 0xc0, 0x01, 0x00, 0x01, 0x00 }; /*IMUL EAX, EAX, 0x00010001*/
    static const uint8_t movd_x0_eax[4]      = { 0x66, 0x0f, 0x6e, 0xc0 };             /*MOVD XMM0, EAX*/
    static const uint8_t pshufd_x0_0[5]      = { 0x66, 0x0f, 0x70, 0xc0, 0x00 };       /*PSHUFD XMM0, XMM0, 0*/
    static const uint8_t vpbroadcastd_y0[5]  = { 0xc4, 0xe2, 0x7d, 0x58, 0xc0 };       /*VPBROADCASTD YMM0, XMM0*/
    static const uint8_t vmovdqu_st0[4]      = { 0xc5, 0xfe, 0x7f, 0x07 };             /*VMOVDQU [RDI], YMM0*/
    static const uint8_t vmovdqu_st32[5]     = { 0xc5, 0xfe, 0x7f, 0x47, 0x20 };       /*VMOVDQU [RDI+32], YMM0*/
    static const uint8_t vmovdqu_stm64[6]    = { 0xc5, 0xfe, 0x7f, 0x44, 0x0f, 0xc0 }; /*VMOVDQU [RDI+RCX-64], YMM0*/
    static const uint8_t vmovdqu_stm32[6]    = { 0xc5, 0xfe, 0x7f, 0x44, 0x0f, 0xe0 }; /*VMOVDQU [RDI+RCX-32], YMM0*/
    static const uint8_t vzeroupper[3]       = { 0xc5, 0xf8, 0x77 };                   /*VZEROUPPER*/
    static const uint8_t movdqu_st0[4]       = { 0xf3, 0x0f, 0x7f, 0x07 };             /*MOVDQU [RDI], XMM0*/
    static const uint8_t movdqu_st16[5]      = { 0xf3, 0x0f, 0x7f, 0x47, 0x10 };       /*MOVDQU [RDI+16], XMM0*/
    static const uint8_t movdqu_st32[5]      = { 0xf3, 0x0f, 0x7f, 0x47, 0x20 };       /*MOVDQU [RDI+32], XMM0*/
    static const uint8_t movdqu_st48[5]      = { 0xf3, 0x0f, 0x7f, 0x47, 0x30 };       /*MOVDQU [RDI+48], XMM0*/
    static const uint8_t movdqu_stm64[6]     = { 0xf3, 0x0f, 0x7f, 0x44, 0x0f, 0xc0 }; /*MOVDQU [RDI+RCX-64], XMM0*/
    static const uint8_t movdqu_stm48[6]     = { 0xf3, 0x0f, 0x7f, 0x44, 0x0f, 0xd0 }; /*MOVDQU [RDI+RCX-48], XMM0*/
    static const uint8_t movdqu_stm32[6]     = { 0xf3, 0x0f, 0x7f, 0x44, 0x0f, 0xe0 }; /*MOVDQU [RDI+RCX-32], XMM0*/
    static const uint8_t movdqu_stm16[6]     = { 0xf3, 0x0f, 0x7f, 0x44, 0x0f, 0xf0 }; /*MOVDQU [RDI+RCX-16], XMM0*/
    static const uint8_t movq_rax_x0[5]      = { 0x66, 0x48, 0x0f, 0x7e, 0xc0 };       /*MOVQ RAX, XMM0*/
    static const uint8_t mov64_st0[3]        = { 0x48, 0x89, 0x07 };                   /*MOV [RDI], RAX*/
    static const uint8_t mov64_stm8[5]       = { 0x48, 0x89, 0x44, 0x0f, 0xf8 };       /*MOV [RDI+RCX-8], RAX*/
    static const uint8_t mov32_st0[2]        = { 0x89, 0x07 };                         /*MOV [RDI], EAX*/
    static const uint8_t mov32_stm4[4]       = { 0x89, 0x44, 0x0f, 0xfc };             /*MOV [RDI+RCX-4], EAX*/
    static const uint8_t mov16_st0[3]        = { 0x66, 0x89, 0x07 };                   /*MOV [RDI], AX*/
    static const uint8_t mov8_stm1[4]        = { 0x88, 0x44, 0x0f, 0xff };             /*MOV [RDI+RCX-1], AL*/
    static const uint8_t mov8_st0[2]         = { 0x88, 0x07 };                         /*MOV [RDI], AL*/
    int32_t *gt64;
    int32_t *lt16;
    int32_t *b33_64;
    int32_t *lt8;
    void    *loop64;

    if (shift == 0)
        rx_bytes(block, imul_bcast_b, 6);
    else if (shift == 1)
        rx_bytes(block, imul_bcast_w, 6);
    rx_bytes(block, movd_x0_eax, 4);
    rx_bytes(block, pshufd_x0_0, 5);

    rx_alu_ri(block, 0, 7, REG_RCX, 64);
    gt64 = rx_jcc(block, RX_CC_A);
    rx_alu_ri(block, 0, 7, REG_RCX, 16);
    lt16 = rx_jcc(block, RX_CC_B);
    rx_alu_ri(block, 0, 7, REG_RCX, 32);
    b33_64 = rx_jcc(block, RX_CC_A);

    /*16..32 bytes*/
    rx_bytes(block, movdqu_st0, 4);
    rx_bytes(block, movdqu_stm16, 6);
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*33..64 bytes*/
    rx_patch(b33_64, rx_here());
    if (codegen_has_avx2) {
        rx_bytes(block, vpbroadcastd_y0, 5);
        rx_bytes(block, vmovdqu_st0, 4);
        rx_bytes(block, vmovdqu_stm32, 6);
        rx_bytes(block, vzeroupper, 3);
    } else {
        rx_bytes(block, movdqu_st0, 4);
        rx_bytes(block, movdqu_st16, 5);
        rx_bytes(block, movdqu_stm32, 6);
        rx_bytes(block, movdqu_stm16, 6);
    }
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*65..4096 bytes: 64-byte unrolled AVX2/SSE2 loop + branchless overlapping 64-byte tail*/
    rx_patch(gt64, rx_here());
    if (codegen_has_avx2)
        rx_bytes(block, vpbroadcastd_y0, 5);
    loop64 = rx_here();
    if (codegen_has_avx2) {
        rx_bytes(block, vmovdqu_st0, 4);
        rx_bytes(block, vmovdqu_st32, 5);
    } else {
        rx_bytes(block, movdqu_st0, 4);
        rx_bytes(block, movdqu_st16, 5);
        rx_bytes(block, movdqu_st32, 5);
        rx_bytes(block, movdqu_st48, 5);
    }
    rx_alu_ri(block, 1, 0, REG_RDI, 64);
    rx_alu_ri(block, 1, 5, REG_RCX, 64);
    rx_alu_ri(block, 0, 7, REG_RCX, 64);
    rx_patch(rx_jcc(block, RX_CC_A), loop64);
    if (codegen_has_avx2) {
        rx_bytes(block, vmovdqu_stm64, 6);
        rx_bytes(block, vmovdqu_stm32, 6);
        rx_bytes(block, vzeroupper, 3);
    } else {
        rx_bytes(block, movdqu_stm64, 6);
        rx_bytes(block, movdqu_stm48, 6);
        rx_bytes(block, movdqu_stm32, 6);
        rx_bytes(block, movdqu_stm16, 6);
    }
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*1..15 bytes*/
    rx_patch(lt16, rx_here());
    rx_alu_ri(block, 0, 7, REG_RCX, 8);
    lt8 = rx_jcc(block, RX_CC_B);
    rx_bytes(block, movq_rax_x0, 5);
    rx_bytes(block, mov64_st0, 3);
    rx_bytes(block, mov64_stm8, 5);
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    } else
        done_out[(*nr_done)++] = rx_jmp(block);

    /*1..7 bytes*/
    rx_patch(lt8, rx_here());
    if (shift == 2) {
        /*STOSL: guaranteed exactly 4 bytes*/
        rx_bytes(block, mov32_st0, 2);
    } else {
        int32_t *lt4;

        rx_alu_ri(block, 0, 7, REG_RCX, 4);
        lt4 = rx_jcc(block, RX_CC_B);
        rx_bytes(block, mov32_st0, 2);
        rx_bytes(block, mov32_stm4, 4);
        if (inline_ret) {
            rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
            rx_bytes(block, &ret, 1);
        } else
            done_out[(*nr_done)++] = rx_jmp(block);

        rx_patch(lt4, rx_here());
        if (shift == 1) {
            /*STOSW: guaranteed exactly 2 bytes*/
            rx_bytes(block, mov16_st0, 3);
        } else {
            int32_t *eq1;

            rx_alu_ri(block, 0, 7, REG_RCX, 2);
            eq1 = rx_jcc(block, RX_CC_B);
            rx_bytes(block, mov16_st0, 3);
            rx_bytes(block, mov8_stm1, 4);
            if (inline_ret) {
                rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
                rx_bytes(block, &ret, 1);
            } else
                done_out[(*nr_done)++] = rx_jmp(block);

            rx_patch(eq1, rx_here());
            rx_bytes(block, mov8_st0, 2);
        }
    }
    if (inline_ret) {
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_bytes(block, &ret, 1);
    }
}

/*REP MOVS and REP STOS.
  In  - ECX (Windows) or EDI (System V) = source segment offset in cpu_state
        (bits 0-11), cycle limit (bits 12-23), cycles per element (bits 24-31)
  Out - EAX = 0 to carry on with the block, non-zero to leave it with
        cpu_state.pc set back to the instruction, or left at the next one,
        which the caller sets, after an SMI on the last element
  Preserves RBX, RBP and R12-R15; the caller saves RAX and RDX.

  Does what the interpreter's REP handlers in x86_ops_rep_dyn.h do: the same
  cycles per element, and the block ends at the same element when the string
  outlasts the cycle limit or the trap flag is set. Elements are copied in
  runs that stay inside one source page and one destination page, both with
  direct lookups, inside both segment limits and inside the cycle budget, so a
  run does exactly what the interpreter's fast path does for each element. A
  run is copied with the host's REP MOVS or REP STOS, whose result is that of
  copying one element at a time, overlaps included. Any other element goes
  through run_func, which runs the interpreter's loop for it and the elements
  after it up to the next one a run can copy, the end of the count or the
  cycle limit, and leaves the registers and the cycle count in cpu_state.*/
static void
build_rep_routine(codeblock_t *block, int is_stos, int shift, int a32, int (*run_func)(x86seg *seg, int32_t cycles_end))
{
    int      size      = 1 << shift;
    int32_t  es_disp   = rx_state(&cpu_state.seg_es);
    int32_t *slow[RX_MAX_PATCH];
    int      nr_slow   = 0;
    int32_t *to_done;
    int32_t *to_break[2];
    int32_t *to_abort;
    int32_t *to_set_pc;
    int32_t *to_smi;
    int32_t *branch;
    int32_t *branch2;
    int32_t *do_div;
    int32_t *do_div2;
    int32_t *have_run;
    void    *loop;
    void    *done_ret;
    void    *set_pc;

    /*Fast exit when ECX/CX == 0 (e.g. 4-byte-aligned memcpy's trailing
      REP MOVSB): no callee-saved pushes, no segment/flag checks, no writeback.*/
    rx_rm(block, 0, 0, a32 ? 0x8b : 0x0fb7, REG_RAX, REG_RBP, rx_state(a32 ? (void *) &ECX : (void *) &CX));
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    {
        static const uint8_t ret     = 0xc3;
        int32_t             *nonzero = rx_jcc(block, RX_CC_NZ);

        rx_bytes(block, &ret, 1); /*EAX is already 0*/
        rx_patch(nonzero, rx_here());
    }

    if (a32) {
        /*Zero-push flat-wide 32-bit single-page fast path: handles forward,
          aligned, non-trapped, wide DS/ES single-page copies/fills within
          the 486+ cycle budget using only volatile registers (no 5-reg
          push/pop, no movabs, no IMUL/DIV, no per-op segment walks; limit_low
          is checked explicitly against EDI/ESI and the single-page check
          guarantees no 32-bit wrap).*/
        static const uint8_t ret             = 0xc3;
        static const uint8_t movsb[2]        = { 0xf3, 0xa4 };
        static const uint8_t lea_r9d_3eax[4] = { 0x44, 0x8d, 0x0c, 0x40 }; /*LEA R9D, [RAX + RAX*2]*/
        const uint32_t       ds_off          = (uint32_t) ((uintptr_t) &cpu_state.seg_ds - (uintptr_t) &cpu_state);
        const uint32_t       expected_arg    = (is_stos ? 0u : ds_off) | (1000u << 12) | ((is_stos ? 4u : 3u) << 24);
        const uint32_t       max_count       = is_stos ? 251u : 334u;
        const uint32_t       wide_mask       = CPU_STATUS_PMODE | CPU_STATUS_V86
                                             | (is_stos ? 0u : CPU_STATUS_NOTWIDE0DS);
        int32_t             *fmiss[24];
        int                  nr_fmiss = 0;

        /*Save arg0 into R8D so slow fallback can restore it.*/
#    if _WIN64
        rx_rr(block, 0, 0, 0x89, REG_RCX, REG_R8);
#    else
        rx_rr(block, 0, 0, 0x89, REG_RDI, REG_R8);
#    endif

        /*1. Verify default DS segment (MOVS), 1000-cycle budget, and 486+
          elem_cycles (3 MOVS / 4 STOS) in one CMP, and count <= max_count
          (guarantees both exact cycle budget and bytes <= 4096).*/
        rx_alu_ri(block, 0, 7, REG_R8, expected_arg);
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_NZ);
        rx_alu_ri(block, 0, 7, REG_RAX, max_count);
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_A);

        /*2. Load EDI/ESI early (32-bit loads zero-extend into RDI/RSI) and
          immediately hoist writelookup2/readlookup2 using raw offset >> 12
          (zero seg.base dependency) so L2/L3 TLB misses overlap L1 checks.
          Keep results in RCX (write) and R9 (read) — never R11 (lx_abs scratch).*/
        rx_rm(block, 0, 0, 0x8b, REG_RDI, REG_RBP, rx_state(&EDI));
        if (!is_stos)
            rx_rm(block, 0, 0, 0x8b, REG_RSI, REG_RBP, rx_state(&ESI));
        rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RDX);
        rx_shift_ri(block, 5, REG_RDX, 12);
        lx_abs_index(block, 0, 1, 0x8b, REG_RCX, writelookup2, REG_RDX, 3);
        if (!is_stos) {
            rx_rr(block, 0, 0, 0x89, REG_RSI, REG_RDX);
            rx_shift_ri(block, 5, REG_RDX, 12);
            lx_abs_index(block, 0, 1, 0x8b, REG_R9, readlookup2, REG_RDX, 3);
        }

        /*3. Single combined L1 invariant check: PMODE && !V86 && wide ES (base==0,
          limit_high==0xffffffff, !null_sel, present writable data) && wide DS
          (for MOVS), DF == 0, trap == 0, cpu_dr_armed == 0, plus EDI/ESI >= limit_low.*/
        lx_abs(block, 0, 0, 0x0fb7, REG_RDX, &cpu_cur_status);
        rx_alu_ri(block, 0, 4, REG_RDX, wide_mask);
        rx_alu_ri(block, 0, 6, REG_RDX, CPU_STATUS_PMODE);
        rx_rm(block, 0, 0, 0x0b, REG_RDX, REG_RBP, rx_state(&cpu_state.seg_es.base));
        rx_rm(block, 0, 0, 0x8b, REG_R10, REG_RBP, rx_state(&cpu_state.seg_es.limit_high));
        rx_alu_ri(block, 0, 0, REG_R10, 1); /*0 iff limit_high == 0xffffffff*/
        rx_rr(block, 0, 0, 0x09, REG_R10, REG_RDX);
        rx_rm(block, 0, 0, 0x0b, REG_RDX, REG_RBP, rx_state(&cpu_state.seg_es.null_sel));
        rx_rm(block, 0, 0, 0x0fb6, REG_R10, REG_RBP, rx_state(&cpu_state.seg_es.access));
        rx_alu_ri(block, 0, 4, REG_R10, 0x9a);
        rx_alu_ri(block, 0, 6, REG_R10, 0x92);
        rx_rr(block, 0, 0, 0x09, REG_R10, REG_RDX);
        rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_RBP, rx_state(&cpu_state.flags));
        rx_alu_ri(block, 0, 4, REG_R10, D_FLAG);
        rx_rr(block, 0, 0, 0x09, REG_R10, REG_RDX);
        lx_abs(block, 0, 0, 0x0b, REG_RDX, &trap);
        lx_abs(block, 0, 0, 0x0b, REG_RDX, &cpu_dr_armed);
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_NZ);
        rx_rm(block, 0, 0, 0x3b, REG_RDI, REG_RBP, rx_state(&cpu_state.seg_es.limit_low));
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_B);
        if (!is_stos) {
            rx_rm(block, 0, 0, 0x3b, REG_RSI, REG_RBP, rx_state(&cpu_state.seg_ds.limit_low));
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_B);
        }

        /*4. Byte count, alignment (mem.c charges timing_misaligned), and
          single-page bounds (also guarantees no 32-bit wraparound).*/
        rx_rr(block, 0, 0, 0x89, REG_RAX, REG_R10);
        if (shift)
            rx_shift_ri(block, 4, REG_R10, shift);

        if (size > 1) {
            const uint32_t max_mis = is_stos ? 143u : 111u; /* floor(1000 / (elem + sides*3)) */
            int32_t       *aligned;

            rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RDX);
            if (!is_stos)
                rx_rr(block, 0, 0, 0x09, REG_RSI, REG_RDX);
            rx_test_ri(block, REG_RDX, size - 1);
            aligned = rx_jcc(block, RX_CC_Z);
            lx_abs(block, 0, 0, 0x8b, REG_RDX, &cpu_cyrix_alignment);
            rx_rr(block, 0, 0, 0x85, REG_RDX, REG_RDX);
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_NZ);
            lx_abs(block, 0, 0, 0x8b, REG_RDX, &timing_misaligned);
            rx_alu_ri(block, 0, 7, REG_RDX, 3);
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_A);
            rx_alu_ri(block, 0, 7, REG_RAX, max_mis);
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_A);
            rx_patch(aligned, rx_here());
        }
        /*(EDI & 0xfff) + bytes <= 0x1000*/
        rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RDX);
        rx_alu_ri(block, 0, 4, REG_RDX, 0xfff);
        rx_rr(block, 0, 0, 0x01, REG_R10, REG_RDX);
        rx_alu_ri(block, 0, 7, REG_RDX, 0x1000);
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_A);
        if (!is_stos) {
            /*(ESI & 0xfff) + bytes <= 0x1000*/
            rx_rr(block, 0, 0, 0x89, REG_RSI, REG_RDX);
            rx_alu_ri(block, 0, 4, REG_RDX, 0xfff);
            rx_rr(block, 0, 0, 0x01, REG_R10, REG_RDX);
            rx_alu_ri(block, 0, 7, REG_RDX, 0x1000);
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_A);
        }

        /*5. Consume preloaded TLB entries (RCX = write, R9 = read) and convert
          zero-extended flat linear addresses RDI/RSI to host pointers.*/
        rx_alu_ri(block, 1, 7, REG_RCX, 0xffffffffu);
        fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_Z);
        if (!is_stos) {
            rx_alu_ri(block, 1, 7, REG_R9, 0xffffffffu);
            fmiss[nr_fmiss++] = rx_jcc(block, RX_CC_Z);
            rx_rr(block, 0, 1, 0x01, REG_R9, REG_RSI); /*ADD RSI, R9*/
        }
        rx_rr(block, 0, 1, 0x01, REG_RCX, REG_RDI); /*ADD RDI, RCX*/

        /*6. Commit guest state and subtract exact cycles (nothing can fault).*/
        rx_rr(block, 0, 0, 0x31, REG_RDX, REG_RDX);
        rx_rm(block, 0, 0, 0x89, REG_RDX, REG_RBP, rx_state(&ECX));
        rx_rm(block, 0, 0, 0x01, REG_R10, REG_RBP, rx_state(&EDI));
        if (!is_stos) {
            rx_rm(block, 0, 0, 0x01, REG_R10, REG_RBP, rx_state(&ESI));
            rx_bytes(block, lea_r9d_3eax, 4); /*R9D = count * 3*/
        } else if (shift == 2) {
            /*STOSL: R10D == count * 4 == base cycles*/
            rx_rr(block, 0, 0, 0x89, REG_R10, REG_R9);
        } else {
            rx_rr(block, 0, 0, 0x89, REG_RAX, REG_R9);
            rx_shift_ri(block, 4, REG_R9, 2); /*R9D = count * 4*/
        }
        if (size > 1) {
            int32_t *cyc_aligned;
            int32_t *dst_al;

            rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RDX);
            if (!is_stos)
                rx_rr(block, 0, 0, 0x09, REG_RSI, REG_RDX);
            rx_test_ri(block, REG_RDX, size - 1);
            cyc_aligned = rx_jcc(block, RX_CC_Z);
            rx_rr(block, 0, 0, 0x31, REG_R8, REG_R8);
            lx_abs(block, 0, 0, 0x8b, REG_RDX, &timing_misaligned);
            rx_test_ri(block, REG_RDI, size - 1);
            dst_al = rx_jcc(block, RX_CC_Z);
            rx_rr(block, 0, 0, 0x01, REG_RDX, REG_R8);
            rx_patch(dst_al, rx_here());
            if (!is_stos) {
                int32_t *src_al;
                rx_test_ri(block, REG_RSI, size - 1);
                src_al = rx_jcc(block, RX_CC_Z);
                rx_rr(block, 0, 0, 0x01, REG_RDX, REG_R8);
                rx_patch(src_al, rx_here());
            }
            rx_rr(block, 0, 0, 0x0faf, REG_R8, REG_RAX); /*IMUL R8D, EAX*/
            rx_rr(block, 0, 0, 0x01, REG_R8, REG_R9);    /*ADD R9D, R8D*/
            rx_patch(cyc_aligned, rx_here());
        }
        rx_rm(block, 0, 0, 0x29, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));

        /*7. Perform the forward copy / fill*/
        if (!is_stos) {
            rx_rr(block, 0, 0, 0x89, REG_R10, REG_RCX); /*RCX = bytes (zero-ext)*/
            rx_emit_small_memcpy(block, shift, NULL, NULL, 1);
            rx_bytes(block, movsb, 2);
            rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
            rx_bytes(block, &ret, 1);
        } else {
            rx_rr(block, 0, 0, 0x89, REG_R10, REG_RCX); /*RCX = bytes (zero-ext)*/
            if (size == 1)
                rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&AL));
            else if (size == 2)
                rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&AX));
            else
                rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_RBP, rx_state(&EAX));
            rx_emit_fast_stos(block, shift, NULL, NULL, 1);
        }

        if (nr_fmiss > 24)
            fatal("build_rep_routine - too many fast path branches\n");

        /*Fast-path miss: restore arg0 and fall through to the full routine.*/
        for (int c = 0; c < nr_fmiss; c++)
            rx_patch(fmiss[c], rx_here());
#    if _WIN64
        rx_rr(block, 0, 0, 0x89, REG_R8, REG_RCX);
#    else
        rx_rr(block, 0, 0, 0x89, REG_R8, REG_RDI);
#    endif
    }

    /*RSP is 8 off 16-byte alignment on entry; five pushes and the 32-byte
      home area align it for the call to elem_func*/
    rx_push(block, REG_RBX);
    rx_push(block, REG_R12);
    rx_push(block, REG_R13);
    rx_push(block, REG_R14);
    rx_push(block, REG_R15);
    rx_alu_ri(block, 1, 5, REG_RSP, 0x20);

    /*Unpack the parameters, ECX = cycle limit*/
#    if _WIN64
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RAX);
#    else
    rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RAX);
#    endif
    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_RCX);
    rx_shift_ri(block, 5, REG_RCX, 12);
    rx_alu_ri(block, 0, 4, REG_RCX, 0xfff);
    rx_rr(block, 0, 0, 0x89, REG_RAX, RX_ELEMCYC);
    rx_shift_ri(block, 5, RX_ELEMCYC, 24);
    if (!is_stos) {
        rx_alu_ri(block, 0, 4, REG_RAX, 0xfff);
        rx_rr(block, 0, 1, 0x89, REG_RBP, RX_SEG);
        rx_rr(block, 0, 1, 0x01, REG_RAX, RX_SEG);
        rx_alu_ri(block, 1, 5, RX_SEG, 128);
    }

    /*Guest registers*/
    rx_load_regs(block, is_stos, a32);

    /*Cycle count at which the loop stops: one element only with the trap flag set*/
    rx_rr(block, 0, 0, 0x89, RX_CYCLES, RX_END);
    rx_rr(block, 0, 0, 0x29, REG_RCX, RX_END);
    rx_mov_ri64(block, REG_RAX, (uint64_t) (uintptr_t) &trap);
    rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_RAX, 0);
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    branch = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 0, 0x89, RX_CYCLES, RX_END);
    rx_alu_ri(block, 0, 0, RX_END, 1);
    rx_patch(branch, rx_here());

    /*Direction*/
    rx_mov_ri(block, RX_STEP, size);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.flags));
    rx_test_ri(block, REG_RAX, D_FLAG);
    branch = rx_jcc(block, RX_CC_Z);
    rx_mov_ri(block, RX_STEP, -size);
    rx_patch(branch, rx_here());

    /*Conditions that send every element down the slow path: an armed debug
      breakpoint, which the interpreter's translate check looks at, and a
      segment that would fault*/
    rx_mov_ri64(block, REG_RAX, (uint64_t) (uintptr_t) &cpu_dr_armed);
    rx_rm(block, 0, 0, 0x8b, RX_SLOW, REG_RAX, 0);
    rx_alu_ri(block, 0, 4, RX_SLOW, 0xff);
    rx_rm(block, 0, 0, 0x0fb7, REG_RDX, REG_RBP, rx_state(&cpu_state.CR0.w));
    rx_alu_ri(block, 0, 4, REG_RDX, 1);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.eflags));
    rx_test_ri(block, REG_RAX, VM_FLAG);
    branch = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 0, 0x31, REG_RDX, REG_RDX);
    rx_patch(branch, rx_here());
    rx_seg_check(block, REG_RBP, es_disp, 1);
    if (!is_stos)
        rx_seg_check(block, RX_SEG, 0, 0);

    if (size > 1) {
        /*For forward misaligned runs on non-Cyrix CPUs (486/Pentium/PPro/PII/PIII),
          (base + offset) & (size - 1) is invariant across the entire instruction
          because step == size; bake any per-element timing_misaligned penalty into
          RX_ELEMCYC once here so the fast ASM loop keeps exact cycle timing.*/
        int32_t *skip_misalign_bwd;
        int32_t *skip_misalign_cyrix;
        int32_t *skip_misalign_dst;

        rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
        skip_misalign_bwd = rx_jcc(block, RX_CC_S);
        rx_mov_ri64(block, REG_RAX, (uint64_t) (uintptr_t) &cpu_cyrix_alignment);
        rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_RAX, 0);
        rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
        skip_misalign_cyrix = rx_jcc(block, RX_CC_NZ);
        rx_mov_ri64(block, REG_RAX, (uint64_t) (uintptr_t) &timing_misaligned);
        rx_rm(block, 0, 0, 0x8b, REG_RDX, REG_RAX, 0);
        rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, es_disp + (int32_t) offsetof(x86seg, base));
        rx_rr(block, 0, 0, 0x01, RX_DST, REG_RCX);
        rx_test_ri(block, REG_RCX, size - 1);
        skip_misalign_dst = rx_jcc(block, RX_CC_Z);
        rx_rr(block, 0, 0, 0x01, REG_RDX, RX_ELEMCYC);
        rx_patch(skip_misalign_dst, rx_here());
        if (!is_stos) {
            int32_t *skip_misalign_src;

            rx_rm(block, 0, 0, 0x8b, REG_RCX, RX_SEG, (int32_t) offsetof(x86seg, base));
            rx_rr(block, 0, 0, 0x01, RX_SRC, REG_RCX);
            rx_test_ri(block, REG_RCX, size - 1);
            skip_misalign_src = rx_jcc(block, RX_CC_Z);
            rx_rr(block, 0, 0, 0x01, REG_RDX, RX_ELEMCYC);
            rx_patch(skip_misalign_src, rx_here());
        }
        rx_patch(skip_misalign_bwd, rx_here());
        rx_patch(skip_misalign_cyrix, rx_here());
    }

    /*Top of the loop*/
    loop = rx_here();
    rx_rr(block, 0, 0, 0x85, RX_CNT, RX_CNT);
    to_done = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 0, 0x85, RX_SLOW, RX_SLOW);
    slow[nr_slow++] = rx_jcc(block, RX_CC_NZ);

    /*EAX = run length, first limited to the cycle budget: the element that
      takes the count below the end is the last one. When RX_CNT <= 0xffff and
      (RX_CNT - 1) * RX_ELEMCYC <= cycles - end, the whole count fits in the
      budget and we avoid the expensive DIV.*/
    rx_rr(block, 0, 0, 0x89, RX_CYCLES, REG_RAX);
    rx_rr(block, 0, 0, 0x29, RX_END, REG_RAX);
    branch = rx_jcc(block, RX_CC_S);
    rx_test_ri(block, RX_CNT, 0xffff0000u);
    do_div = rx_jcc(block, RX_CC_NZ);
    rx_rr(block, 0, 0, 0x89, RX_CNT, REG_RCX);
    rx_alu_ri(block, 0, 5, REG_RCX, 1);
    rx_rr(block, 0, 0, 0x0faf, REG_RCX, RX_ELEMCYC); /*IMUL ECX, ELEMCYC*/
    rx_rr(block, 0, 0, 0x39, REG_RAX, REG_RCX);      /*CMP ECX, EAX*/
    do_div2 = rx_jcc(block, RX_CC_A);
    rx_rr(block, 0, 0, 0x89, RX_CNT, REG_RAX);
    have_run = rx_jmp(block);

    rx_patch(do_div, rx_here());
    rx_patch(do_div2, rx_here());
    {
        int32_t *slow_div;
        int32_t *div_done;

        if (!is_stos) {
            /* 486+ MOVS has elem_cyc == 3: exact reciprocal multiply avoids 25-cycle DIV
               for all 0 <= EAX <= 0x7fffffff. */
            rx_alu_ri(block, 0, 7, RX_ELEMCYC, 3);
            slow_div = rx_jcc(block, RX_CC_NZ);
            rx_mov_ri(block, REG_RDX, 0x55555556u);
            rx_rr(block, 0, 0, 0xf7, 4, REG_RDX);       /* MUL EDX -> EDX = EAX / 3 */
            rx_rr(block, 0, 0, 0x89, REG_RDX, REG_RAX); /* MOV EAX, EDX */
        } else {
            /* 486+ STOS has elem_cyc == 4: shift right by 2 avoids 25-cycle DIV. */
            rx_alu_ri(block, 0, 7, RX_ELEMCYC, 4);
            slow_div = rx_jcc(block, RX_CC_NZ);
            rx_shift_ri(block, 5, REG_RAX, 2); /* SHR EAX, 2 */
        }
        div_done = rx_jmp(block);
        rx_patch(slow_div, rx_here());
        rx_rr(block, 0, 0, 0x31, REG_RDX, REG_RDX);
        rx_rr(block, 0, 0, 0xf7, 6, RX_ELEMCYC); /*DIV ELEMCYC*/
        rx_patch(div_done, rx_here());
    }
    rx_alu_ri(block, 0, 0, REG_RAX, 1);
    branch2 = rx_jmp(block);
    rx_patch(branch, rx_here());
    rx_mov_ri(block, REG_RAX, 1);
    rx_patch(branch2, rx_here());
    rx_rr(block, 0, 0, 0x89, RX_CNT, REG_RCX);
    rx_min(block);
    rx_patch(have_run, rx_here());

    /*Linear addresses, ESI = source, EDI = destination*/
    if (!is_stos) {
        rx_rm(block, 0, 0, 0x8b, REG_RSI, RX_SEG, offsetof(x86seg, base));
        rx_rr(block, 0, 0, 0x01, RX_SRC, REG_RSI);
    }
    rx_rm(block, 0, 0, 0x8b, REG_RDI, REG_RBP, es_disp + (int32_t) offsetof(x86seg, base));
    rx_rr(block, 0, 0, 0x01, RX_DST, REG_RDI);
    if (size > 1) {
        /*Misaligned forward elements stay on the fast path on non-Cyrix CPUs
          (RX_ELEMCYC already includes timing_misaligned above); backward or
          Cyrix misaligned elements take the interpreter's slow path.*/
        int32_t *aligned;

        rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RCX);
        if (!is_stos)
            rx_rr(block, 0, 0, 0x09, REG_RSI, REG_RCX);
        rx_test_ri(block, REG_RCX, size - 1);
        aligned = rx_jcc(block, RX_CC_Z);
        rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
        slow[nr_slow++] = rx_jcc(block, RX_CC_S);
        rx_mov_ri64(block, REG_RCX, (uint64_t) (uintptr_t) &cpu_cyrix_alignment);
        rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RCX, 0);
        rx_rr(block, 0, 0, 0x85, REG_RCX, REG_RCX);
        slow[nr_slow++] = rx_jcc(block, RX_CC_NZ);
        rx_patch(aligned, rx_here());
    }

    /*Limit the run to what is left of each page*/
    rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
    branch = rx_jcc(block, RX_CC_S);
    rx_page_room_fwd(block, REG_RDI, shift);
    if (!is_stos)
        rx_page_room_fwd(block, REG_RSI, shift);
    branch2 = rx_jmp(block);
    rx_patch(branch, rx_here());
    rx_page_room_bwd(block, REG_RDI, shift);
    if (!is_stos)
        rx_page_room_bwd(block, REG_RSI, shift);
    rx_patch(branch2, rx_here());

    /*Direct lookups for both pages, RSI and RDI become host pointers*/
    if (!is_stos)
        rx_lookup(block, REG_RSI, readlookup2, slow, &nr_slow);
    rx_lookup(block, REG_RDI, writelookup2, slow, &nr_slow);

    /*Limit the run to offsets that do not wrap*/
    rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
    branch = rx_jcc(block, RX_CC_S);
    rx_offset_room_fwd(block, RX_DST, shift, a32);
    if (!is_stos)
        rx_offset_room_fwd(block, RX_SRC, shift, a32);
    branch2 = rx_jmp(block);
    rx_patch(branch, rx_here());
    rx_offset_room_bwd(block, RX_DST, shift, a32, slow, &nr_slow);
    if (!is_stos)
        rx_offset_room_bwd(block, RX_SRC, shift, a32, slow, &nr_slow);
    rx_patch(branch2, rx_here());
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    slow[nr_slow++] = rx_jcc(block, RX_CC_Z);

    /*Segment limits for the whole run, EDX = run length in bytes*/
    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_RDX);
    if (shift)
        rx_shift_ri(block, 4, REG_RDX, shift);
    rx_limit_check(block, RX_DST, REG_RBP, es_disp, size, slow, &nr_slow);
    if (!is_stos)
        rx_limit_check(block, RX_SRC, RX_SEG, 0, size, slow, &nr_slow);

    /*Nothing in the run can fault now, so step the registers past it*/
    rx_rr(block, 0, 0, 0x29, REG_RAX, RX_CNT);
    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_RCX);
    rx_rr(block, 0, 0, 0x0faf, REG_RCX, RX_STEP); /*IMUL ECX, STEP*/
    rx_step_offset(block, RX_DST, REG_RCX, a32);
    if (!is_stos)
        rx_step_offset(block, RX_SRC, REG_RCX, a32);
    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_RCX);
    rx_rr(block, 0, 0, 0x0faf, REG_RCX, RX_ELEMCYC);
    rx_rr(block, 0, 0, 0x29, REG_RCX, RX_CYCLES);

    /*Copy ECX elements, downwards with the direction flag set*/
    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_RCX);
    if (is_stos) {
        if (size == 1)
            rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&AL));
        else if (size == 2)
            rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&AX));
        else
            rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_RBP, rx_state(&EAX));
    }
    rx_rr(block, 0, 0, 0x85, RX_STEP, RX_STEP);
    branch = rx_jcc(block, RX_CC_S);
    /*Forward (DF == 0): host DF is already 0, so no STD/CLD is needed.
      Small disjoint forward MOVS runs (1..64 bytes) use scalar/SSE2 moves to
      avoid hardware REP MOVSB startup latency; larger or overlapping runs use
      REP MOVSB (FSRM/ERMSB fast paths on modern x86-64 CPUs).*/
    int32_t *small_done[12];
    int      nr_small_done = 0;
    if (!is_stos) {
        static const uint8_t movsb[2] = { 0xf3, 0xa4 };

        if (shift)
            rx_shift_ri(block, 4, REG_RCX, shift);
        rx_emit_small_memcpy(block, shift, small_done, &nr_small_done, 0);
        rx_bytes(block, movsb, 2);
    } else {
        if (shift)
            rx_shift_ri(block, 4, REG_RCX, shift);
        rx_emit_fast_stos(block, shift, small_done, &nr_small_done, 0);
    }
    branch2 = rx_jmp(block);

    rx_patch(branch, rx_here());
    {
        static const uint8_t std        = 0xfd;
        static const uint8_t movs[3][3] = { { 0xf3, 0xa4 }, { 0x66, 0xf3, 0xa5 }, { 0xf3, 0xa5 } };
        static const uint8_t stos[3][3] = { { 0xf3, 0xaa }, { 0x66, 0xf3, 0xab }, { 0xf3, 0xab } };
        static const uint8_t cld        = 0xfc;

        rx_bytes(block, &std, 1);
        rx_bytes(block, is_stos ? stos[shift] : movs[shift], (shift == 1) ? 3 : 2);
        rx_bytes(block, &cld, 1);
    }
    rx_patch(branch2, rx_here());
    for (int c = 0; c < nr_small_done; c++)
        rx_patch(small_done[c], rx_here());
    rx_rr(block, 0, 0, 0x39, RX_END, RX_CYCLES); /*CMP CYCLES, END*/
    to_break[0] = rx_jcc(block, RX_CC_L);
    rx_patch(rx_jmp(block), loop);

    /*Elements through the interpreter's loop*/
    for (int c = 0; c < nr_slow; c++)
        rx_patch(slow[c], rx_here());
    rx_writeback(block, is_stos, a32);
#    if _WIN64
    rx_rr(block, 0, 1, 0x89, RX_SEG, REG_RCX);
    rx_rr(block, 0, 0, 0x89, RX_END, REG_RDX);
#    else
    rx_rr(block, 0, 1, 0x89, RX_SEG, REG_RDI);
    rx_rr(block, 0, 0, 0x89, RX_END, REG_RSI);
#    endif
    codegen_link_call(block, (void *) run_func, 0);
    rx_mov_ri64(block, REG_RAX, (uint64_t) (uintptr_t) run_func);
    rx_rr(block, 0, 0, 0xff, 2, REG_RAX); /*CALL RAX*/
    /*The call does not keep R8-R11 and has stepped the guest registers and
      the cycle count, so they are read back*/
    rx_load_regs(block, is_stos, a32);
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    to_abort = rx_jcc(block, RX_CC_NZ);
    /*An element that raised an SMI (a trapped write) ends the instruction,
      as the interpreter's loop does. Only these elements can: the runs copy
      RAM through direct lookups, which nothing traps.*/
    rx_testb_mi(block, REG_RBP, rx_state(&cpu_state._smi_line), 0xff);
    to_smi = rx_jcc(block, RX_CC_NZ);
    rx_rr(block, 0, 0, 0x39, RX_END, RX_CYCLES);
    to_break[1] = rx_jcc(block, RX_CC_L);
    rx_patch(rx_jmp(block), loop);

    /*Count ran out*/
    rx_patch(to_done, rx_here());
    rx_writeback(block, is_stos, a32);
    done_ret = rx_here();
    rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
    rx_epilogue(block);

    /*Out of cycles: carry on if the count ran out on the same element,
      otherwise leave the block to restart the instruction*/
    rx_patch(to_break[0], rx_here());
    rx_patch(to_break[1], rx_here());
    rx_writeback(block, is_stos, a32);
    rx_rr(block, 0, 0, 0x85, RX_CNT, RX_CNT);
    rx_patch(rx_jcc(block, RX_CC_Z), done_ret);
    to_set_pc = rx_jmp(block);

    /*Faulting element*/
    rx_patch(to_abort, rx_here());
    rx_writeback(block, is_stos, a32);

    rx_patch(to_set_pc, rx_here());
    set_pc = rx_here();
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.oldpc));
    rx_rm(block, 0, 0, 0x89, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
    rx_mov_ri(block, REG_RAX, 1);
    rx_epilogue(block);

    /*SMI: leave the block for it, restarting the instruction if elements are
      left, otherwise after it, where the caller has set cpu_state.pc*/
    rx_patch(to_smi, rx_here());
    rx_writeback(block, is_stos, a32);
    rx_rr(block, 0, 0, 0x85, RX_CNT, RX_CNT);
    rx_patch(rx_jcc(block, RX_CC_NZ), set_pc);
    rx_mov_ri(block, REG_RAX, 1);
    rx_epilogue(block);

    if (nr_slow > RX_MAX_PATCH)
        fatal("build_rep_routine - too many slow path branches\n");
}

#    define LOAD_SEG_ENTRY(field) ((int32_t) offsetof(seg_load_cache_t, field))
#    define LOAD_SEG_MAX_MISS     12

_Static_assert((offsetof(x86seg, ar_high) == (offsetof(x86seg, access) + 1)) && (offsetof(x86seg, seg) == (offsetof(x86seg, access) + 2)),
               "a null selector's access, ar_high and selector are stored as one dword");
#    if _WIN64
#        define LOAD_SEG_ARG0 REG_RCX
#        define LOAD_SEG_ARG1 REG_RDX
#    else
#        define LOAD_SEG_ARG0 REG_RDI
#        define LOAD_SEG_ARG1 REG_RSI
#    endif

/*loadseg_pm_fast() for one of DS, ES, FS, GS and SS, selector (zero-extended)
  in the first argument register, result in EAX: the load its
  seg_load_cache entry recorded is repeated when every input of it is the
  same (abort, PE, VM, the selector and CPL in the tag, the table's base and
  limit, a read lookup for the descriptor's page and the eight bytes read
  through it), which leaves what that call would; a null selector in DS, ES,
  FS or GS is loaded as loadseg() loads it; any other load goes to
  loadseg_pm_fast() with the caller's frame. Uses RAX, R8-R11 and the
  second argument register, keeps the first to the end*/
static void
build_load_seg_routine(codeblock_t *block, x86seg *seg)
{
    static const uint8_t ret = 0xc3;
    const int32_t        seg_disp = rx_state(seg);
    int32_t             *miss[LOAD_SEG_MAX_MISS];
    int                  nr_miss  = 0;
    int32_t             *null_sel = NULL;

    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.abrt));
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.CR0.w));
    rx_test_ri(block, REG_RAX, 1);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.eflags));
    rx_test_ri(block, REG_RAX, VM_FLAG);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    if (seg != &cpu_state.seg_ss) {
        rx_test_ri(block, LOAD_SEG_ARG0, 0xfffc);
        null_sel = rx_jcc(block, RX_CC_Z);
    }

    /*The tag: selector, CPL, valid*/
    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.seg_cs.access));
    rx_shift_ri(block, 5, REG_RAX, 5);
    rx_alu_ri(block, 0, 4, REG_RAX, 3);
    rx_shift_ri(block, 4, REG_RAX, 16);
    rx_rr(block, 0, 0, 0x09, LOAD_SEG_ARG0, REG_RAX); /*OR EAX, selector*/
    rx_alu_ri(block, 0, 1, REG_RAX, SEG_LOAD_CACHE_VALID);

    /*R8 = &seg_load_cache[(selector >> 2) & 255]*/
    rx_rr(block, 0, 0, 0x89, LOAD_SEG_ARG0, REG_R8);
    rx_alu_ri(block, 0, 4, REG_R8, (SEG_LOAD_CACHE_SIZE - 1) << 2);
    rx_shift_ri(block, 4, REG_R8, 4);
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) seg_load_cache);
    rx_rr(block, 0, 1, 0x01, REG_R9, REG_R8); /*ADD R8, R9*/

    rx_rm(block, 0, 0, 0x3b, REG_RAX, REG_R8, LOAD_SEG_ENTRY(tag));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    if (seg == &cpu_state.seg_ss) {
        /*An entry any load filled: loadseg_pm_fast()'s SS test on the
          recorded bytes, which are compared with memory below. RPL == CPL;
          P, DPL == CPL, S, data, W and A set, expand-down free*/
        rx_rr(block, 0, 0, 0x89, REG_RAX, REG_R10);
        rx_shift_ri(block, 5, REG_R10, 16);
        rx_alu_ri(block, 0, 4, REG_R10, 3);
        rx_rr(block, 0, 0, 0x89, LOAD_SEG_ARG0, REG_R11);
        rx_rr(block, 0, 0, 0x31, REG_R10, REG_R11); /*XOR R11D, R10D*/
        rx_test_ri(block, REG_R11, 3);
        miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
        rx_rm(block, 0, 0, 0x8b, REG_R11, REG_R8, LOAD_SEG_ENTRY(desc) + 4);
        rx_alu_ri(block, 0, 4, REG_R11, 0xfb00);
        rx_shift_ri(block, 4, REG_R10, 13);
        rx_alu_ri(block, 0, 1, REG_R10, 0x9300);
        rx_rr(block, 0, 0, 0x39, REG_R10, REG_R11); /*CMP R11D, R10D*/
        miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    }

    /*The table's base and limit*/
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R8, LOAD_SEG_ENTRY(dt));
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R9, 0);
    rx_rm(block, 0, 1, 0x3b, REG_R9, REG_R8, LOAD_SEG_ENTRY(dt_base));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    /*The descriptor, read as read_descriptor()'s readmeml() hit reads it*/
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R8, LOAD_SEG_ENTRY(lookup));
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R9, 0);
    rx_alu_ri(block, 1, 7, REG_R9, 0xffffffff); /*LOOKUP_INV*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 0, 0x8b, REG_R10, REG_R8, LOAD_SEG_ENTRY(addr));
    rx_rr(block, 0, 1, 0x01, REG_R10, REG_R9); /*ADD R9, R10*/
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R9, 0);
    rx_rm(block, 0, 1, 0x3b, REG_R9, REG_R8, LOAD_SEG_ENTRY(desc));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    /*The segment register, checked = 0, null_sel = 0*/
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R8, LOAD_SEG_ENTRY(image));
    rx_rm(block, 0, 1, 0x8b, REG_R10, REG_R8, LOAD_SEG_ENTRY(image) + 8);
    rx_rm(block, 0, 0, 0x8b, REG_R11, REG_R8, LOAD_SEG_ENTRY(image) + 16);
    rx_rm(block, 0, 1, 0x89, REG_R9, REG_RBP, seg_disp);
    rx_rm(block, 0, 1, 0x89, REG_R10, REG_RBP, seg_disp + 8);
    rx_rm(block, 0, 0, 0x89, REG_R11, REG_RBP, seg_disp + 16);
    rx_rr(block, 0, 0, 0x31, REG_R11, REG_R11);
    rx_rm(block, 0, 0, 0x89, REG_R11, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, checked));
    rx_rm(block, 0, 0, 0x89, REG_R11, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, null_sel));

    /*cpu_cur_status as seg_load_status() leaves it*/
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &cpu_cur_status);
    rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_R9, 0);
    if (seg == &cpu_state.seg_ss) {
        /*NOTFLATSS from the entry's NOTFLATDS (bit 8 << 1), NOTWIDESS from
          NOTWIDEDS (bit 11 << 1), NOTWIDE0SS from NOTWIDE0DS (bit 14 << 1),
          NOT64K directly; then set_stack32() from the B bit. SS already passed
          the writable-data check above so (access & 0x0a) == 0x02 holds and
          status_ds's NOTWIDE/NOTWIDE0 bits match SS.*/
        _Static_assert(((CPU_STATUS_NOTFLATDS << 1) == CPU_STATUS_NOTFLATSS)
                           && ((CPU_STATUS_NOTWIDEDS << 1) == CPU_STATUS_NOTWIDESS)
                           && ((CPU_STATUS_NOTWIDE0DS << 1) == CPU_STATUS_NOTWIDE0SS),
                       "CPU_STATUS_NOTFLAT/NOTWIDE/NOTWIDE0 SS bits must be DS bits << 1");
        rx_alu_ri(block, 0, 4, REG_R10, 0xffff & ~(CPU_STATUS_NOTFLATSS | CPU_STATUS_NOTWIDESS | CPU_STATUS_NOTWIDE0SS | CPU_STATUS_STACK32));
        rx_rm(block, 0, 0, 0x0fb7, REG_R11, REG_R8, LOAD_SEG_ENTRY(status_ds));
        rx_rr(block, 0, 0, 0x89, REG_R11, REG_RAX);
        rx_alu_ri(block, 0, 4, REG_RAX, CPU_STATUS_NOTFLATDS | CPU_STATUS_NOTWIDEDS | CPU_STATUS_NOTWIDE0DS);
        rx_shift_ri(block, 4, REG_RAX, 1); /*SHL EAX, 1 -> NOTFLATSS | NOTWIDESS | NOTWIDE0SS*/
        rx_rr(block, 0, 0, 0x09, REG_RAX, REG_R10); /*OR R10D, EAX*/
        rx_alu_ri(block, 0, 4, REG_R11, CPU_STATUS_NOT64K);
        rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_R8, LOAD_SEG_ENTRY(desc) + 4);
        rx_shift_ri(block, 5, REG_RAX, 22);
        rx_alu_ri(block, 0, 4, REG_RAX, 1);
        rx_mov_ri64(block, LOAD_SEG_ARG1, (uint64_t) (uintptr_t) &stack32);
        rx_rm(block, 0, 0, 0x89, REG_RAX, LOAD_SEG_ARG1, 0);
        rx_shift_ri(block, 4, REG_RAX, 1);
        rx_rr(block, 0, 0, 0x09, REG_RAX, REG_R10); /*OR R10D, EAX*/
    } else if (seg == &cpu_state.seg_ds) {
        rx_rm(block, 0, 0, 0x0fb7, REG_R11, REG_R8, LOAD_SEG_ENTRY(status_ds));
        rx_alu_ri(block, 0, 4, REG_R10, 0xffff & ~(CPU_STATUS_NOTFLATDS | CPU_STATUS_NOTWIDEDS | CPU_STATUS_NOTWIDE0DS));
    } else {
        rx_rm(block, 0, 0, 0x0fb7, REG_R11, REG_R8, LOAD_SEG_ENTRY(status_es));
        if (seg == &cpu_state.seg_es)
            rx_alu_ri(block, 0, 4, REG_R10, 0xffff & ~CPU_STATUS_NOTFLATES);
        else
            rx_alu_ri(block, 0, 4, REG_R11, CPU_STATUS_NOT64K);
    }
    rx_rr(block, 0, 0, 0x09, REG_R11, REG_R10); /*OR R10D, R11D*/
    rx_rm(block, 1, 0, 0x89, REG_R10, REG_R9, 0);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_alu_ri(block, 0, 4, REG_R10, 0xffff & ~(CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_ras_state.link_status);
    rx_rm(block, 1, 0, 0x89, REG_R10, REG_R9, 0);
#        endif

    rx_rr(block, 0, 0, 0x31, REG_R11, REG_R11);
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &cpl_override);
    rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
    if (seg == &cpu_state.seg_ds) {
        rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_flat_ds);
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
        rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_wide_ds);
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
    } else if (seg == &cpu_state.seg_es) {
        rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_flat_es);
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
    } else if (seg == &cpu_state.seg_ss) {
        rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_flat_ss);
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
        rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_wide_ss);
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_R9, 0);
    }
    rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
    rx_bytes(block, &ret, 1);

    if (null_sel) {
        /*loadseg()'s null selector branch: the selector, access 80h, ar_high
          10h, base FFFFFFFFh, checked = 0 and null_sel = 1 (every access
          through it faults), the limits kept; DS and ES lose their flat and
          wide bits. A null SS is #GP(0), from loadseg()*/
        rx_patch(null_sel, rx_here());
        rx_rr(block, 0, 0, 0x89, LOAD_SEG_ARG0, REG_RAX);
        rx_shift_ri(block, 4, REG_RAX, 16);
        rx_alu_ri(block, 0, 1, REG_RAX, 0x1080);
        rx_rm(block, 0, 0, 0x89, REG_RAX, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, access));
        rx_mov_ri(block, REG_RAX, 0xffffffff);
        rx_rm(block, 0, 0, 0x89, REG_RAX, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, base));
        rx_rr(block, 0, 0, 0x31, REG_RAX, REG_RAX);
        rx_rm(block, 0, 0, 0x89, REG_RAX, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, checked));
        rx_mov_ri(block, REG_R11, 1); /*EAX stays 0, the routine's result*/
        rx_rm(block, 0, 0, 0x89, REG_R11, REG_RBP, seg_disp + (int32_t) offsetof(x86seg, null_sel));
        if ((seg == &cpu_state.seg_ds) || (seg == &cpu_state.seg_es)) {
            rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &cpu_cur_status);
            rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_R9, 0);
            rx_alu_ri(block, 0, 1, REG_R10, (seg == &cpu_state.seg_ds) ? (CPU_STATUS_NOTFLATDS | CPU_STATUS_NOTWIDEDS | CPU_STATUS_NOTWIDE0DS) : CPU_STATUS_NOTFLATES);
            rx_rm(block, 1, 0, 0x89, REG_R10, REG_R9, 0);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
            rx_alu_ri(block, 0, 4, REG_R10, 0xffff & ~(CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
            rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) &codegen_ras_state.link_status);
            rx_rm(block, 1, 0, 0x89, REG_R10, REG_R9, 0);
#        endif
        }
        rx_bytes(block, &ret, 1);
    }

    for (int c = 0; c < nr_miss; c++)
        rx_patch(miss[c], rx_here());
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
#        endif
    rx_mov_ri64(block, LOAD_SEG_ARG1, (uint64_t) (uintptr_t) seg);
    host_x86_JMP(block, (void *) loadseg_pm_fast);
}

#    define FAR_ENTRY(field) ((int32_t) offsetof(cs_load_cache_t, field))
#    define FAR_MAX_MISS     24

/*far_pm_fast_desc() and far_pm_fast_code() for the selector in R10D at the
  CPL in EAX, by the selector's cs_load_cache entry, left in R11: the tag,
  the table's base and limit, a read lookup for the descriptor's page and
  the eight bytes read through it as seg_load_cache's are tested, then the
  terms of far_pm_fast_code() that are not functions of those (an entry
  held below CPL 3, the first transfer at CPL 3 since a change). Uses R8 and
  the first argument register*/
static void
build_far_cs_test(codeblock_t *block, int32_t **miss, int *nr_miss)
{
    int32_t *not_cpl3;
    int32_t *done;

    rx_rr(block, 0, 0, 0x89, REG_RAX, REG_R8);
    rx_shift_ri(block, 4, REG_R8, 16);
    rx_rr(block, 0, 0, 0x09, REG_R10, REG_R8); /*OR R8D, R10D*/
    rx_alu_ri(block, 0, 1, REG_R8, SEG_LOAD_CACHE_VALID);
    rx_rr(block, 0, 0, 0x89, REG_R10, REG_R11);
    rx_alu_ri(block, 0, 4, REG_R11, (CS_LOAD_CACHE_SIZE - 1) << 2);
    rx_shift_ri(block, 4, REG_R11, 4);
    rx_mov_ri64(block, LOAD_SEG_ARG0, (uint64_t) (uintptr_t) cs_load_cache);
    rx_rr(block, 0, 1, 0x01, LOAD_SEG_ARG0, REG_R11); /*ADD R11, cs_load_cache*/

    rx_rm(block, 0, 0, 0x3b, REG_R8, REG_R11, FAR_ENTRY(tag));
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_NZ);

    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R11, FAR_ENTRY(dt));
    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R8, 0);
    rx_rm(block, 0, 1, 0x3b, REG_R8, REG_R11, FAR_ENTRY(dt_base));
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_NZ);

    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R11, FAR_ENTRY(lookup));
    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R8, 0);
    rx_alu_ri(block, 1, 7, REG_R8, 0xffffffff); /*LOOKUP_INV*/
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 0, 0x8b, LOAD_SEG_ARG0, REG_R11, FAR_ENTRY(addr));
    rx_rr(block, 0, 1, 0x01, LOAD_SEG_ARG0, REG_R8); /*ADD R8, addr*/
    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R8, 0);
    rx_rm(block, 0, 1, 0x3b, REG_R8, REG_R11, FAR_ENTRY(desc));
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_NZ);

    /*CPL 3 ? oldcpl != 3 : mem_held_num != 0*/
    rx_alu_ri(block, 0, 7, REG_RAX, 3);
    not_cpl3 = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &oldcpl);
    rx_alu_mi(block, 7, REG_R8, 0, 3);
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_NZ);
    done = rx_jmp(block);
    rx_patch(not_cpl3, rx_here());
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &mem_held_num);
    rx_alu_mi(block, 7, REG_R8, 0, 0);
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(done, rx_here());
}

/*far_pm_fast_load_cs() from the entry at R11, the CPL in EAX. Uses R8-R10*/
static void
build_far_cs_load(codeblock_t *block)
{
    const int32_t cs_disp = rx_state(&cpu_state.seg_cs);

    rx_rm(block, 0, 1, 0x8b, REG_R8, REG_R11, FAR_ENTRY(image));
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_R11, FAR_ENTRY(image) + 8);
    rx_rm(block, 0, 0, 0x8b, REG_R10, REG_R11, FAR_ENTRY(image) + 16);
    rx_rm(block, 0, 1, 0x89, REG_R8, REG_RBP, cs_disp);
    rx_rm(block, 0, 1, 0x89, REG_R9, REG_RBP, cs_disp + 8);
    rx_rm(block, 0, 0, 0x89, REG_R10, REG_RBP, cs_disp + 16);
    rx_rr(block, 0, 0, 0x31, REG_R10, REG_R10);
    rx_rm(block, 0, 0, 0x89, REG_R10, REG_RBP, cs_disp + (int32_t) offsetof(x86seg, checked));

    /*NOT64K is only ever set by a load, USE32 follows the D bit*/
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &cpu_cur_status);
    rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_R8, 0);
    rx_alu_ri(block, 0, 4, REG_R9, 0xffff & ~CPU_STATUS_USE32);
    rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_R11, FAR_ENTRY(status));
    rx_rr(block, 0, 0, 0x09, REG_R10, REG_R9); /*OR R9D, R10D*/
    rx_rm(block, 1, 0, 0x89, REG_R9, REG_R8, 0);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_alu_ri(block, 0, 4, REG_R9, 0xffff & ~(CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &codegen_ras_state.link_status);
    rx_rm(block, 1, 0, 0x89, REG_R9, REG_R8, 0);
#        endif

    rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_R11, FAR_ENTRY(use32));
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &use32);
    rx_rm(block, 0, 0, 0x89, REG_R10, REG_R8, 0);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &oldcpl);
    rx_rm(block, 0, 0, 0x89, REG_RAX, REG_R8, 0);
    rx_rr(block, 0, 0, 0x31, REG_R10, REG_R10);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &cpl_override);
    rx_rm(block, 0, 0, 0x89, REG_R10, REG_R8, 0);
}

/*Branches to the miss path unless the stack item width bytes wide at the
  offset in off_reg lies within the SS limits. Uses RAX and R11*/
static void
build_far_item_in_limits(codeblock_t *block, int off_reg, int width, int32_t **miss, int *nr_miss)
{
    rx_rm(block, 0, 0, 0x3b, off_reg, REG_RBP, rx_state(&cpu_state.seg_ss.limit_low));
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_B);
    rx_rr(block, 0, 0, 0x89, off_reg, REG_RAX);
    rx_alu_ri(block, 1, 0, REG_RAX, width - 1);
    rx_rm(block, 0, 0, 0x8b, REG_R11, REG_RBP, rx_state(&cpu_state.seg_ss.limit_high));
    rx_rr(block, 0, 1, 0x3b, REG_RAX, REG_R11); /*CMP RAX, R11*/
    miss[(*nr_miss)++] = rx_jcc(block, RX_CC_A);
}

/*pmoderetf_pm_fast() for one operand size and stack width, is32 and the
  immediate in the argument registers: the return pmoderetf_pm_fast() would
  make at the same level is repeated when both items lie within the SS
  limits and are read through their read lookups, the selector's RPL is the
  CPL and its cs_load_cache entry holds (build_far_cs_test), and the offset
  is within the entry's limit; it leaves what that call would. Anything
  else goes to pmoderetf_pm_fast() with the caller's frame and arguments.
  Uses RAX, R8-R11 and the first argument register, keeps the second*/
static void
build_retf_routine(codeblock_t *block, int is32, int stack_32)
{
    static const uint8_t ret   = 0xc3;
    const int            width = is32 ? 4 : 2;
    int32_t             *miss[FAR_MAX_MISS];
    int                  nr_miss = 0;

    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.abrt));
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.CR0.w));
    rx_test_ri(block, REG_RAX, 1);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.eflags));
    rx_test_ri(block, REG_RAX, VM_FLAG);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &stack32);
    rx_alu_mi(block, 7, REG_R8, 0, 0);
    miss[nr_miss++] = rx_jcc(block, stack_32 ? RX_CC_Z : RX_CC_NZ);

    /*R8D = SS base, not FFFFFFFFh (the base of a null selector, left to
      the slow path); R9D, R10D = the offsets of the two items*/
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_RBP, rx_state(&cpu_state.seg_ss.base));
    rx_alu_ri(block, 0, 7, REG_R8, 0xffffffff);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    if (stack_32)
        rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&ESP));
    else
        rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBP, rx_state(&SP));
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_R10);
    rx_alu_ri(block, 0, 0, REG_R10, width);
    if (!stack_32)
        rx_rr(block, 0, 0, 0x0fb7, REG_R10, REG_R10); /*MOVZX R10D, R10W*/
    build_far_item_in_limits(block, REG_R9, width, miss, &nr_miss);
    build_far_item_in_limits(block, REG_R10, width, miss, &nr_miss);

    /*R9D = the offset and R10D = the selector, by the readmemw()/readmeml()
      hits*/
    rx_rr(block, 0, 0, 0x01, REG_R8, REG_R9);  /*ADD R9D, R8D*/
    rx_rr(block, 0, 0, 0x01, REG_R8, REG_R10); /*ADD R10D, R8D*/
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_RAX);
    rx_rr(block, 0, 0, 0x09, REG_R10, REG_RAX); /*OR EAX, R10D*/
    rx_test_ri(block, REG_RAX, width - 1);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R11, (uint64_t) (uintptr_t) readlookup2);
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_RAX);
    rx_shift_ri(block, 5, REG_RAX, 12);
    rx_rm_index(block, 0, 1, 0x8b, REG_RAX, REG_R11, REG_RAX, 3);
    rx_alu_ri(block, 1, 7, REG_RAX, 0xffffffff); /*LOOKUP_INV*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm_index(block, 0, 0, is32 ? 0x8b : 0x0fb7, REG_R9, REG_RAX, REG_R9, 0);
    rx_rr(block, 0, 0, 0x89, REG_R10, REG_RAX);
    rx_shift_ri(block, 5, REG_RAX, 12);
    rx_rm_index(block, 0, 1, 0x8b, REG_RAX, REG_R11, REG_RAX, 3);
    rx_alu_ri(block, 1, 7, REG_RAX, 0xffffffff); /*LOOKUP_INV*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm_index(block, 0, 0, 0x0fb7, REG_R10, REG_RAX, REG_R10, 0);

    /*EAX = CPL, the selector's RPL*/
    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.seg_cs.access));
    rx_shift_ri(block, 5, REG_RAX, 5);
    rx_alu_ri(block, 0, 4, REG_RAX, 3);
    rx_rr(block, 0, 0, 0x89, REG_R10, REG_R8);
    rx_alu_ri(block, 0, 4, REG_R8, 3);
    rx_rr(block, 0, 0, 0x3b, REG_R8, REG_RAX); /*CMP R8D, EAX*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    build_far_cs_test(block, miss, &nr_miss);

    /*The offset within the new CS limit*/
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_R11, FAR_ENTRY(image) + (int32_t) offsetof(x86seg, limit));
    miss[nr_miss++] = rx_jcc(block, RX_CC_A);

    if (stack_32) {
        rx_rm(block, 0, 0, 0x8b, REG_R8, REG_RBP, rx_state(&ESP));
        rx_alu_ri(block, 0, 0, REG_R8, 2 * width);
        rx_rr(block, 0, 0, 0x01, LOAD_SEG_ARG1, REG_R8); /*ADD R8D, the immediate*/
        rx_rm(block, 0, 0, 0x89, REG_R8, REG_RBP, rx_state(&ESP));
    } else {
        rx_rm(block, 0, 0, 0x0fb7, REG_R8, REG_RBP, rx_state(&SP));
        rx_alu_ri(block, 0, 0, REG_R8, 2 * width);
        rx_rr(block, 0, 0, 0x01, LOAD_SEG_ARG1, REG_R8); /*ADD R8D, the immediate*/
        rx_rm(block, 1, 0, 0x89, REG_R8, REG_RBP, rx_state(&SP));
    }
    rx_rm(block, 0, 0, 0x89, REG_R9, REG_RBP, rx_state(&cpu_state.pc));
    build_far_cs_load(block);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &timing_retf_pm);
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R8, 0);
    rx_rm(block, 0, 0, 0x29, REG_R8, REG_RBP, rx_state(&cpu_state._cycles)); /*SUB cycles, R8D*/
    rx_bytes(block, &ret, 1);

    if (nr_miss > FAR_MAX_MISS)
        fatal("build_retf_routine - too many miss branches\n");
    for (int c = 0; c < nr_miss; c++)
        rx_patch(miss[c], rx_here());
    rx_mov_ri(block, LOAD_SEG_ARG0, is32);
    host_x86_JMP(block, (void *) pmoderetf_pm_fast);
}

/*dynarec_call_far_w/l() for one operand size and stack width, the selector
  (zero-extended) and the return address in the argument registers and the
  target offset in cpu_state.pc: the call call_far_pm_fast() would make at
  the same level is repeated when no debug register is in use, both pushes
  lie within the SS limits and hit their write lookups, the selector's
  cs_load_cache entry holds (build_far_cs_test), and the offset is within
  the entry's limit; it leaves what that call would. Anything else goes to
  dynarec_call_far_w/l() with the caller's frame and arguments. Uses RAX,
  R8-R11 and the first argument register, and RBX, R12 and R13, which it
  saves*/
static void
build_call_far_routine(codeblock_t *block, int is32, int stack_32)
{
    static const uint8_t ret   = 0xc3;
    const int            width = is32 ? 4 : 2;
    int32_t             *miss[FAR_MAX_MISS];
    int                  nr_miss = 0;

    rx_push(block, REG_RBX);
    rx_push(block, REG_R12);
    rx_push(block, REG_R13);
    rx_rr(block, 0, 0, 0x89, LOAD_SEG_ARG0, REG_R12);

    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.abrt));
    rx_rr(block, 0, 0, 0x85, REG_RAX, REG_RAX);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.CR0.w));
    rx_test_ri(block, REG_RAX, 1);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.eflags));
    rx_test_ri(block, REG_RAX, VM_FLAG);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &cpu_debug_regs_486);
    rx_alu_mi(block, 7, REG_R8, 0, 0);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &stack32);
    rx_alu_mi(block, 7, REG_R8, 0, 0);
    miss[nr_miss++] = rx_jcc(block, stack_32 ? RX_CC_Z : RX_CC_NZ);

    /*R8D = SS base, not FFFFFFFFh (the base of a null selector, left to
      the slow path); R10D, R9D = the offsets of the two pushes*/
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_RBP, rx_state(&cpu_state.seg_ss.base));
    rx_alu_ri(block, 0, 7, REG_R8, 0xffffffff);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    if (stack_32)
        rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&ESP));
    else
        rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBP, rx_state(&SP));
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_R10);
    rx_alu_ri(block, 0, 5, REG_R10, width);
    rx_alu_ri(block, 0, 5, REG_R9, 2 * width);
    if (!stack_32) {
        rx_rr(block, 0, 0, 0x0fb7, REG_R10, REG_R10); /*MOVZX R10D, R10W*/
        rx_rr(block, 0, 0, 0x0fb7, REG_R9, REG_R9);   /*MOVZX R9D, R9W*/
    }
    build_far_item_in_limits(block, REG_R10, width, miss, &nr_miss);
    build_far_item_in_limits(block, REG_R9, width, miss, &nr_miss);

    /*RBX and R13 = where the writememw()/writememl() hits store the old CS
      and the return address*/
    rx_rr(block, 0, 0, 0x01, REG_R8, REG_R10); /*ADD R10D, R8D*/
    rx_rr(block, 0, 0, 0x01, REG_R8, REG_R9);  /*ADD R9D, R8D*/
    rx_rr(block, 0, 0, 0x89, REG_R10, REG_RAX);
    rx_rr(block, 0, 0, 0x09, REG_R9, REG_RAX); /*OR EAX, R9D*/
    rx_test_ri(block, REG_RAX, width - 1);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_mov_ri64(block, REG_R11, (uint64_t) (uintptr_t) writelookup2);
    rx_rr(block, 0, 0, 0x89, REG_R10, REG_RAX);
    rx_shift_ri(block, 5, REG_RAX, 12);
    rx_rm_index(block, 0, 1, 0x8b, REG_RBX, REG_R11, REG_RAX, 3);
    rx_alu_ri(block, 1, 7, REG_RBX, 0xffffffff); /*LOOKUP_INV*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 1, 0x01, REG_R10, REG_RBX); /*ADD RBX, R10*/
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_RAX);
    rx_shift_ri(block, 5, REG_RAX, 12);
    rx_rm_index(block, 0, 1, 0x8b, REG_R13, REG_R11, REG_RAX, 3);
    rx_alu_ri(block, 1, 7, REG_R13, 0xffffffff); /*LOOKUP_INV*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 1, 0x01, REG_R9, REG_R13); /*ADD R13, R9*/

    /*R9D = the target offset, in the operand size; EAX = CPL; R10D = the
      selector*/
    if (is32)
        rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state.pc));
    else
        rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBP, rx_state(&cpu_state.pc));
    rx_rm(block, 0, 0, 0x0fb6, REG_RAX, REG_RBP, rx_state(&cpu_state.seg_cs.access));
    rx_shift_ri(block, 5, REG_RAX, 5);
    rx_alu_ri(block, 0, 4, REG_RAX, 3);
    rx_rr(block, 0, 0, 0x89, REG_R12, REG_R10);

    build_far_cs_test(block, miss, &nr_miss);

    /*The offset within the new CS limit*/
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_R11, FAR_ENTRY(image) + (int32_t) offsetof(x86seg, limit));
    miss[nr_miss++] = rx_jcc(block, RX_CC_A);

    /*The pushes, the old CS zero-extended*/
    rx_rm(block, 0, 0, 0x0fb7, REG_R10, REG_RBP, rx_state(&CS));
    rx_rm(block, !is32, 0, 0x89, REG_R10, REG_RBX, 0);
    rx_rm(block, !is32, 0, 0x89, LOAD_SEG_ARG1, REG_R13, 0);

    rx_rm(block, 0, 0, 0x89, REG_R9, REG_RBP, rx_state(&cpu_state.pc));
    rx_rr(block, 0, 0, 0x31, REG_R8, REG_R8);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &optype);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &cgate16);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &cgate32);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &cgate_task);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &call_gate_undo.active);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &call_far_a_pending);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R11, FAR_ENTRY(addr));
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &call_far_a_addr);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    rx_rm(block, 0, 0, 0x0fb7, REG_R8, REG_R11, FAR_ENTRY(desc) + 4);
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &call_far_a_word);
    rx_rm(block, 1, 0, 0x89, REG_R8, REG_R10, 0);
    build_far_cs_load(block);
    rx_mov_ri64(block, REG_R8, (uint64_t) (uintptr_t) &timing_call_pm);
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R8, 0);
    rx_rm(block, 0, 0, 0x29, REG_R8, REG_RBP, rx_state(&cpu_state._cycles)); /*SUB cycles, R8D*/
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_RBP, rx_state(&cpu_state.seg_ss.base));
    rx_mov_ri64(block, REG_R10, (uint64_t) (uintptr_t) &oldss);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, 0);
    if (stack_32) {
        rx_rm(block, 0, 0, 0x8b, REG_R8, REG_RBP, rx_state(&ESP));
        rx_alu_ri(block, 0, 5, REG_R8, 2 * width);
        rx_rm(block, 0, 0, 0x89, REG_R8, REG_RBP, rx_state(&ESP));
    } else {
        rx_rm(block, 0, 0, 0x0fb7, REG_R8, REG_RBP, rx_state(&SP));
        rx_alu_ri(block, 0, 5, REG_R8, 2 * width);
        rx_rm(block, 1, 0, 0x89, REG_R8, REG_RBP, rx_state(&SP));
    }
    rx_pop(block, REG_R13);
    rx_pop(block, REG_R12);
    rx_pop(block, REG_RBX);
    rx_bytes(block, &ret, 1);

    if (nr_miss > FAR_MAX_MISS)
        fatal("build_call_far_routine - too many miss branches\n");
    for (int c = 0; c < nr_miss; c++)
        rx_patch(miss[c], rx_here());
    rx_rr(block, 0, 0, 0x89, REG_R12, LOAD_SEG_ARG0);
    rx_pop(block, REG_R13);
    rx_pop(block, REG_R12);
    rx_pop(block, REG_RBX);
    host_x86_JMP(block, (void *) (is32 ? dynarec_call_far_l : dynarec_call_far_w));
}

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
#        define LINK_SLOT(field) ((int32_t) offsetof(codegen_link_slot_t, field))
#        define LINK_BLOCK(field) ((int32_t) offsetof(codeblock_t, field))
#        define LINK_MAX_MISS    40
#        define LX_CC_LE         0xe

_Static_assert(offsetof(codegen_link_slot_t, npxc) == offsetof(codegen_link_slot_t, status) + 2,
               "status and npxc are compared as one word");
_Static_assert(offsetof(codegen_link_slot_t, top_spec) == offsetof(codegen_link_slot_t, flags) + 1,
               "flags and top_spec are loaded as one word");
_Static_assert(offsetof(cpu_events_t, throttle_run) == offsetof(cpu_events_t, stpclk) + 4,
               "stpclk and throttle_run are tested as one quadword");
_Static_assert(offsetof(cpu_state_t, _smi_line) == offsetof(cpu_state_t, abrt) + 1,
               "abrt and smi_line are loaded as one word");
_Static_assert(offsetof(codegen_link_slot_t, exit_pc) == 0 && offsetof(codegen_link_slot_t, exit_cs) == 4
                   && offsetof(codegen_link_slot_t, direct_need) == 63
                   && sizeof(codegen_link_slot_t) == 64 && offsetof(codegen_link_set_t, key) == 8
                   && offsetof(codegen_link_set_t, e) == 64 && sizeof(codegen_link_set_t) == 512,
               "64-byte cache-line slots and 512-byte power-of-2 link sets");
_Static_assert(sizeof(codegen_block_hot[0]) == 4,
               "codegen_block_hot[] is 4 bytes/block");
_Static_assert(CODEGEN_LINK_SET_ONE >= CODEGEN_LINK_SETS, "the set lookup takes CODEGEN_LINK_SET_ONE for no set");
_Static_assert(offsetof(cpu_events_t, flush_pending) == offsetof(cpu_events_t, was_reset) + 4
                   && offsetof(cpu_events_t, ne) == offsetof(cpu_events_t, init) + 4
                   && offsetof(cpu_events_t, override_dynarec) == offsetof(cpu_events_t, force_interpreter) + 4
                   && offsetof(cpu_events_t, throttle_run) == offsetof(cpu_events_t, stpclk) + 4,
               "the event flags are read as quadwords of two adjacent fields");
#        define LINK_SET_E(n) ((int32_t) offsetof(codegen_link_set_t, e[n]))

/*LEA reg, [p + index]: RBP-relative SIB+disp32 when within +-2 GB of
  &cpu_state + 128, otherwise MOVABS reg, p + ADD reg, index. index != REG_RSP.*/
/*LEA reg, [p] for a global p: 7-byte RBP-relative LEA when within +-2 GB of
  &cpu_state + 128, otherwise 10-byte MOVABS.*/
static void
lx_lea_abs(codeblock_t *block, int reg, void *p)
{
    intptr_t disp = (intptr_t) p - ((intptr_t) &cpu_state + 128);

    if (disp == (int32_t) disp)
        rx_rm(block, 0, 1, 0x8d, reg, REG_RBP, (int32_t) disp);
    else
        rx_mov_ri64(block, reg, (uint64_t) (uintptr_t) p);
}

static void
lx_lea_abs_index(codeblock_t *block, int reg, void *p, int index)
{
    intptr_t disp = (intptr_t) p - ((intptr_t) &cpu_state + 128);

    if (disp == (int32_t) disp)
        lx_abs_index(block, 0, 1, 0x8d, reg, p, index, 0);
    else {
        rx_mov_ri64(block, reg, (uint64_t) (uintptr_t) p);
        rx_rr(block, 0, 1, 0x01, index, reg); /*ADD reg, index*/
    }
}

#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
/*Disarm direct chaining only if a slow-path store raised an event; leaves
  chaining armed across pure VRAM/MMIO writes (e.g. SVGA planar blits).
  Clobbers RAX and R11.*/
static void
emit_disarm_if_events(codeblock_t *block)
{
    int32_t *clean;

    rx_rm(block, 0, 0, 0x0fb7, REG_RAX, REG_RBP, rx_state(&cpu_state.abrt)); /*abrt + smi_line*/
    lx_abs(block, 0, 0, 0x0b, REG_RAX, &cpu_dr_armed);
    lx_abs(block, 0, 1, 0x0b, REG_RAX, &x86_was_reset);         /*+ flush_pending*/
    lx_abs(block, 0, 1, 0x0b, REG_RAX, &cpu_init);              /*+ new_ne*/
    lx_abs(block, 0, 1, 0x0b, REG_RAX, &cpu_force_interpreter); /*+ override_dynarec*/
    lx_abs(block, 0, 1, 0x0b, REG_RAX, &cpu_stpclk);            /*+ throttle_run*/
    lx_abs(block, 0, 1, 0x0b, REG_RAX, &nmi);                   /*+ irq (irq_pad == 0)*/
    clean = rx_jcc(block, RX_CC_Z);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.chain_stop, 0x7fffffff);
    rx_patch(clean, rx_here());
}
#        endif

/*Entered by a jump from the end of a block, with RAX = the exit's slot and
  RBP = &cpu_state + 128. Repeats what exec386_dynarec() and
  exec386_dynarec_dyn() do between that block and the next one, assuming
  nothing in that stretch has anything to do: if any check fails it leaves
  to C exactly as the block's own epilogue did, before any store. On a hit
  it does the stores the C loop would have done and leaves for the next
  block's link entry, which runs on the frame this block's prologue built.

  It returns where to go in R15, and the exit makes the jump: the host
  predicts one jump per exit better than one all exits share.

  is_short leaves out what only C changes: events, NMI, the TSC base, the
  status and CS. A direct routine that fails (build_link_direct_routine())
  enters there, and it goes on to the routine with
  every check unless cpu_state.link_short is the slot's state: the code
  clears it before C runs, and a link with every check sets it.

  Every other register is free: the block has written every guest register
  back, and a miss restores the saved ones from the frame. All branches are
  rel32, so the routine may run across code chunks.*/
static void
build_link_routine(codeblock_t *block)
{
    static const uint8_t jmp_r15[3] = { 0x41, 0xff, 0xe7 }; /*JMP R15*/
    int32_t *miss[LINK_MAX_MISS];
    int      nr_miss = 0;
    int32_t *slow_check;
    int32_t *slow_or_hot;
    int32_t *skip_slow_commit;
    int32_t *no_hot_update;
    int32_t *hot_no_runs;
    int32_t *hot_slow;
    int32_t *dirty_slow;
    int32_t *nmi_set;
    int32_t *nmi_ok;
    int32_t *irq_ok;
    int32_t *no_paging_fast;
    int32_t *rare_flags;
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    int32_t *no_npxc;
#        endif
    int32_t *no_top;
    int32_t *no_flags;
    int32_t *no_chk;
    int32_t *chk_null;
    int32_t *no_two;
    int32_t *one_page;
    int32_t *byte_mask;
    int32_t *no_paging_2;
    void    *after_gate;
    void    *xlat_fast_done;
    void    *hot_done;
    void    *dirty_done;
    void    *rare_flags_done;
    void    *nmi_done;
    void    *irq_done;
    void    *xlat_2_done;
    void    *miss_dest;
    int32_t *key_miss;
    void    *key_done;
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    int32_t *to_ibtc_refill;
    int32_t *ibtc_skip[5];
    int      nr_ibtc_skip = 0;
    int32_t *ibtc_no_static_top;
    int32_t *ibtc_skip_demote_gen;
    int32_t *ibtc_skip_demote_key;
#        endif

    /*Start in a fresh chunk, so the hit path has no chunk-linking jumps*/
    codegen_alloc(block, BLOCK_MAX - JMP_LEN_BYTES);
    codegen_link_rout = rx_here();

    /*Fast-path gate FIRST (before touching 16 MB codegen_link_slots, 8 MB
      readlookup2, or 256 KB codegen_block_hot): when _cycles <= chain_stop
      (every timer/IRQ/slice-end exit to C), jump to slow_check immediately.
      R14D = 0 on the fast path, or R14D = _cycles (> 0) with R10 = new tsc
      after slow_check passes. RAX stays the original primary slot untouched.*/
    rx_rr(block, 0, 0, 0x31, REG_R14, REG_R14); /*XOR R14D, R14D*/
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RBP, rx_state(&cpu_state.chain_stop));
    slow_check = rx_jcc(block, LX_CC_LE);
#        else
    slow_check = rx_jmp(block);
#        endif
    after_gate = rx_here();

    /*RBX = exit slot (or matching set entry), ESI = cs + pc, R8 = pc | cs<<32,
      R15 = entry. Pre-issue the [RBX] slot cache-line load AND the primary
      slot's 256 KB codegen_block_hot[block_nr] load BEFORE CMP R8, R9 so all
      three L2/L3 loads ([RBX], readlookup2, codegen_block_hot) overlap in
      parallel on primary hits. Preserves RAX, R10, and R14.*/
    rx_rr(block, 0, 1, 0x89, REG_RAX, REG_RBX);                    /*MOV RBX, RAX*/
    rx_rm(block, 0, 1, 0x8b, REG_R9, REG_RBX, LINK_SLOT(exit_pc)); /*Pre-issue slot cache line*/
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RBX, LINK_SLOT(entry));
    rx_rm(block, 0, 0, 0x8b, REG_R13, REG_RBX, LINK_SLOT(block_nr));
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
    rx_rm(block, 0, 0, 0x8b, REG_RDX, REG_RBP, rx_state(&cpu_state.seg_cs.base));
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RSI); /*MOV ESI, ECX*/
    rx_rr(block, 0, 0, 0x01, REG_RDX, REG_RSI); /*ADD ESI, EDX*/
    rx_rr(block, 0, 1, 0x89, REG_RDX, REG_R8);  /*MOV R8, RDX*/
    host_x86_SHL64_IMM(block, REG_R8, 32);
    rx_rr(block, 0, 1, 0x09, REG_RCX, REG_R8);  /*OR R8, RCX*/
    rx_rr(block, 0, 0, 0x89, REG_RSI, REG_RDX); /*MOV EDX, ESI*/
    rx_shift_ri(block, 5, REG_RDX, 12);
    lx_abs_index(block, 0, 1, 0x8b, REG_RDX, readlookup2, REG_RDX, 3);
    lx_abs_index(block, 0, 0, 0x8b, REG_RDI, codegen_block_hot, REG_R13, 2);
    rx_rr(block, 0, 1, 0x39, REG_R9, REG_R8); /*CMP R8, R9*/
    key_miss = rx_jcc(block, RX_CC_NZ);
    key_done = rx_here();

    /*Load R12 = mem_page_dirty_bitmap[dirty_bit >> 6] (4 KB L1-resident for
      256 MB RAM) and defer consuming BOTH EDI and R12 until after all L1-hot
      status, CR0, xlat_val, and mem_exec_gen checks.*/
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBX, LINK_SLOT(dirty_bit));
    rx_shift_ri(block, 5, REG_RCX, 6);
    lx_abs_index(block, 0, 1, 0x8b, REG_R12, mem_page_dirty_bitmap, REG_RCX, 3);

    /*R8D bit 1 tracks hot-state update (used==0 or runs_left>0); R14D != 0
      tracks slow-path commit from slow_check.*/
    rx_rr(block, 0, 0, 0x31, REG_R8, REG_R8); /*XOR R8D, R8D*/

    /*Status as when the slot was filled (NPXC class checked only in rare_flags
      for blocks with LINK_SLOT_FLAG_NPXC_DEP).*/
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    lx_abs(block, 0, 0, 0x8b, REG_R9, &codegen_ras_state.link_status);
    rx_rm(block, 0, 0, 0x33, REG_R9, REG_RBX, LINK_SLOT(status)); /*XOR R9D, status | npxc << 16*/
    rx_test_ri(block, REG_R9, 0x0000ffffu & ~(uint32_t) (CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
#        else
    lx_abs(block, 0, 0, 0x0fb7, REG_R9, &cpu_cur_status);
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBP, rx_state(&cpu_state.npxc));
    rx_alu_ri(block, 0, 4, REG_RCX, 0x0f00);
    rx_shift_ri(block, 4, REG_RCX, 16);
    rx_rr(block, 0, 0, 0x09, REG_RCX, REG_R9);                    /*OR R9D, ECX*/
    rx_rm(block, 0, 0, 0x33, REG_R9, REG_RBX, LINK_SLOT(status)); /*XOR R9D, status | npxc << 16*/
    rx_test_ri(block, REG_R9, ~(uint32_t) (CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
#        endif
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    /*CR0[31:30] (PG|CD) check and consume preloaded readlookup2 entry in RDX.
      R9D keeps CR0 >> 30 (bit 1 = PG) for rare_flags below.*/
    rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state.CR0.l));
    rx_shift_ri(block, 5, REG_R9, 30);
    rx_rm(block, 0, 0, 0x0fb6, REG_RCX, REG_RBX, LINK_SLOT(cr0_top2));
    rx_rr(block, 0, 0, 0x39, REG_RCX, REG_R9); /*CMP R9D, ECX*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_test_ri(block, REG_R9, 2);
    no_paging_fast = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 1, 0x3b, REG_RDX, REG_RBX, LINK_SLOT(xlat_val));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    xlat_fast_done  = rx_here();

    /*Physical memory map unchanged since slot was filled.*/
    lx_abs(block, 0, 0, 0x8b, REG_RDX, &mem_exec_gen);
    rx_rm(block, 0, 0, 0x3b, REG_RDX, REG_RBX, LINK_SLOT(mem_exec_gen));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    /*Consume preloaded target entry in R15 (NULL = unlinked slot).*/
    rx_rr(block, 0, 1, 0x85, REG_R15, REG_R15);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);

    /*Consume preloaded codegen_block_hot[block_nr] in EDI: when used==1 and
      runs_left==0, high 9 bits are 0, so one CMP checks gen + used + runs_left.*/
    rx_rm(block, 0, 0, 0x3b, REG_RDI, REG_RBX, LINK_SLOT(gen));
    hot_slow = rx_jcc(block, RX_CC_NZ);
    hot_done = rx_here();

    /*Consume preloaded mem_page_dirty_bitmap word in R12: bit==0 guarantees
      *dirty_mask == 0 without touching 8+ MB pages[]; bit==1 checks exact mask.*/
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBX, LINK_SLOT(dirty_bit));
    rx_rr(block, 0, 1, 0x0fa3, REG_RCX, REG_R12); /*BT R12, RCX*/
    dirty_slow = rx_jcc(block, RX_CC_B);
    dirty_done = rx_here();

    /*Combined target flags + static FPU TOP check as one 16-bit load from
      [RBX + offsetof(flags)]: low byte = flags (TWO_PAGE | CHK_DIRTY | ALIAS),
      high byte = top_spec (bits 0..2 = top, bits 4..6 = mask 0|7, bit 7 = checked).
      On ~90% of hits (non-FPU single-page non-chk_dirty blocks), (word & 0x7003)
      == 0 skips both cpu_state.TOP and 12.6 MB codeblock[] in 3 instructions.*/
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBX, LINK_SLOT(flags));
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_test_ri(block, REG_RCX, 0x700b);
#        else
    rx_test_ri(block, REG_RCX, 0x7003);
#        endif
    rare_flags      = rx_jcc(block, RX_CC_NZ);
    rare_flags_done = rx_here();

    /*Combined cold epilogue test: R8D==0 && R14D==0 means fast gate passed AND
      used==1 && runs_left==0 -> zero memory writes, jump straight to R15!*/
    rx_rr(block, 0, 0, 0x89, REG_R8, REG_RCX);  /*MOV ECX, R8D*/
    rx_rr(block, 0, 0, 0x09, REG_R14, REG_RCX); /*OR ECX, R14D*/
    slow_or_hot = rx_jcc(block, RX_CC_NZ);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*If this exit's primary direct/way-0 site is still unpatched (bit 0 of
      direct_need) while target runs_left==0 (guaranteed when R8D==0), miss
      once to C so codegen_direct_patch() patches it instead of stranding the
      caller in link_rout forever (e.g. when another caller warmed runs_left).*/
    {
        static const uint8_t test_need1[4] = { 0xf6, 0x40, 63, 1 }; /*TEST BYTE PTR [RAX+63], 1*/
        rx_bytes(block, test_need1, 4);
        miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    }
#        endif
    rx_bytes(block, jmp_r15, 3);

    /*Miss: the block's own epilogue, RAX still the original slot.*/
    miss_dest              = rx_here();
    codegen_link_miss_dest = miss_dest;
#        ifdef _WIN64
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM6, REG_RSP, CODEGEN_XMM6_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM7, REG_RSP, CODEGEN_XMM7_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM8, REG_RSP, CODEGEN_XMM8_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM9, REG_RSP, CODEGEN_XMM9_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM10, REG_RSP, CODEGEN_XMM10_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM11, REG_RSP, CODEGEN_XMM11_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM12, REG_RSP, CODEGEN_XMM12_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM13, REG_RSP, CODEGEN_XMM13_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM14, REG_RSP, CODEGEN_XMM14_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM15, REG_RSP, CODEGEN_XMM15_SAVE);
    host_x86_ADD64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
#        else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x48);
#        endif
    host_x86_POP(block, REG_R15);
    host_x86_POP(block, REG_R14);
    host_x86_POP(block, REG_R13);
    host_x86_POP(block, REG_R12);
#        ifdef _WIN64
    host_x86_POP(block, REG_RDI);
    host_x86_POP(block, REG_RSI);
#        endif
    host_x86_POP(block, REG_RBP);
    host_x86_POP(block, REG_RBX);
    host_x86_RET(block);

    /*Cold path: _cycles <= chain_stop. Fast-miss immediately when _cycles <= 0
      (slice ended) before loading any global event/timer variables; otherwise
      run full event and TSC/timer checks and rejoin after_gate with R10 = new
      tsc and R14D = _cycles (> 0).*/
    rx_patch(slow_check, rx_here());
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_rr(block, 0, 0, 0x85, REG_R9, REG_R9);
    miss[nr_miss++] = rx_jcc(block, LX_CC_LE);
#        endif
    rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBP, rx_state(&cpu_state.abrt)); /*abrt and smi_line*/
    lx_abs(block, 0, 0, 0x0b, REG_R9, &cpu_dr_armed);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*Must exit to C before re-arming chain_stop whenever a code page was
      modified (or queued for untrack) so stale direct/IBTC/RAS targets are
      invalidated before any next chain runs.*/
    lx_abs(block, 0, 0, 0x0b, REG_R9, &codegen_smc_pending);
    lx_abs(block, 0, 0, 0x0b, REG_R9, &codegen_untrack_pending);
#        endif
    lx_abs(block, 0, 1, 0x0b, REG_R9, &x86_was_reset);         /*and cpu_flush_pending*/
    lx_abs(block, 0, 1, 0x0b, REG_R9, &cpu_init);              /*and new_ne*/
    lx_abs(block, 0, 1, 0x0b, REG_R9, &cpu_force_interpreter); /*and cpu_override_dynarec*/
    lx_abs(block, 0, 1, 0x0b, REG_R9, &cpu_stpclk);            /*and throttle_run*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);

    lx_abs(block, 0, 0, 0x8b, REG_R9, &nmi);
    rx_rr(block, 0, 0, 0x85, REG_R9, REG_R9);
    nmi_set  = rx_jcc(block, RX_CC_NZ);
    nmi_done = rx_here();

    rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBP, rx_state(&cpu_state.flags));
    rx_test_ri(block, REG_R9, T_FLAG);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_test_ri(block, REG_R9, I_FLAG);
    irq_ok = rx_jcc(block, RX_CC_Z);
    lx_abs(block, 0, 0, 0x0fb6, REG_R9, &cpu_events.irq);
    rx_rr(block, 0, 0, 0x85, REG_R9, REG_R9);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    irq_done = rx_here();
    rx_patch(irq_ok, irq_done);

    /*Slice not used up (R14D = _cycles > 0) and new tsc = tsc_end - R14 > tsc.*/
    rx_rm(block, 0, 0, 0x8b, REG_R14, REG_RBP, rx_state(&cpu_state._cycles));
    rx_rr(block, 0, 0, 0x85, REG_R14, REG_R14);
    miss[nr_miss++] = rx_jcc(block, LX_CC_LE);
    rx_rm(block, 0, 1, 0x8b, REG_R10, REG_RBP, rx_state(&cpu_state.tsc_end));
    rx_rr(block, 0, 1, 0x29, REG_R14, REG_R10); /*SUB R10, R14: R14 is positive and zero-extended*/
    lx_abs(block, 0, 1, 0x3b, REG_R10, &tsc);
    miss[nr_miss++] = rx_jcc(block, LX_CC_LE);
    lx_abs(block, 0, 1, 0x8b, REG_R9, &timer_target);
    rx_rr(block, 0, 1, 0x29, REG_R10, REG_R9); /*SUB R9, R10*/
    rx_rr(block, 0, 1, 0x85, REG_R9, REG_R9);
    miss[nr_miss++] = rx_jcc(block, LX_CC_LE);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*Refresh packed link_status and npxc_class before rejoining after_gate
      (covers any C call that disarmed chain_stop and modified status/npxc).*/
    lx_abs(block, 0, 0, 0x0fb7, REG_RCX, &cpu_cur_status);
    rx_alu_ri(block, 0, 4, REG_RCX, 0xffff & ~(CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ));
    rx_rm(block, 0, 0, 0x0fb6, REG_R9, REG_RBP, rx_state(&cpu_state.seg_cs.access));
    rx_alu_ri(block, 0, 4, REG_R9, 0x60);
    rx_shift_ri(block, 4, REG_R9, 16);
    rx_rr(block, 0, 0, 0x09, REG_R9, REG_RCX);
    lx_abs(block, 0, 0, 0x89, REG_RCX, &codegen_ras_state.link_status);
    rx_rm(block, 0, 0, 0x0fb7, REG_RDX, REG_RBP, rx_state(&cpu_state.npxc));
    rx_rr(block, 0, 0, 0x89, REG_RDX, REG_R9);
    rx_shift_ri(block, 5, REG_R9, 1);
    rx_rr(block, 0, 0, 0x09, REG_R9, REG_RDX);
    rx_alu_ri(block, 0, 4, REG_RDX, 0x0500);
    lx_abs(block, 0, 0, 0x89, REG_RDX, &codegen_ras_state.npxc_class);
#        endif
    rx_patch(rx_jmp(block), after_gate);

    /*Cold slow-path commit and/or hot-state update:
      R14D > 0   = commit tsc/block_cycles/chain_stop/oldcs/oldcpl/halted/fetch_device
      R14D == -1 = entered from ibtc_link miss; refill IBTC inline if R8D == 0
      R8D bit 1  = update codegen_block_hot[R13] (clear UNUSED, shift runs_left>>1).*/
    rx_patch(slow_or_hot, rx_here());
    rx_rr(block, 0, 0, 0x85, REG_R14, REG_R14);
    skip_slow_commit = rx_jcc(block, LX_CC_LE);
    lx_abs(block, 0, 1, 0x89, REG_R10, &tsc);
    rx_rm(block, 0, 0, 0x89, REG_R14, REG_RBP, rx_state(&cpu_state.block_cycles));
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    lx_abs(block, 0, 1, 0x8b, REG_R9, &timer_target);
    rx_rr(block, 0, 1, 0x29, REG_R10, REG_R9);    /*SUB R9, R10 (rem > 0)*/
    rx_rr(block, 0, 0, 0x31, REG_RCX, REG_RCX);   /*XOR ECX, ECX*/
    rx_rr(block, 0, 0, 0x89, REG_R14, REG_RDX);   /*MOV EDX, R14D (zero-extended)*/
    rx_rr(block, 0, 1, 0x29, REG_R9, REG_RDX);    /*SUB RDX, R9*/
    rx_rr(block, 0, 0, 0x0f43, REG_RCX, REG_RDX); /*CMOVAE ECX, EDX*/
    rx_rm(block, 0, 0, 0x89, REG_RCX, REG_RBP, rx_state(&cpu_state.chain_stop));
#        endif
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBP, rx_state(&cpu_state.seg_cs.seg));
    lx_abs(block, 1, 0, 0x89, REG_RCX, &oldcs);
    rx_rm(block, 0, 0, 0x0fb6, REG_RCX, REG_RBP, rx_state(&cpu_state.seg_cs.access));
    rx_shift_ri(block, 5, REG_RCX, 5);
    rx_alu_ri(block, 0, 4, REG_RCX, 3);
    lx_abs(block, 0, 0, 0x89, REG_RCX, &oldcpl);
    rx_rr(block, 0, 0, 0x31, REG_RCX, REG_RCX);
    lx_abs(block, 0, 0, 0x89, REG_RCX, &cpu_halted);
    lx_abs(block, 0, 0, 0x89, REG_RCX, &cpu_fetch_device);
    rx_test_ri(block, REG_R8, 2);
    no_hot_update = rx_jcc(block, RX_CC_Z);
    rx_patch(skip_slow_commit, rx_here());
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*If we reached skip_slow_commit with (R8D & 2) == 0, then R14D == -1
      (fast hit after an ibtc_link miss) -> refill codegen_ibtc[idx] inline.*/
    rx_test_ri(block, REG_R8, 2);
    to_ibtc_refill = rx_jcc(block, RX_CC_Z);
#        endif

    /*used or runs_left to update in codegen_block_hot[R13] (EDI = old word).*/
    rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RDX);             /*MOV EDX, EDI*/
    rx_shift_ri(block, 5, REG_RDX, CODEGEN_HOT_RUNS_SHIFT); /*SHR EDX, 24 (old runs_left)*/
    rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RCX);             /*MOV ECX, EDI*/
    rx_alu_ri(block, 0, 4, REG_RCX, CODEGEN_HOT_GEN_MASK);  /*AND ECX, 0x007fffff (used=1, runs=0)*/
    rx_rr(block, 0, 0, 0x85, REG_RDX, REG_RDX);             /*TEST EDX, EDX*/
    hot_no_runs = rx_jcc(block, RX_CC_Z);
    rx_shift_ri(block, 5, REG_RDX, 1);                      /*SHR EDX, 1 (new runs_left)*/
    rx_rr(block, 0, 0, 0x89, REG_RDX, REG_RSI);             /*MOV ESI, EDX*/
    rx_shift_ri(block, 4, REG_RDX, CODEGEN_HOT_RUNS_SHIFT); /*SHL EDX, 24*/
    rx_rr(block, 0, 0, 0x09, REG_RDX, REG_RCX);             /*OR ECX, EDX*/
    lx_abs_index(block, 0, 0, 0x89, REG_RCX, codegen_block_hot, REG_R13, 2);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /* When runs_left just reached 0 (ZF=1), miss once to C so codegen_direct_patch()
       can immediately patch this exit instead of stranding it in link_rout fast_hit. */
    rx_rr(block, 0, 0, 0x85, REG_RSI, REG_RSI);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
#        endif
    rx_bytes(block, jmp_r15, 3);
    rx_patch(hot_no_runs, rx_here());
    lx_abs_index(block, 0, 0, 0x89, REG_RCX, codegen_block_hot, REG_R13, 2);
    rx_patch(no_hot_update, rx_here());
    rx_bytes(block, jmp_r15, 3);

    /*Cold gen/hot-state check: mismatch in full 32-bit EDI either means gen
      mismatched (miss) or used==0 / runs_left>0 with matching 23-bit gen.*/
    rx_patch(hot_slow, rx_here());
    rx_rr(block, 0, 0, 0x89, REG_RDI, REG_RCX);
    rx_alu_ri(block, 0, 4, REG_RCX, CODEGEN_HOT_GEN_MASK);
    rx_rm(block, 0, 0, 0x3b, REG_RCX, REG_RBX, LINK_SLOT(gen));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_alu_ri(block, 0, 1, REG_R8, 2); /*OR R8D, 2*/
    rx_patch(rx_jmp(block), hot_done);

    /*Cold exact dirty_mask check: mem_page_dirty_bitmap bit was 1 (or sentinel 0).*/
    rx_patch(dirty_slow, rx_here());
    rx_rm(block, 0, 1, 0x8b, REG_R12, REG_RBX, LINK_SLOT(dirty_mask));
    rx_rm(block, 0, 1, 0x8b, REG_R12, REG_R12, 0);
    rx_rm(block, 0, 1, 0x85, REG_R12, REG_RBX, LINK_SLOT(page_mask));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(rx_jmp(block), dirty_done);

    /*nmi set: miss if nmi_mask, or bit 1 (local APIC NMI), and nmi_enable.*/
    rx_patch(nmi_set, rx_here());
    rx_alu_ri(block, 0, 4, REG_R9, 2);
    lx_abs(block, 0, 0, 0x0b, REG_R9, &nmi_mask);
    nmi_ok = rx_jcc(block, RX_CC_Z);
    rx_patch(nmi_ok, nmi_done);
    lx_abs(block, 0, 0, 0x8b, REG_R9, &nmi_enable);
    rx_rr(block, 0, 0, 0x85, REG_R9, REG_R9);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(rx_jmp(block), nmi_done);

    /*Paging off: compare rammask against low 32 bits of slot->xlat_val.*/
    rx_patch(no_paging_fast, rx_here());
    lx_abs(block, 0, 0, 0x8b, REG_RDX, &rammask);
    rx_rm(block, 0, 0, 0x3b, REG_RDX, REG_RBX, LINK_SLOT(xlat_val));
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(rx_jmp(block), xlat_fast_done);

    /*NPXC class (when NPXC_DEP), static FPU TOP, and/or rare target flags
      (two-page block or entry-check dirty words): check NPXC/TOP first without
      touching codeblock[], then only compute RSI = &codeblock[R13] if
      TWO_PAGE|CHK_DIRTY != 0. Preserves RAX, RBX, RDI, R8, R9, R10, R13, R14, R15.*/
    rx_patch(rare_flags, rx_here());
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    rx_test_ri(block, REG_RCX, LINK_SLOT_FLAG_NPXC_DEP);
    no_npxc = rx_jcc(block, RX_CC_Z);
    lx_abs(block, 0, 0, 0x8b, REG_RDX, &codegen_ras_state.npxc_class);
    rx_rm(block, 0, 0, 0x0fb7, REG_R12, REG_RBX, LINK_SLOT(npxc));
    rx_rr(block, 0, 0, 0x39, REG_R12, REG_RDX); /*CMP EDX, R12D*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(no_npxc, rx_here());
#        endif
    rx_test_ri(block, REG_RCX, 0x7000);
    no_top = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RDX); /*MOV EDX, ECX*/
    rx_shift_ri(block, 5, REG_RDX, 8);          /*SHR EDX, 8 (low 3 bits = expected TOP)*/
    rx_rm(block, 0, 0, 0x33, REG_RDX, REG_RBP, rx_state(&cpu_state.TOP));
    rx_test_ri(block, REG_RDX, 7);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(no_top, rx_here());
    rx_alu_ri(block, 0, 4, REG_RCX, LINK_SLOT_FLAG_TWO_PAGE | LINK_SLOT_FLAG_CHK_DIRTY);
    no_flags = rx_jcc(block, RX_CC_Z);
    rx_patch(no_flags, rare_flags_done);

    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_R12); /*MOV R12D, ECX (flags)*/
    rx_mov_ri(block, REG_RSI, (uint32_t) sizeof(codeblock_t));
    rx_rr(block, 0, 0, 0x0faf, REG_RSI, REG_R13); /*IMUL ESI, R13D*/
    rx_mov_ri64(block, REG_R11, (uint64_t) (uintptr_t) codeblock);
    rx_rr(block, 0, 1, 0x01, REG_R11, REG_RSI);   /*ADD RSI, R11 (&codeblock[R13])*/

    rx_test_ri(block, REG_R12, LINK_SLOT_FLAG_CHK_DIRTY);
    no_chk = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 1, 0x8b, REG_RDX, REG_RSI, LINK_BLOCK(chk_dirty));
    rx_rr(block, 0, 1, 0x85, REG_RDX, REG_RDX);
    chk_null = rx_jcc(block, RX_CC_Z);
    rx_rm(block, 0, 1, 0x8b, REG_RCX, REG_RSI, LINK_BLOCK(page_mask));
    rx_rm(block, 0, 1, 0x23, REG_RCX, REG_RDX, 0); /*AND RCX, word 0*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 1, 0x8b, REG_RCX, REG_RSI, LINK_BLOCK(page_mask2));
    rx_rm(block, 0, 1, 0x23, REG_RCX, REG_RDX, 8); /*AND RCX, word 1*/
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(no_chk, rx_here());
    rx_patch(chk_null, rx_here());

    rx_test_ri(block, REG_R12, LINK_SLOT_FLAG_TWO_PAGE);
    no_two = rx_jcc(block, RX_CC_Z);
    rx_patch(no_two, rare_flags_done);
    rx_rm(block, 0, 1, 0x8b, REG_RCX, REG_RSI, LINK_BLOCK(page_mask2));
    rx_rr(block, 0, 1, 0x85, REG_RCX, REG_RCX);
    one_page = rx_jcc(block, RX_CC_Z);
    rx_patch(one_page, rare_flags_done);
    rx_rm(block, 0, 1, 0x8b, REG_RDX, REG_RSI, LINK_BLOCK(dirty_mask2));
    rx_rm(block, 0, 1, 0x8b, REG_RDX, REG_RDX, 0);
    rx_rr(block, 0, 1, 0x85, REG_RCX, REG_RDX);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RSI, LINK_BLOCK(pc));
    rx_rm(block, 0, 0, 0x0fb7, REG_RDX, REG_RSI, LINK_BLOCK(flags));
    rx_alu_ri(block, 0, 0, REG_RCX, 0x400);
    rx_test_ri(block, REG_RDX, CODEBLOCK_BYTE_MASK);
    byte_mask = rx_jcc(block, RX_CC_Z);
    rx_alu_ri(block, 0, 5, REG_RCX, 0x400 - 0x40);
    rx_patch(byte_mask, rx_here());
    rx_test_ri(block, REG_R9, 2); /*bit 1 = CR0.PG*/
    no_paging_2 = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RDX); /*MOV EDX, ECX*/
    rx_shift_ri(block, 5, REG_RDX, 12);
    lx_abs_index(block, 0, 1, 0x8b, REG_RDX, readlookup2, REG_RDX, 3);
    rx_alu_ri(block, 0, 7, REG_RDX, 0xffffffff);
    miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    rx_rr(block, 0, 1, 0x01, REG_RCX, REG_RDX); /*ADD RDX, RCX*/
    lx_abs(block, 0, 1, 0x2b, REG_RDX, &ram);   /*SUB RDX, ram*/
    xlat_2_done = rx_here();
    rx_rm(block, 0, 0, 0x8b, REG_R11, REG_RSI, LINK_BLOCK(phys_2));
    rx_rr(block, 0, 0, 0x31, REG_RDX, REG_R11); /*XOR R11D, EDX*/
    rx_test_ri(block, REG_R11, 0xfffff000);
    miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    rx_patch(rx_jmp(block), rare_flags_done);
    rx_patch(no_paging_2, rx_here());
    lx_abs(block, 0, 0, 0x8b, REG_RDX, &rammask);
    rx_rr(block, 0, 0, 0x21, REG_RCX, REG_RDX); /*AND EDX, ECX*/
    rx_patch(rx_jmp(block), xlat_2_done);

    /*Key mismatch, with R8 = pc | (cs << 32) already built and ESI = cs + pc:
      read set index directly from RBX->set (already in L1 cache line) and
      probe all 7 packed 64-bit keys in 64-byte-aligned cache line 0 in
      parallel using baseline SSE2 (volatile XMM0..XMM3).*/
    rx_patch(key_miss, rx_here());
    _Static_assert(sizeof(codegen_link_set_t) == 512 && offsetof(codegen_link_set_t, key) == 8
                       && CODEGEN_LINK_SET_WAYS == 7,
                   "codegen_link_set_t layout must match SSE2 7-way key probe");
    /*R9D = slot->set (valid set numbers are 1..CODEGEN_LINK_SETS - 1);
      use R11 as scratch so R10 (new tsc from slow_check) stays intact.*/
    rx_rm(block, 0, 0, 0x0fb7, REG_R9, REG_RBX, LINK_SLOT(set));
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_R11); /*MOV R11D, R9D*/
    rx_alu_ri(block, 0, 5, REG_R11, 1);
    rx_alu_ri(block, 0, 7, REG_R11, CODEGEN_LINK_SETS - 2);
    miss[nr_miss++] = rx_jcc(block, RX_CC_A);
    /*RDI = &codegen_link_sets[set] (set size = 512 = 1 << 9, 64-byte aligned)*/
    rx_shift_ri(block, 4, REG_R9, 9);
    lx_lea_abs_index(block, REG_RDI, codegen_link_sets, REG_R9);
    /*Branchless SSE2 7-way 64-bit key probe across [RDI+0..63]:
      [RDI+0..15]  = {order/pad, key[0]}
      [RDI+16..31] = {key[1], key[2]}
      [RDI+32..47] = {key[3], key[4]}
      [RDI+48..63] = {key[5], key[6]}*/
    {
        static const uint8_t movq_x0_r8[5]     = { 0x66, 0x49, 0x0f, 0x6e, 0xc0 }; /*MOVQ XMM0, R8*/
        static const uint8_t punpcklqdq_x0[4]  = { 0x66, 0x0f, 0x6c, 0xc0 };       /*PUNPCKLQDQ XMM0, XMM0*/
        static const uint8_t movdqa_x1_0[4]    = { 0x66, 0x0f, 0x6f, 0x0f };       /*MOVDQA XMM1, [RDI+0]*/
        static const uint8_t movdqa_x2_16[5]   = { 0x66, 0x0f, 0x6f, 0x57, 0x10 }; /*MOVDQA XMM2, [RDI+16]*/
        static const uint8_t movdqa_x3_32[5]   = { 0x66, 0x0f, 0x6f, 0x5f, 0x20 }; /*MOVDQA XMM3, [RDI+32]*/
        static const uint8_t movdqa_x1_48[5]   = { 0x66, 0x0f, 0x6f, 0x4f, 0x30 }; /*MOVDQA XMM1, [RDI+48]*/
        static const uint8_t pcmpeqd_x1_x0[4]  = { 0x66, 0x0f, 0x76, 0xc8 };       /*PCMPEQD XMM1, XMM0*/
        static const uint8_t pcmpeqd_x2_x0[4]  = { 0x66, 0x0f, 0x76, 0xd0 };       /*PCMPEQD XMM2, XMM0*/
        static const uint8_t pcmpeqd_x3_x0[4]  = { 0x66, 0x0f, 0x76, 0xd8 };       /*PCMPEQD XMM3, XMM0*/
        static const uint8_t movmskps_ecx_1[3] = { 0x0f, 0x50, 0xc9 };             /*MOVMSKPS ECX, XMM1*/
        static const uint8_t movmskps_r12_2[4] = { 0x44, 0x0f, 0x50, 0xe2 };       /*MOVMSKPS R12D, XMM2*/
        static const uint8_t movmskps_r12_3[4] = { 0x44, 0x0f, 0x50, 0xe3 };       /*MOVMSKPS R12D, XMM3*/
        static const uint8_t movmskps_r12_1[4] = { 0x44, 0x0f, 0x50, 0xe1 };       /*MOVMSKPS R12D, XMM1*/
        static const uint8_t bsf_ecx_ecx[3]    = { 0x0f, 0xbc, 0xc9 };             /*BSF ECX, ECX*/

        rx_bytes(block, movq_x0_r8, 5);
        rx_bytes(block, punpcklqdq_x0, 4);
        rx_bytes(block, movdqa_x1_0, 4);
        rx_bytes(block, movdqa_x2_16, 5);
        rx_bytes(block, movdqa_x3_32, 5);
        rx_bytes(block, pcmpeqd_x1_x0, 4);
        rx_bytes(block, pcmpeqd_x2_x0, 4);
        rx_bytes(block, pcmpeqd_x3_x0, 4);
        rx_bytes(block, movmskps_ecx_1, 3);
        rx_bytes(block, movdqa_x1_48, 5);
        rx_bytes(block, pcmpeqd_x1_x0, 4);
        rx_bytes(block, movmskps_r12_2, 4);
        rx_shift_ri(block, 4, REG_R12, 4);
        rx_rr(block, 0, 0, 0x09, REG_R12, REG_RCX);
        rx_bytes(block, movmskps_r12_3, 4);
        rx_shift_ri(block, 4, REG_R12, 8);
        rx_rr(block, 0, 0, 0x09, REG_R12, REG_RCX);
        rx_bytes(block, movmskps_r12_1, 4);
        rx_shift_ri(block, 4, REG_R12, 12);
        rx_rr(block, 0, 0, 0x09, REG_R12, REG_RCX);
        /*Both 32-bit halves must match: bit 2*(w+1) = 1 iff key[w] == R8*/
        rx_rr(block, 0, 0, 0x89, REG_RCX, REG_R12);
        rx_shift_ri(block, 5, REG_R12, 1);
        rx_rr(block, 0, 0, 0x21, REG_R12, REG_RCX);
        rx_alu_ri(block, 0, 4, REG_RCX, 0x5554);
        rx_shift_ri(block, 5, REG_RCX, 2);
        rx_bytes(block, bsf_ecx_ecx, 3);
        miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
        rx_shift_ri(block, 5, REG_RCX, 1);
    }
    /*Zero-swap: point RBX at &set->e[ECX] = RDI + 64 + (ECX << 6).*/
    _Static_assert(offsetof(codegen_link_set_t, e[0]) == 64, "codegen_link_set_t e[0] offset must be 64");
    {
        static const uint8_t lea_rbx_rdi_rcx_64[5] = { 0x48, 0x8d, 0x5c, 0x0f, 0x40 }; /*LEA RBX, [RDI+RCX+64]*/

        rx_shift_ri(block, 4, REG_RCX, 6);
        rx_bytes(block, lea_rbx_rdi_rcx_64, 5);
    }
    /*Load set entry's target entry, block_nr, and codegen_block_hot[block_nr].*/
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RBX, LINK_SLOT(entry));
    rx_rm(block, 0, 0, 0x8b, REG_R13, REG_RBX, LINK_SLOT(block_nr));
    lx_abs_index(block, 0, 0, 0x8b, REG_RDI, codegen_block_hot, REG_R13, 2);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*If this indirect site still has open inline cache ways (direct_need & 3 != 0)
      and this set entry hasn't been tried for direct patching yet (TRIED == 0),
      miss once to C so codegen_direct_patch() promotes it into Ways 1..7.*/
    {
        static const uint8_t test_open[4]  = { 0xf6, 0x40, 63, LINK_SLOT_DIRECT_MASK };  /*TEST BYTE PTR [RAX+63], 3*/
        static const uint8_t test_tried[4] = { 0xf6, 0x43, 63, LINK_SLOT_DIRECT_TRIED }; /*TEST BYTE PTR [RBX+63], 0x80*/
        rx_bytes(block, test_open, 4);
        rx_patch(rx_jcc(block, RX_CC_Z), key_done);
        rx_bytes(block, test_tried, 4);
        miss[nr_miss++] = rx_jcc(block, RX_CC_Z);
    }
#        endif
    rx_patch(rx_jmp(block), key_done);

#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    /*Self-healing inline 2-way IBTC refill on an ibtc_link miss that hit
      link_rout (primary slot or 7-way link set) with used==1 && runs_left==0:
      avoids stranding hot indirect targets on link_rout after MOV CR3 /
      conflict evictions without returning to C. Uses R15 directly when
      STATIC_TOP==0 (skipping 512 KB codegen_direct_entry[]), and demotes
      live way-0 -> way-1 inside the same 64-byte cache line. Entry state:
      R9D = CR0>>30, R13D = block_nr, R15 = slot->entry, RAX = primary slot,
      RBX = matched slot.*/
    rx_patch(to_ibtc_refill, rx_here());
    {
        static const uint8_t test_need1[4] = { 0xf6, 0x40, 63, 1 }; /*TEST BYTE PTR [RAX+63], 1*/
        rx_bytes(block, test_need1, 4);
        miss[nr_miss++] = rx_jcc(block, RX_CC_NZ);
    }
    rx_alu_ri(block, 0, 7, REG_R9, 2); /*PG=1, CD=0*/
    ibtc_skip[nr_ibtc_skip++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x0fb7, REG_RCX, REG_RBX, LINK_SLOT(flags));
    rx_test_ri(block, REG_RCX, 0x8807); /*TWO_PAGE | CHK_DIRTY | ALIAS | CHECKED | NO_IMMED*/
    ibtc_skip[nr_ibtc_skip++] = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x0fb7, REG_R12, REG_RBX, LINK_SLOT(dirty_bit));
    rx_rr(block, 0, 0, 0x85, REG_R12, REG_R12);
    ibtc_skip[nr_ibtc_skip++] = rx_jcc(block, RX_CC_Z);
    /*Blocks with STATIC_TOP==0 && NPXC_DEP==0 use R15 (slot->entry) directly
      without loading the 512 KB codegen_direct_entry[] table.*/
    rx_rr(block, 0, 1, 0x89, REG_R15, REG_R11); /*MOV R11, R15*/
    rx_test_ri(block, REG_RCX, 0x7008);         /*STATIC_TOP | NPXC_DEP?*/
    ibtc_no_static_top = rx_jcc(block, RX_CC_Z);
    lx_abs_index(block, 0, 1, 0x8b, REG_R11, codegen_direct_entry, REG_R13, 3);
    rx_rr(block, 0, 1, 0x85, REG_R11, REG_R11);
    ibtc_skip[nr_ibtc_skip++] = rx_jcc(block, RX_CC_Z);
    rx_patch(ibtc_no_static_top, rx_here());
    lx_abs(block, 0, 0, 0x0fb7, REG_R9, &cpu_cur_status);
    rx_rr(block, 0, 0, 0x89, REG_R9, REG_RCX);
    rx_alu_ri(block, 0, 4, REG_RCX, CPU_STATUS_PMODE | CPU_STATUS_USE32 | CPU_STATUS_V86);
    rx_alu_ri(block, 0, 7, REG_RCX, CPU_STATUS_PMODE | CPU_STATUS_USE32);
    ibtc_skip[nr_ibtc_skip++] = rx_jcc(block, RX_CC_NZ);

    /*Populate 2-way set codegen_ibtc[set*2] (64-byte aligned, hot in L1d).*/
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
    rx_rm(block, 0, 0, 0x8b, REG_RSI, REG_RBP, rx_state(&cpu_state.seg_cs.base));
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RDX);
    rx_shift_ri(block, 5, REG_RDX, CODEGEN_IBTC_SET_BITS);
    rx_rr(block, 0, 0, 0x31, REG_RCX, REG_RDX);
    rx_alu_ri(block, 0, 4, REG_RDX, CODEGEN_IBTC_SET_MASK);
    rx_shift_ri(block, 4, REG_RDX, 6); /*set * 64 bytes (2 ways x 32 bytes)*/
    lx_lea_abs_index(block, REG_RDI, codegen_ibtc, REG_RDX);
    host_x86_SHL64_IMM(block, REG_RSI, 32);
    rx_rr(block, 0, 1, 0x09, REG_RCX, REG_RSI); /*OR RSI, RCX*/
    lx_abs(block, 0, 0, 0x8b, REG_RDX, &codegen_ibtc_gen);
    rx_rm(block, 0, 0, 0x3b, REG_RDX, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, gen));
    ibtc_skip_demote_gen = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 1, 0x3b, REG_RSI, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, key));
    ibtc_skip_demote_key = rx_jcc(block, RX_CC_Z);
    {
        static const uint8_t demote_w0_w1[19] = {
            0x66, 0x0f, 0x6f, 0x07,       /*MOVDQA XMM0, [RDI+0]*/
            0x66, 0x0f, 0x6f, 0x4f, 0x10, /*MOVDQA XMM1, [RDI+16]*/
            0x66, 0x0f, 0x7f, 0x47, 0x20, /*MOVDQA [RDI+32], XMM0*/
            0x66, 0x0f, 0x7f, 0x4f, 0x30  /*MOVDQA [RDI+48], XMM1*/
        };
        rx_bytes(block, demote_w0_w1, 19);
    }
    rx_patch(ibtc_skip_demote_gen, rx_here());
    rx_patch(ibtc_skip_demote_key, rx_here());
    rx_rm(block, 0, 1, 0x89, REG_RSI, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, key));
    rx_rm(block, 0, 1, 0x89, REG_R11, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, entry));
    lx_abs(block, 0, 1, 0x8b, REG_R9, &codegen_ras_state.link_status);
    rx_rm(block, 0, 1, 0x89, REG_R9, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, status));
    rx_rm(block, 0, 0, 0x89, REG_R12, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, dirty_bit));
    for (int c = 0; c < nr_ibtc_skip; c++)
        rx_patch(ibtc_skip[c], rx_here());
    rx_bytes(block, jmp_r15, 3);

    /*Secondary entry point jumped to from ibtc_link on key/gen/status miss
      after _cycles > chain_stop already passed: sets R14D = -1 and skips the
      duplicate _cycles <= chain_stop gate.*/
    codegen_link_from_ibtc = rx_here();
    rx_mov_ri(block, REG_R14, 0xffffffffu);
    rx_patch(rx_jmp(block), after_gate);
#        endif

    if (nr_miss > LINK_MAX_MISS)
        fatal("build_link_routine - too many miss branches\n");
    for (int c = 0; c < nr_miss; c++)
        rx_patch(miss[c], miss_dest);
    codegen_link_rout_end = rx_here();
}

#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
/*L2-resident 64 KB (2048 x 32 B) direct-entry Indirect Branch Target Cache
  (IBTC) with O(1) epoch invalidation (codegen_ibtc_gen++ inside
  codegen_ras_flush). Used by ras_ret misses, non-direct-eligible exits, and
  saturated 4-way indirect sites to jump straight to codegen_direct_entry[nr]
  in one cache-line load without touching 16 MB codegen_link_slots, 8 MB
  readlookup2, 256 KB codegen_block_hot, or codegen_link_sets.*/
static void
build_ibtc_routine(codeblock_t *block)
{
    static const uint8_t jmp_r15[3] = { 0x41, 0xff, 0xe7 }; /*JMP R15*/
    int32_t             *way0_hit;

    codegen_ibtc_link_rout = routine_start(block, 0x200);
    /*Event/IRQ/timer/SMC gate: _cycles > chain_stop*/
    rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RBP, rx_state(&cpu_state.chain_stop));
    rx_patch(rx_jcc(block, LX_CC_LE), codegen_link_rout);

    /*2-way set-associative cache-line-packed IBTC:
      set = (pc ^ (pc >> 12)) & 0xfff; RDI = &codegen_ibtc[set * 2] (64B aligned).
      Way 0 = [RDI+0..31], Way 1 = [RDI+32..63] in the same L1d cache line.*/
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
    rx_rm(block, 0, 0, 0x8b, REG_RSI, REG_RBP, rx_state(&cpu_state.seg_cs.base));
    /*Secondary entry jumped to from codegen_ras_ret_rout where _cycles > chain_stop
      is already checked and ECX = pc, ESI = seg_cs.base are already loaded.*/
    codegen_ibtc_from_ras = rx_here();
    rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RDX);
    rx_shift_ri(block, 5, REG_RDX, CODEGEN_IBTC_SET_BITS);
    rx_rr(block, 0, 0, 0x31, REG_RCX, REG_RDX);
    rx_alu_ri(block, 0, 4, REG_RDX, CODEGEN_IBTC_SET_MASK);
    rx_shift_ri(block, 4, REG_RDX, 6);
    lx_lea_abs_index(block, REG_RDI, codegen_ibtc, REG_RDX);

    /*Pre-issue R15 = way0->entry while building key = (cs << 32) | pc*/
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, entry));
    host_x86_SHL64_IMM(block, REG_RSI, 32);
    rx_rr(block, 0, 1, 0x09, REG_RCX, REG_RSI); /*OR RSI, RCX*/
    rx_rm(block, 0, 1, 0x3b, REG_RSI, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, key));
    way0_hit = rx_jcc(block, RX_CC_Z);
    /*Way 1 probe inside the exact same 64-byte cache line (zero extra cache misses)*/
    rx_rm(block, 0, 1, 0x3b, REG_RSI, REG_RDI, (int32_t) (32 + offsetof(codegen_ibtc_entry_t, key)));
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_link_from_ibtc);
    rx_alu_ri(block, 1, 0, REG_RDI, 32); /*ADD RDI, 32*/
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, entry));
    rx_patch(way0_hit, rx_here());

    /*Combined O(1) epoch + packed link_status validation in one 64-bit load &
      compare. All tracked code writes (CPU, REP, C mem_write, DMA) disarm
      chain_stop = INT32_MAX, and CPL transitions flush IBTC via ibtc_gen++.*/
    lx_abs(block, 0, 1, 0x8b, REG_R9, &codegen_ras_state.link_status);
    rx_rm(block, 0, 1, 0x3b, REG_R9, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, status));
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_link_from_ibtc);

    /*HIT: jump straight into codegen_direct_entry[nr] (includes static-TOP stub)*/
    rx_bytes(block, jmp_r15, 3);
}

_Static_assert(sizeof(codegen_ras_entry_t) == CODEGEN_RAS_STEP,
               "codegen_ras_entry_t must match CODEGEN_RAS_STEP");
/*L1-resident 64-entry circular Return-Address Stack (RAS) helper for paired
  32-bit protected-mode CALL/RET pairs (pushes are inlined in the CALL
  block epilogue to avoid CALL/RET and host stack traffic):
  - codegen_ras_ret_rout: jumped to from an eligible 32-bit RET block with
    RAX = primary link slot (preserved on miss -> codegen_link_rout / miss_dest).
    codegen_ras_tos stores the byte offset (0..CODEGEN_RAS_BYTE_MASK, step 32).
    When _cycles > chain_stop, key matches, entry > CODEGEN_RAS_SKIP, and
    cpu_cur_status + npxc + CPL match, pops tos and jumps straight to
    codegen_direct_entry[ret_nr], bypassing link_rout and link_sets completely.*/
static void
build_ras_routines(codeblock_t *block)
{
    static const uint8_t jmp_r15[3]        = { 0x41, 0xff, 0xe7 };       /*JMP R15*/
    static const uint8_t lea_rdi_r10_r8[4] = { 0x4b, 0x8d, 0x3c, 0x02 }; /*LEA RDI, [R10+R8]*/
    int32_t             *key_resync_pc;
    int32_t             *key_resync_cs;
    void                *key_hit;
    int32_t             *entry_slow;

    codegen_ras_ret_rout = routine_start(block, 0x200);
    /*Event/IRQ/timer/SMC gate: _cycles > chain_stop*/
    rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RBP, rx_state(&cpu_state.chain_stop));
    rx_patch(rx_jcc(block, LX_CC_LE), codegen_link_rout);

    /*R10 = &codegen_ras_state (7-byte RBP-relative LEA when in range, avoiding
      10-byte MOVABS); R8D = tos; RDI = &entries[tos].*/
    lx_lea_abs(block, REG_R10, &codegen_ras_state);
    rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
    rx_bytes(block, lea_rdi_r10_r8, 4);

    /*Straight-line hit path (zero taken branches until JMP R15): compare
      32-bit pc and cs_base directly without SHL/OR.*/
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, entry));
    rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
    rx_rm(block, 0, 0, 0x8b, REG_RSI, REG_RBP, rx_state(&cpu_state.seg_cs.base));
    rx_rm(block, 0, 0, 0x3b, REG_RCX, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, key));
    key_resync_pc = rx_jcc(block, RX_CC_NZ);
    rx_rm(block, 0, 0, 0x3b, REG_RSI, REG_RDI, (int32_t) (offsetof(codegen_ras_entry_t, key) + 4));
    key_resync_cs = rx_jcc(block, RX_CC_NZ);
    key_hit       = rx_here();

    /*Entry state: 0 = unbound (bind once in C), 1 = SKIP (ibtc_link), >1 = direct_entry*/
    rx_alu_ri(block, 1, 7, REG_R15, 1); /*CMP R15, 1*/
    entry_slow = rx_jcc(block, RX_CC_BE);

    /*Verify packed link_status (same cache line as tos via R10). On mismatch
      (e.g. Win98 boot npxc -> 3D game npxc shift), exit once to C so
      codegen_ras_try_bind() pops tos and re-patches cl->status_imm in place.*/
    rx_rm(block, 0, 0, 0x8b, REG_R9, REG_R10, (int32_t) offsetof(codegen_ras_state_t, link_status));
    rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, status));
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_link_miss_dest);

    /*HIT: pop tos = (tos - 32) & CODEGEN_RAS_BYTE_MASK and jump straight into direct_entry*/
    rx_alu_ri(block, 0, 5, REG_R8, CODEGEN_RAS_STEP);
    rx_alu_ri(block, 0, 4, REG_R8, CODEGEN_RAS_BYTE_MASK);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
    rx_bytes(block, jmp_r15, 3);

    /*Cold 1-slot resync if a single unmatched CALL (tail-call / PIC / SEH)
      sits above the return.*/
    rx_patch(key_resync_pc, rx_here());
    rx_patch(key_resync_cs, rx_here());
    rx_alu_ri(block, 0, 5, REG_R8, CODEGEN_RAS_STEP);
    rx_alu_ri(block, 0, 4, REG_R8, CODEGEN_RAS_BYTE_MASK);
    rx_bytes(block, lea_rdi_r10_r8, 4);
    rx_rm(block, 0, 0, 0x3b, REG_RCX, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, key));
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_ibtc_from_ras);
    rx_rm(block, 0, 0, 0x3b, REG_RSI, REG_RDI, (int32_t) (offsetof(codegen_ras_entry_t, key) + 4));
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_ibtc_from_ras);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
    rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, entry));
    rx_patch(rx_jmp(block), key_hit);

    /*Cold entry <= 1 split: ZF=0 -> unbound (C bind), ZF=1 -> SKIP (pop tos + ibtc).
      Popping tos on SKIP keeps the RAS aligned with outer callers after
      codegen_ras_flush() or permanently skipped CALL sites.*/
    rx_patch(entry_slow, rx_here());
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_link_miss_dest);
    rx_alu_ri(block, 0, 5, REG_R8, CODEGEN_RAS_STEP);
    rx_alu_ri(block, 0, 4, REG_R8, CODEGEN_RAS_BYTE_MASK);
    rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
    rx_patch(rx_jmp(block), codegen_ibtc_from_ras);
}
#        endif
#    endif

static void
build_exit_charged(codeblock_t *block, void **entries, int nr, void *route)
{
    for (int c = 1; c <= nr; c++) {
        codegen_alloc(block, 16);
        entries[c - 1] = &block_write_data[block_pos];
        host_x86_ADD32_ABS_IMM(block, &cpu_state._cycles, -c);
        host_x86_JMP(block, route);
    }
}

void *
codegen_exit_dest(void *route, int add)
{
    const int charge = -add;

    if (!add)
        return route;
    if (charge < 1)
        return NULL;
    if ((route == codegen_exit_rout) && (charge <= EXIT_CHARGED_EXIT))
        return codegen_exit_charged[charge - 1];
    if ((route == codegen_gpf_rout) && (charge <= EXIT_CHARGED_GPF))
        return codegen_gpf_charged[charge - 1];
    if ((route == codegen_ss_rout) && (charge <= EXIT_CHARGED_SS))
        return codegen_ss_charged[charge - 1];
    if ((route == codegen_de_rout) && (charge <= EXIT_CHARGED_DE))
        return codegen_de_charged[charge - 1];
    return NULL;
}

void
codegen_backend_init(void)
{
    codeblock_t *block;
    int          c;
    uint8_t      large_block = 0;
    uint8_t      large_hash = 0;

#if defined(__GNUC__) || defined(__clang__)
    codegen_has_sse41 = __builtin_cpu_supports("sse4.1") ? 1 : 0;
    codegen_has_fma   = __builtin_cpu_supports("fma") ? 1 : 0;
    codegen_has_avx2  = __builtin_cpu_supports("avx2") ? 1 : 0;
#endif

    codeblock      = plat_mmap(BLOCK_SIZE * sizeof(codeblock_t), 0, &large_block);
    codeblock_hash = plat_mmap(HASH_SIZE * sizeof(*codeblock_hash), 0, &large_hash);

    if (large_block)
        pclog("Allocated %llu bytes of large pages for codeblock pointers\n", (unsigned long long) (BLOCK_SIZE * sizeof(codeblock_t)));
    if (large_hash)
        pclog("Allocated %llu bytes of large pages for codeblock hashes\n", (unsigned long long) (HASH_SIZE * sizeof(*codeblock_hash)));

    for (c = 0; c < BLOCK_SIZE; c++)
        codeblock[c].valid = 0;

    block_current                           = 0;
    block_pos                               = 0;
    block                                   = &codeblock[block_current];
    codeblock[block_current].head_mem_block = codegen_allocator_allocate(NULL, block_current);
    codeblock[block_current].data           = codeblock_allocator_get_ptr(codeblock[block_current].head_mem_block);
    block_write_data                        = codeblock[block_current].data;
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    codegen_disarm_if_events_rout = routine_start(block, 0x80);
    emit_disarm_if_events(block);
    host_x86_RET(block);
#    endif
    build_loadstore_routines(&codeblock[block_current]);

    codegen_gpf_rout = routine_start(block, 0x100);
#    if _WIN64
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) x86gpf);
    codegen_exit_rout = &block_write_data[block_pos];
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    /*No slots: a block leaving from here is never linked*/
    host_x86_XOR32_REG_REG(block, REG_EAX, REG_EAX);
#    endif
#ifdef _WIN64
    /* XMM6 and XMM7 hold guest FPU/MMX values in blocks, and the Windows
       x64 ABI makes them the caller's: put back what the caller had. */
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM6, REG_RSP, CODEGEN_XMM6_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM7, REG_RSP, CODEGEN_XMM7_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM8, REG_RSP, CODEGEN_XMM8_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM9, REG_RSP, CODEGEN_XMM9_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM10, REG_RSP, CODEGEN_XMM10_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM11, REG_RSP, CODEGEN_XMM11_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM12, REG_RSP, CODEGEN_XMM12_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM13, REG_RSP, CODEGEN_XMM13_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM14, REG_RSP, CODEGEN_XMM14_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM15, REG_RSP, CODEGEN_XMM15_SAVE);
    host_x86_ADD64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
#else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x48);
#endif
    host_x86_POP(block, REG_R15);
    host_x86_POP(block, REG_R14);
    host_x86_POP(block, REG_R13);
    host_x86_POP(block, REG_R12);
#ifdef _WIN64
    host_x86_POP(block, REG_RDI);
    host_x86_POP(block, REG_RSI);
#endif
    host_x86_POP(block, REG_RBP);
    host_x86_POP(block, REG_RBX);
    host_x86_RET(block);

    /*Shared block-entry trampoline: saves callee-saved registers, pins RBP to
      &cpu_state + 128, and jumps to the block entry in RCX (Win64) / RDI (SysV).*/
    codegen_enter_rout_addr = routine_start(block, 0x100);
    codegen_enter_rout      = (void *(*)(const void *)) codegen_enter_rout_addr;
    host_x86_PUSH(block, REG_RBX);
    host_x86_PUSH(block, REG_RBP);
#ifdef _WIN64
    host_x86_PUSH(block, REG_RSI);
    host_x86_PUSH(block, REG_RDI);
#endif
    host_x86_PUSH(block, REG_R12);
    host_x86_PUSH(block, REG_R13);
    host_x86_PUSH(block, REG_R14);
    host_x86_PUSH(block, REG_R15);
#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM6_SAVE, REG_XMM6);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM7_SAVE, REG_XMM7);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM8_SAVE, REG_XMM8);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM9_SAVE, REG_XMM9);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM10_SAVE, REG_XMM10);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM11_SAVE, REG_XMM11);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM12_SAVE, REG_XMM12);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM13_SAVE, REG_XMM13);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM14_SAVE, REG_XMM14);
    host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM15_SAVE, REG_XMM15);
#else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x48);
#endif
    host_x86_MOV64_REG_IMM(block, REG_RBP, ((uintptr_t) &cpu_state) + 128);
    codegen_alloc_bytes(block, 2);
    codegen_addbyte(block, 0xff);
#ifdef _WIN64
    codegen_addbyte(block, 0xe1); /*JMP RCX*/
#else
    codegen_addbyte(block, 0xe7); /*JMP RDI*/
#endif

    /*#SS(0): an operand through SS outside its limit (CHECK_SEG_LIMITS)*/
    codegen_ss_rout = routine_start(block, 0x80);
#    if _WIN64
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) x86ss);
    host_x86_JMP(block, codegen_exit_rout);

    /*#DE(0): divide by zero or quotient overflow (UOP_DIV32/UOP_IDIV32)*/
    codegen_de_rout = routine_start(block, 0x80);
#    if _WIN64
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) x86de);
    host_x86_JMP(block, codegen_exit_rout);

    build_exit_charged(block, codegen_exit_charged, EXIT_CHARGED_EXIT, codegen_exit_rout);
    build_exit_charged(block, codegen_gpf_charged, EXIT_CHARGED_GPF, codegen_gpf_rout);
    build_exit_charged(block, codegen_ss_charged, EXIT_CHARGED_SS, codegen_ss_rout);
    build_exit_charged(block, codegen_de_charged, EXIT_CHARGED_DE, codegen_de_rout);

    for (int is_stos = 0; is_stos < 2; is_stos++) {
        for (int shift = 0; shift < 3; shift++) {
            for (int a32 = 0; a32 < 2; a32++) {
                codegen_rep_rout[is_stos][shift][a32] = routine_start(block, a32 ? 0x580 : 0x280);
                build_rep_routine(block, is_stos, shift, a32, codegen_rep_run[is_stos][shift][a32]);
                if (!is_stos && (shift == 2) && a32)
                    codegen_rep_movsl_end = rx_here();
            }
        }
    }

    {
        x86seg *load_seg[5] = { &cpu_state.seg_ds, &cpu_state.seg_es, &cpu_state.seg_fs, &cpu_state.seg_gs, &cpu_state.seg_ss };

        for (int c = 0; c < 5; c++) {
            codegen_load_seg_rout[c] = routine_start(block, 0x280);
            build_load_seg_routine(block, load_seg[c]);
        }
    }

    for (int is32 = 0; is32 < 2; is32++) {
        for (int stack_32 = 0; stack_32 < 2; stack_32++) {
            codegen_retf_rout[is32][stack_32] = routine_start(block, 0x400);
            build_retf_routine(block, is32, stack_32);
            codegen_call_far_rout[is32][stack_32] = routine_start(block, 0x400);
            build_call_far_routine(block, is32, stack_32);
        }
    }

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    build_link_routine(block);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    build_ibtc_routine(block);
    build_ras_routines(block);
    codegen_direct_init();
#        endif
#    endif

    block_write_data = NULL;

    asm(
        "stmxcsr %0\n"
        : "=m"(cpu_state.old_fp_control));
    cpu_state.trunc_fp_control = cpu_state.old_fp_control | 0x6000;
    cpu_state.sse_fp_control   = (cpu_state.old_fp_control & ~0xe000u) | (cpu_state.mxcsr & 0xe000u);
}

/*
 * Name the shared runtime routine in block 0 containing host address `p`.
 * Routines are emitted sequentially in codegen_backend_init(), so the owning
 * routine is the one with the highest start address <= p.
 */
const char *
codegen_stub_name_at(const void *p)
{
    static const struct {
        void      **addr;
        const char *name;
    } stubs[] = {
        {     &codegen_mem_load_byte,    "mem_load_byte" },
        {     &codegen_mem_load_word,    "mem_load_word" },
        {     &codegen_mem_load_long,    "mem_load_long" },
        {     &codegen_mem_load_quad,    "mem_load_quad" },
        {      &codegen_mem_load_xmm,     "mem_load_xmm" },
        {   &codegen_mem_load_single,  "mem_load_single" },
        {   &codegen_mem_load_double,  "mem_load_double" },
        {  &codegen_mem_load_word_ea, "mem_load_word_ea" },
        {  &codegen_mem_load_long_ea, "mem_load_long_ea" },
        {    &codegen_mem_store_byte,   "mem_store_byte" },
        {    &codegen_mem_store_word,   "mem_store_word" },
        {    &codegen_mem_store_long,   "mem_store_long" },
        {    &codegen_mem_store_quad,   "mem_store_quad" },
        {     &codegen_mem_store_xmm,    "mem_store_xmm" },
        {  &codegen_mem_store_single, "mem_store_single" },
        {  &codegen_mem_store_double, "mem_store_double" },
        {   &codegen_late_rout_start,  "late_limit_stub" },
        {          &codegen_gpf_rout,         "gpf_rout" },
        {         &codegen_exit_rout,        "exit_rout" },
        {   &codegen_enter_rout_addr,       "enter_rout" },
        {           &codegen_ss_rout,          "ss_rout" },
        {           &codegen_de_rout,          "de_rout" },
        {   &codegen_exit_charged[0],     "exit_charged" },
        {    &codegen_gpf_charged[0],      "gpf_charged" },
        {     &codegen_ss_charged[0],       "ss_charged" },
        {     &codegen_de_charged[0],       "de_charged" },
        { &codegen_rep_rout[0][0][0],    "rep_movsb_a16" },
        { &codegen_rep_rout[0][0][1],    "rep_movsb_a32" },
        { &codegen_rep_rout[0][1][0],    "rep_movsw_a16" },
        { &codegen_rep_rout[0][1][1],    "rep_movsw_a32" },
        { &codegen_rep_rout[0][2][0],    "rep_movsl_a16" },
        { &codegen_rep_rout[0][2][1],    "rep_movsl_a32" },
        { &codegen_rep_rout[1][0][0],    "rep_stosb_a16" },
        { &codegen_rep_rout[1][0][1],    "rep_stosb_a32" },
        { &codegen_rep_rout[1][1][0],    "rep_stosw_a16" },
        { &codegen_rep_rout[1][1][1],    "rep_stosw_a32" },
        { &codegen_rep_rout[1][2][0],    "rep_stosl_a16" },
        { &codegen_rep_rout[1][2][1],    "rep_stosl_a32" },
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
        {         &codegen_link_rout,        "link_rout" },
#    endif
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        { &codegen_disarm_if_events_rout, "disarm_if_events" },
        {        &codegen_ibtc_link_rout,        "ibtc_link" },
        {          &codegen_ras_ret_rout,          "ras_ret" },
#    endif
    };
    const char    *best      = "block 0 (unknown)";
    const uint8_t *best_addr = NULL;
    const uint8_t *ptr       = (const uint8_t *) p;

    for (size_t i = 0; i < (sizeof(stubs) / sizeof(stubs[0])); i++) {
        const uint8_t *a = (const uint8_t *) *stubs[i].addr;

        if (a && (a <= ptr) && (!best_addr || (a > best_addr))) {
            best_addr = a;
            best      = stubs[i].name;
        }
    }
    return best;
}

void
codegen_link_rout_info(const void **base, size_t *size)
{
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    if (codegen_link_rout && codegen_link_rout_end &&
        ((const uint8_t *) codegen_link_rout_end > (const uint8_t *) codegen_link_rout)) {
        *base = codegen_link_rout;
        *size = (size_t) ((const uint8_t *) codegen_link_rout_end - (const uint8_t *) codegen_link_rout);
        return;
    }
#    endif
    *base = NULL;
    *size = 0;
}

void
codegen_rep_movsl_info(const void **base, size_t *size)
{
    if (codegen_rep_rout[0][2][1] && codegen_rep_movsl_end &&
        ((const uint8_t *) codegen_rep_movsl_end > (const uint8_t *) codegen_rep_rout[0][2][1])) {
        *base = codegen_rep_rout[0][2][1];
        *size = (size_t) ((const uint8_t *) codegen_rep_movsl_end - (const uint8_t *) codegen_rep_rout[0][2][1]);
        return;
    }
    *base = NULL;
    *size = 0;
}

void
codegen_set_rounding_mode(int mode)
{
    cpu_state.new_fp_control = (cpu_state.old_fp_control & ~0x6000) | (mode << 13);
#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    codegen_ras_state.npxc_class = codegen_npxc_class(cpu_state.npxc);
#    endif
}

#    ifdef CODEGEN_BACKEND_HAS_ENTRY_CHECK
/*The checked block's bytes against memory, through the mapping in _mem_exec[]
  now, which must still be the one it was compiled under: the immediates are
  read from that. Its dirty bits first: written since, it goes to the C loop
  as the link routine sends a block marked by writes and dirty. A difference
  leaves before the first instruction, through the plain exit, with nothing
  done: the C loop then handles it (codegen_block_check()). Ahead of anything
  with state, so it is the same from the link entry, where every register but
  RBP is free as it is on the dispatcher's. R8 = the bytes, R9 = the words to
  compare with*/
static void
entry_check_emit(codeblock_t *block)
{
    const codegen_entry_check_t *c = &codegen_entry_check;

    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) c->dirty);
    rx_mov_ri64(block, REG_RAX, c->dirty_bits[0]);
    rx_rm(block, 0, 1, 0x23, REG_RAX, REG_R9, 0); /*AND RAX, dirty[0]*/
    if (c->dirty_bits[1]) {
        rx_mov_ri64(block, REG_R8, c->dirty_bits[1]);
        rx_rm(block, 0, 1, 0x23, REG_R8, REG_R9, 8); /*AND R8, dirty[1]*/
        rx_rr(block, 0, 1, 0x09, REG_R8, REG_RAX);   /*OR RAX, R8*/
    }
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_exit_rout);
    lx_abs(block, 0, 1, 0x8b, REG_R8, c->exec_slot);
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) c->exec);
    rx_rr(block, 0, 1, 0x39, REG_R9, REG_R8); /*CMP R8, R9*/
    rx_patch(rx_jcc(block, RX_CC_NZ), codegen_exit_rout);
    rx_mov_ri64(block, REG_R9, (uint64_t) (uintptr_t) c->chk);
    for (int n = 0; n < c->nr; n++) {
        rx_rm(block, 0, 1, 0x8b, REG_RAX, REG_R8, (int32_t) (c->offset + c->word[n] * 8));
        rx_rm(block, 0, 1, 0x33, REG_RAX, REG_R9, n * 16);     /*XOR RAX, the bytes*/
        rx_rm(block, 0, 1, 0x85, REG_RAX, REG_R9, n * 16 + 8); /*TEST RAX, the mask*/
        rx_patch(rx_jcc(block, RX_CC_NZ), codegen_exit_rout);
    }
}
#    endif

void
codegen_backend_prologue(codeblock_t *block)
{
    block_pos = BLOCK_START; /*Entry code (callee-saved prologue lives in codegen_enter_rout)*/
    codegen_mem_slow_reset();
    codegen_backend_mxcsr_reset();
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    if (block_pos != BLOCK_START + CODEGEN_LINK_ENTRY_OFFSET)
        fatal("codegen_backend_prologue - link entry at %i\n", block_pos);
    /* Reserve slot 0 exclusively for the block's end epilogue (matching the
       PREFETCHT0 below); mid-block Jcc exits start at slot 1. */
    link_site = 1;
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    direct_exit_valid    = 0;
    ras_epilogue_call_ok = 0;
    ras_epilogue_ret_ok  = 0;
#        endif
#    endif
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    /*The slot of the block's end, which the link routine reads first when
      the block is done: start loading each of its lines now, as the slots
      are seldom in cache. Direct/RAS entries skip past this prefetch.*/
    if (codegen_block_link) {
        uintptr_t slot = (uintptr_t) &codegen_link_slots[get_block_nr(block)][0];

        for (uintptr_t line = slot & ~(uintptr_t) 63; line < slot + sizeof(codegen_link_slot_t); line += 64)
            lx_abs(block, 0, 0, 0x0f18, 1, (void *) line); /*PREFETCHT0*/
    }
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    block_direct_entry_base = &block_write_data[block_pos];
#        endif
#    endif
#    ifdef CODEGEN_BACKEND_HAS_ENTRY_CHECK
    if (codegen_entry_check.nr)
        entry_check_emit(block);
#    endif
    if ((block->flags & CODEBLOCK_HAS_FPU) && !(block->flags & CODEBLOCK_STATIC_TOP)) {
        host_x86_MOV32_REG_ABS(block, REG_EAX, &cpu_state.TOP);
        host_x86_SUB32_REG_IMM(block, REG_EAX, block->TOP);
        host_x86_MOV32_BASE_OFFSET_REG(block, REG_RSP, IREG_TOP_diff_stack_offset, REG_EAX);
    }
    if (block->flags & CODEBLOCK_NO_IMMEDIATES)
        host_x86_MOV64_REG_IMM(block, REG_R12, ((uintptr_t) ram) + 2147483648ULL);
    else if (codegen_fastmem_r12_active)
        host_x86_MOV64_REG_ABS(block, REG_R12, &mem_fastmem_read_base);
}

#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
void
codegen_direct_exit_set(int valid, uint32_t target_pc)
{
    direct_exit_valid = valid;
    direct_exit_pc    = target_pc;
}

void
codegen_ras_compile_reset(void)
{
    ras_call_valid       = 0;
    ras_ret_valid        = 0;
    ras_epilogue_call_ok = 0;
    ras_epilogue_ret_ok  = 0;
}

void
codegen_ras_call_set(uint32_t ret_pc)
{
    ras_call_valid  = 1;
    ras_call_ret_pc = ret_pc;
}

void
codegen_ras_ret_set(void)
{
    ras_ret_valid = 1;
}

void
codegen_ras_exit_ok(int call_ok, int ret_ok)
{
    ras_epilogue_call_ok = call_ok;
    ras_epilogue_ret_ok  = ret_ok;
}

void
codegen_ras_flush(void)
{
    for (uint32_t i = 0; i < CODEGEN_RAS_SIZE; i++)
        codegen_ras[i].entry = CODEGEN_RAS_SKIP;
    if (UNLIKELY(++codegen_ibtc_gen == 0u)) {
        memset(codegen_ibtc, 0, sizeof(codegen_ibtc));
        codegen_ibtc_gen = 1u;
    }
}

void
codegen_ras_flush_vpage(uint32_t vpage)
{
    const uint32_t b = vpage & 32767u;

    if (LIKELY(!(codegen_code_vpage_bloom[b >> 6] & (1ull << (b & 63u)))))
        return;
    codegen_ras_flush();
}

void
codegen_ibtc_insert_nr(uint32_t nr, uint16_t dirty_bit)
{
    /* Only cache 32-bit paged protected-mode blocks (PG=1, CD=0, PM=1, USE32=1,
       V86=0) with a valid non-sentinel dirty_bit. Real-mode/16-bit/unpaged
       transitions (A20, shadow RAM, BIOS POST) stay on link_rout. */
    if ((dirty_bit == 0u) || ((cr0 >> 30) != 2u)
        || ((cpu_cur_status & (CPU_STATUS_PMODE | CPU_STATUS_USE32 | CPU_STATUS_V86))
            != (CPU_STATUS_PMODE | CPU_STATUS_USE32)))
        return;

    /* Never cache virtual-aliased hits (virt != block->pc or cs != block->_cs)
       so surgical O(1) IBTC invalidation on dst_nr's canonical (pc, _cs) key is
       guaranteed to find every live IBTC entry for that block. */
    if ((codeblock[nr].pc != (cs + cpu_state.pc)) || (codeblock[nr]._cs != cs))
        return;

    const uint32_t        pc      = cpu_state.pc;
    const uint64_t        key     = ((uint64_t) cs << 32) | (uint64_t) pc;
    const uint32_t        set     = (pc ^ (pc >> CODEGEN_IBTC_SET_BITS)) & CODEGEN_IBTC_SET_MASK;
    codegen_ibtc_entry_t *e0      = &codegen_ibtc[set * 2u];
    codegen_ibtc_entry_t *e1      = e0 + 1;
    const uint32_t        cur_gen = codegen_ibtc_gen;
    const uint32_t        st      = ((uint32_t) cpu_cur_status & ~(uint32_t) (CPU_STATUS_FPU_PC24 | CPU_STATUS_FPU_RC_NZ))
                                    | ((uint32_t) (cpu_state.seg_cs.access & 0x60u) << 16);
    const int             npxc_d  = (codeblock[nr].flags & CODEBLOCK_NPXC_DEP) != 0;

    /* Fast-return on already-cached (key, gen, status) in either way of the
       64-byte set before touching the 512 KB codegen_direct_entry[] table.
       For NPXC-dependent blocks, verify entry matches so switching PC24/PC64
       variants updates the cached entry in place. */
    if (LIKELY(!npxc_d
               && (((e0->gen == cur_gen) && (e0->key == key) && (e0->status == st))
                   || ((e1->gen == cur_gen) && (e1->key == key) && (e1->status == st)))))
        return;

    uint8_t *entry = codegen_direct_entry[nr];

    if (entry == NULL)
        return;
    if (npxc_d
        && (((e0->gen == cur_gen) && (e0->key == key) && (e0->status == st) && (e0->entry == entry))
            || ((e1->gen == cur_gen) && (e1->key == key) && (e1->status == st) && (e1->entry == entry))))
        return;

    if ((e0->gen == cur_gen) && (e0->key != key))
        *e1 = *e0;
    e0->key       = key;
    e0->entry     = entry;
    e0->status    = st;
    e0->dirty_bit = dirty_bit;
    e0->gen       = cur_gen;
}

void
codegen_ibtc_insert(const codeblock_t *block, uint32_t nr, uint16_t dirty_bit)
{
    if (!block->valid || block->page_mask2 || block->chk_dirty
        || (block->flags & (CODEBLOCK_NO_IMMEDIATES | CODEBLOCK_CHECKED | CODEBLOCK_IN_DIRTY_LIST))
        || (block->pc != (cs + cpu_state.pc))
        || ((codegen_block_hot[nr] & ~CODEGEN_HOT_GEN_MASK) != 0u))
        return;
    codegen_ibtc_insert_nr(nr, dirty_bit);
}

static inline void
codegen_ras_unlink_caller(uint32_t call_nr)
{
    codegen_ras_call_link_t *cl  = &codegen_ras_call_links[call_nr];
    const uint32_t           dst = cl->target_nr;

    if (cl->entry_imm != NULL) {
        const uint64_t zero = 0;
        memcpy(cl->entry_imm, &zero, sizeof(zero));
    }
    if (dst == CODEGEN_DIRECT_NONE)
        return;
    if (cl->prev_in != CODEGEN_DIRECT_NONE)
        codegen_ras_call_links[cl->prev_in].next_in = cl->next_in;
    else
        codegen_ras_in_head[dst] = cl->next_in;
    if (cl->next_in != CODEGEN_DIRECT_NONE)
        codegen_ras_call_links[cl->next_in].prev_in = cl->prev_in;
    cl->target_nr = CODEGEN_DIRECT_NONE;
    cl->prev_in   = CODEGEN_DIRECT_NONE;
    cl->next_in   = CODEGEN_DIRECT_NONE;
}

static void
codegen_ras_unlink_target(uint32_t dst_nr)
{
    uint32_t c   = codegen_ras_in_head[dst_nr];
    uint8_t *ent = codegen_direct_entry[dst_nr];

    codegen_ras_in_head[dst_nr] = CODEGEN_DIRECT_NONE;
    while (c != CODEGEN_DIRECT_NONE) {
        codegen_ras_call_link_t *cl   = &codegen_ras_call_links[c];
        const uint32_t           next = cl->next_in;

        if (cl->entry_imm != NULL) {
            const uint64_t zero = 0;
            memcpy(cl->entry_imm, &zero, sizeof(zero));
        }
        cl->target_nr = CODEGEN_DIRECT_NONE;
        cl->prev_in   = CODEGEN_DIRECT_NONE;
        cl->next_in   = CODEGEN_DIRECT_NONE;
        c             = next;
    }
    /* Surgically invalidate only dst_nr's 2-way IBTC set and any matching
       live RAS slot instead of incrementing codegen_ibtc_gen and wiping all
       8,192 IBTC entries on every single block compile/eviction. Match by BOTH
       direct entry pointer (when non-NULL) and canonical (cs << 32 | pc) key
       because to_ibtc_refill stores slot->entry (&block->data[...]) which can
       differ from block_direct_entry_base. */
    {
        const uint32_t        pc  = codeblock[dst_nr].pc - codeblock[dst_nr]._cs;
        const uint64_t        key = ((uint64_t) codeblock[dst_nr]._cs << 32) | (uint64_t) pc;
        const uint32_t        set = (pc ^ (pc >> CODEGEN_IBTC_SET_BITS)) & CODEGEN_IBTC_SET_MASK;
        codegen_ibtc_entry_t *e0  = &codegen_ibtc[set * 2u];

        if (((ent != NULL) && (e0[0].entry == ent)) || (e0[0].key == key)) {
            e0[0].gen   = 0u;
            e0[0].entry = NULL;
        }
        if (((ent != NULL) && (e0[1].entry == ent)) || (e0[1].key == key)) {
            e0[1].gen   = 0u;
            e0[1].entry = NULL;
        }
        for (uint32_t i = 0; i < CODEGEN_RAS_SIZE; i++) {
            if (((ent != NULL) && (codegen_ras[i].entry == ent)) || (codegen_ras[i].key == key))
                codegen_ras[i].entry = CODEGEN_RAS_SKIP;
        }
    }
}

void
codegen_ras_try_bind(codeblock_t *block, uint32_t nr)
{
    const uint32_t       tos       = codegen_ras_tos;
    codegen_ras_entry_t *ras       = codegen_ras_top();
    uint8_t             *old_entry = ras->entry;
    const uint32_t       cur_st    = codegen_ras_state.link_status;

    if (LIKELY((old_entry != NULL)
               && ((old_entry <= CODEGEN_RAS_SKIP) || (ras->status == cur_st))))
        return;

    const uint64_t key = ((uint64_t) cs << 32) | (uint64_t) cpu_state.pc;
    if (ras->key != key)
        return;

    const uint32_t call_nr   = ras->call_nr;
    const int      is_rebind = (old_entry > CODEGEN_RAS_SKIP);

    /* Pop tos so the RAS stays aligned with the guest call stack even during
       warm-up runs (runs_left > 0) or for permanently ineligible return targets. */
    ras->entry      = CODEGEN_RAS_SKIP;
    codegen_ras_tos = (tos - CODEGEN_RAS_STEP) & CODEGEN_RAS_BYTE_MASK;

    if (call_nr >= BLOCK_SIZE)
        return;
    if (codegen_block_get_runs_left(block) != 0)
        return;

    codegen_ras_call_link_t *cl     = &codegen_ras_call_links[call_nr];
    const codeblock_t       *caller = &codeblock[call_nr];
    uint8_t                 *entry  = codegen_direct_entry[nr];

    if ((cl->entry_imm == NULL) || (cl->status_imm == NULL))
        return;
    if (is_rebind && (++cl->rebind_cnt > 8u)) {
        /* Call site genuinely oscillates npxc/status (e.g. FLDCW wrapper):
           demote to CODEGEN_RAS_SKIP so future RETs pop tos in ras_ret and
           use IBTC directly without bouncing to C. */
        const uint64_t skip = (uint64_t) (uintptr_t) CODEGEN_RAS_SKIP;

        codegen_ras_unlink_caller(call_nr);
        memcpy(cl->entry_imm, &skip, sizeof(skip));
        return;
    }
    if (!caller->valid || (caller->flags & CODEBLOCK_NO_IMMEDIATES)
        || block->page_mask2
        || (block->flags & (CODEBLOCK_NO_IMMEDIATES | CODEBLOCK_CHECKED))
        || (entry == NULL)
        || (block->_cs != caller->_cs)
        || (block->pc != (cs + cpu_state.pc))
        || (((block->phys ^ caller->phys) & ~0xfffu) != 0)
        || (((block->pc ^ caller->pc) & ~0xfffu) != 0)) {
        const uint64_t skip = (uint64_t) (uintptr_t) CODEGEN_RAS_SKIP;

        codegen_ras_unlink_caller(call_nr);
        memcpy(cl->entry_imm, &skip, sizeof(skip));
        return;
    }

    const uint32_t st = cur_st;
    const uint64_t ep = (uint64_t) (uintptr_t) entry;

    if (cl->target_nr != nr) {
        codegen_ras_unlink_caller(call_nr);
        cl->target_nr = nr;
        cl->prev_in   = CODEGEN_DIRECT_NONE;
        cl->next_in   = codegen_ras_in_head[nr];
        if (codegen_ras_in_head[nr] != CODEGEN_DIRECT_NONE)
            codegen_ras_call_links[codegen_ras_in_head[nr]].prev_in = call_nr;
        codegen_ras_in_head[nr] = call_nr;
    }
    memcpy(cl->status_imm, &st, sizeof(st));
    memcpy(cl->entry_imm, &ep, sizeof(ep));
}

static inline void
codegen_direct_sync_tail(uint32_t psite, int use_ibtc)
{
    uint8_t *jmp = codegen_direct_tail_jmp[psite];

    if ((jmp != NULL) && (jmp[0] == 0xe9u)) {
        const uint8_t *target = (const uint8_t *) (use_ibtc ? codegen_ibtc_link_rout : codegen_link_rout);
        const int64_t  diff   = (int64_t) (target - (jmp + 5));

        if ((diff >= INT32_MIN) && (diff <= INT32_MAX)) {
            const int32_t rel = (int32_t) diff;
            memcpy(jmp + 1, &rel, sizeof(rel));
        }
    }
}

static inline void
codegen_direct_sync_need(uint32_t psite)
{
    const uint64_t mask = 1ull << (psite & 63);
    const uint32_t w    = psite >> 6;
    uint8_t        need = 0;

    if ((codegen_direct_eligible[w] & ~codegen_direct_full[w]) & mask)
        need = (codegen_direct_patched[w] & mask) ? 2u : 1u;
    (&codegen_link_slots[0][0])[psite].direct_need = need;
    codegen_direct_sync_tail(psite, need == 0);
}

static inline void
codegen_direct_clear_tried(uint32_t psite)
{
    codegen_link_slot_t *pslot = &(&codegen_link_slots[0][0])[psite];

    pslot->direct_need &= (uint8_t) ~LINK_SLOT_DIRECT_TRIED;
#        ifdef CODEGEN_BACKEND_HAS_LINK_SETS
    if ((pslot->set >= 1u) && (pslot->set < CODEGEN_LINK_SETS)) {
        codegen_link_set_t *lset = &codegen_link_sets[pslot->set];

        for (uint32_t w = 0; w < CODEGEN_LINK_SET_WAYS; w++)
            lset->e[w].direct_need &= (uint8_t) ~LINK_SLOT_DIRECT_TRIED;
    }
#        endif
}

void
codegen_direct_init(void)
{
    memset(codegen_direct_eligible, 0, sizeof(codegen_direct_eligible));
    memset(codegen_direct_patched, 0, sizeof(codegen_direct_patched));
    memset(codegen_direct_full, 0, sizeof(codegen_direct_full));
    memset(codegen_direct_has_sec, 0, sizeof(codegen_direct_has_sec));
    memset(codegen_direct_tail_jmp, 0, sizeof(codegen_direct_tail_jmp));
    memset(codegen_ibtc, 0, sizeof(codegen_ibtc));
    memset(codegen_code_vpage_bloom, 0, sizeof(codegen_code_vpage_bloom));
    codegen_ibtc_gen = 1u;
    codegen_ras_tos  = 0;
    for (uint32_t i = 0; i < CODEGEN_RAS_SIZE; i++) {
        codegen_ras[i].key     = 0;
        codegen_ras[i].entry   = CODEGEN_RAS_SKIP;
        codegen_ras[i].status  = 0;
        codegen_ras[i].call_nr = CODEGEN_DIRECT_NONE;
        codegen_ras[i].pad     = 0;
    }
    codegen_xpage_active_cnt         = 0;
    codegen_xpage_new_since_cr3      = 0;
    codegen_xpage_last_unlink_tsc    = 0;
    codegen_xpage_suppress_until_tsc = 0;
    codegen_xpage_suppressed_dirty   = 0;
    codegen_xpage_rm_any             = 0;
    codegen_xpage_rm_exec_gen        = mem_exec_gen;
    memset(codegen_xpage_pidx_mask, 0, sizeof(codegen_xpage_pidx_mask));
    codegen_xpage_free_head     = 0;
    codegen_xpage_src_free_head = 0;
    for (uint32_t i = 0; i < CODEGEN_XPAGE_SRC_POOL; i++) {
        codegen_xpage_src_pool[i].vpage     = 0;
        codegen_xpage_src_pool[i].phys_page = 0;
        codegen_xpage_src_pool[i].next      = (i + 1 < CODEGEN_XPAGE_SRC_POOL) ? (uint16_t) (i + 1) : CODEGEN_XPAGE_SRC_NONE;
        codegen_xpage_src_pool[i].pad       = 0;
    }
    for (uint32_t i = 0; i < CODEGEN_XPAGE_VHASH_SZ; i++)
        codegen_xpage_vhash[i] = CODEGEN_XPAGE_PAGE_NONE;
    for (uint32_t i = 0; i < CODEGEN_XPAGE_MAX_PAGES; i++) {
        codegen_xpage_pages[i].vpage          = 0;
        codegen_xpage_pages[i].phys_page      = 0;
        codegen_xpage_pages[i].site_head      = CODEGEN_DIRECT_NONE;
        codegen_xpage_pages[i].hot_pos        = CODEGEN_XPAGE_PAGE_NONE;
        codegen_xpage_pages[i].next_free      = (i + 1 < CODEGEN_XPAGE_MAX_PAGES) ? (uint16_t) (i + 1) : CODEGEN_XPAGE_PAGE_NONE;
        codegen_xpage_pages[i].prev_vhash     = CODEGEN_XPAGE_PAGE_NONE;
        codegen_xpage_pages[i].next_vhash     = CODEGEN_XPAGE_PAGE_NONE;
        codegen_xpage_pages[i].src_extra_head = CODEGEN_XPAGE_SRC_NONE;
        codegen_xpage_pages[i].nr_pde         = 0;
        codegen_xpage_pages[i].nr_src         = 0;
        codegen_xpage_pages[i].src_overflow   = 0;
    }
    for (uint32_t c = 0; c < BLOCK_SIZE; c++) {
        codegen_direct_in_head[c]            = CODEGEN_DIRECT_NONE;
        codegen_direct_entry[c]              = NULL;
        codegen_ras_in_head[c]               = CODEGEN_DIRECT_NONE;
        codegen_ras_call_links[c].entry_imm  = NULL;
        codegen_ras_call_links[c].status_imm = NULL;
        codegen_ras_call_links[c].target_nr  = CODEGEN_DIRECT_NONE;
        codegen_ras_call_links[c].rebind_cnt = 0;
        codegen_ras_call_links[c].prev_in    = CODEGEN_DIRECT_NONE;
        codegen_ras_call_links[c].next_in    = CODEGEN_DIRECT_NONE;
    }
    for (uint32_t c = 0; c < CODEGEN_DIRECT_TOTAL_SITES; c++) {
        codegen_direct_sites[c].patch_addr   = NULL;
        codegen_direct_sites[c].cmp_imm_addr = NULL;
        codegen_direct_sites[c].target_pc    = 0;
        codegen_direct_sites[c].target_block = CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].prev_in      = CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].next_in      = CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].prev_xp      = CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].next_xp      = CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].primary_site = (c < CODEGEN_DIRECT_PRIMARY_SITES) ? c : CODEGEN_DIRECT_NONE;
        codegen_direct_sites[c].xpage_idx    = CODEGEN_XPAGE_PAGE_NONE;
        if (c < CODEGEN_DIRECT_PRIMARY_SITES)
            (&codegen_link_slots[0][0])[c].direct_need = 0;
    }
}

static inline uint16_t
codegen_xpage_page_get_or_alloc(uint32_t vpage, uint32_t phys_page, int sup_only)
{
    const uint32_t b = vpage & (CODEGEN_XPAGE_VHASH_SZ - 1);
    uint16_t       idx;

    for (idx = codegen_xpage_vhash[b]; idx != CODEGEN_XPAGE_PAGE_NONE; idx = codegen_xpage_pages[idx].next_vhash) {
        if ((codegen_xpage_pages[idx].vpage == vpage) && (codegen_xpage_pages[idx].phys_page == phys_page)) {
            const uint16_t raw = codegen_xpage_hot[codegen_xpage_pages[idx].hot_pos].page_idx;

            if (!!(raw & CODEGEN_XPAGE_SUP_BIT) != !!sup_only)
                return CODEGEN_XPAGE_PAGE_NONE;
            return idx;
        }
    }
    idx = codegen_xpage_free_head;
    if (idx == CODEGEN_XPAGE_PAGE_NONE)
        return CODEGEN_XPAGE_PAGE_NONE;
    codegen_xpage_free_head = codegen_xpage_pages[idx].next_free;

    codegen_xpage_page_t *p = &codegen_xpage_pages[idx];
    const uint16_t        pos = codegen_xpage_active_cnt++;
    p->vpage                  = vpage;
    p->phys_page              = phys_page;
    p->site_head              = CODEGEN_DIRECT_NONE;
    p->src_extra_head         = CODEGEN_XPAGE_SRC_NONE;
    p->nr_pde                 = 0;
    p->nr_src                 = 0;
    p->src_overflow           = 0;
    p->hot_pos                = pos;
    p->next_free              = CODEGEN_XPAGE_PAGE_NONE;

    codegen_xpage_hot[pos].vpage        = vpage;
    codegen_xpage_hot[pos].phys_page    = phys_page;
    codegen_xpage_hot[pos].page_idx     = idx | (sup_only ? CODEGEN_XPAGE_SUP_BIT : 0u);
    codegen_xpage_hot[pos].sole_src_pde = 0xffffu;
    {
        const uint32_t xp_pidx = vpage >> 10;
        codegen_xpage_pidx_mask[xp_pidx >> 6] |= (1ull << (xp_pidx & 63u));
        codegen_xpage_new_since_cr3 = 1;
    }

    p->prev_vhash = CODEGEN_XPAGE_PAGE_NONE;
    p->next_vhash = codegen_xpage_vhash[b];
    if (p->next_vhash != CODEGEN_XPAGE_PAGE_NONE)
        codegen_xpage_pages[p->next_vhash].prev_vhash = idx;
    codegen_xpage_vhash[b] = idx;

    return idx;
}

static inline void
codegen_xpage_page_free(uint16_t idx)
{
    codegen_xpage_page_t *p    = &codegen_xpage_pages[idx];
    const uint32_t        b    = p->vpage & (CODEGEN_XPAGE_VHASH_SZ - 1);
    const uint16_t        pos  = p->hot_pos;
    const uint16_t        last = --codegen_xpage_active_cnt;

    if (pos != last) {
        codegen_xpage_hot[pos] = codegen_xpage_hot[last];
        codegen_xpage_pages[codegen_xpage_hot[pos].page_idx & CODEGEN_XPAGE_IDX_MASK].hot_pos = pos;
    }

    if (p->prev_vhash != CODEGEN_XPAGE_PAGE_NONE)
        codegen_xpage_pages[p->prev_vhash].next_vhash = p->next_vhash;
    else
        codegen_xpage_vhash[b] = p->next_vhash;
    if (p->next_vhash != CODEGEN_XPAGE_PAGE_NONE)
        codegen_xpage_pages[p->next_vhash].prev_vhash = p->prev_vhash;

    uint16_t sn = p->src_extra_head;
    while (sn != CODEGEN_XPAGE_SRC_NONE) {
        const uint16_t snext            = codegen_xpage_src_pool[sn].next;
        codegen_xpage_src_pool[sn].next = codegen_xpage_src_free_head;
        codegen_xpage_src_free_head     = sn;
        sn                              = snext;
    }
    p->src_extra_head       = CODEGEN_XPAGE_SRC_NONE;
    p->src_overflow         = 0;
    p->nr_pde               = 0;
    p->nr_src               = 0;
    p->hot_pos              = CODEGEN_XPAGE_PAGE_NONE;
    p->prev_vhash           = CODEGEN_XPAGE_PAGE_NONE;
    p->next_vhash           = CODEGEN_XPAGE_PAGE_NONE;
    p->next_free            = codegen_xpage_free_head;
    codegen_xpage_free_head = idx;
}

static inline void
codegen_direct_xp_remove(codegen_direct_site_t *s)
{
    const uint16_t idx = s->xpage_idx;

    if (idx == CODEGEN_XPAGE_PAGE_NONE)
        return;
    codegen_xpage_page_t *p = &codegen_xpage_pages[idx];

    if (s->prev_xp != CODEGEN_DIRECT_NONE)
        codegen_direct_sites[s->prev_xp].next_xp = s->next_xp;
    else
        p->site_head = s->next_xp;
    if (s->next_xp != CODEGEN_DIRECT_NONE)
        codegen_direct_sites[s->next_xp].prev_xp = s->prev_xp;
    s->prev_xp   = CODEGEN_DIRECT_NONE;
    s->next_xp   = CODEGEN_DIRECT_NONE;
    s->xpage_idx = CODEGEN_XPAGE_PAGE_NONE;
    if (p->site_head == CODEGEN_DIRECT_NONE)
        codegen_xpage_page_free(idx);
}

static void
codegen_xpage_unlink_page_idx(uint16_t idx)
{
    codegen_xpage_page_t *p    = &codegen_xpage_pages[idx];
    uint32_t              site = p->site_head;

    p->site_head = CODEGEN_DIRECT_NONE;
    codegen_xpage_page_free(idx);
    while (site != CODEGEN_DIRECT_NONE) {
        codegen_direct_site_t *s    = &codegen_direct_sites[site];
        const uint32_t         next = s->next_xp;
        const uint32_t         dst  = s->target_block;

        CPUPROF_COUNT(direct_unlinks_xpage, 1);
        if (dst != CODEGEN_DIRECT_NONE) {
            const uint32_t psite = s->primary_site;

            if (s->patch_addr != NULL) {
                const int32_t zero = 0;
                memcpy(s->patch_addr + 1, &zero, sizeof(zero));
            }
            if (s->prev_in != CODEGEN_DIRECT_NONE)
                codegen_direct_sites[s->prev_in].next_in = s->next_in;
            else
                codegen_direct_in_head[dst] = s->next_in;
            if (s->next_in != CODEGEN_DIRECT_NONE)
                codegen_direct_sites[s->next_in].prev_in = s->prev_in;
            s->target_block = CODEGEN_DIRECT_NONE;
            s->prev_in      = CODEGEN_DIRECT_NONE;
            s->next_in      = CODEGEN_DIRECT_NONE;
            codegen_direct_full[psite >> 6] &= ~(1ull << (psite & 63));
            if (site == psite)
                codegen_direct_patched[psite >> 6] &= ~(1ull << (psite & 63));
            codegen_direct_sync_need(psite);
            codegen_direct_clear_tried(psite);
            /* Clear primary slot so the first execution after CR3/INVLPG misses
               once to C and immediately re-patches the direct chain even if
               another block already refilled readlookup2 for the target page. */
            (&codegen_link_slots[0][0])[psite].entry = NULL;
        }
        s->prev_xp   = CODEGEN_DIRECT_NONE;
        s->next_xp   = CODEGEN_DIRECT_NONE;
        s->xpage_idx = CODEGEN_XPAGE_PAGE_NONE;
        site         = next;
    }
}

static void
codegen_direct_unlink_site(uint32_t site)
{
    codegen_direct_site_t *s     = &codegen_direct_sites[site];
    const uint32_t         dst   = s->target_block;
    const uint32_t         psite = s->primary_site;

    if (dst == CODEGEN_DIRECT_NONE)
        return;
    if (s->patch_addr != NULL) {
        const int32_t zero = 0;
        memcpy(s->patch_addr + 1, &zero, sizeof(zero));
    }
    if (s->prev_in != CODEGEN_DIRECT_NONE)
        codegen_direct_sites[s->prev_in].next_in = s->next_in;
    else
        codegen_direct_in_head[dst] = s->next_in;
    if (s->next_in != CODEGEN_DIRECT_NONE)
        codegen_direct_sites[s->next_in].prev_in = s->prev_in;
    codegen_direct_xp_remove(s);
    s->target_block = CODEGEN_DIRECT_NONE;
    s->prev_in      = CODEGEN_DIRECT_NONE;
    s->next_in      = CODEGEN_DIRECT_NONE;
    codegen_direct_full[psite >> 6] &= ~(1ull << (psite & 63));
    if (site == psite)
        codegen_direct_patched[psite >> 6] &= ~(1ull << (psite & 63));
    codegen_direct_sync_need(psite);
    codegen_direct_clear_tried(psite);
}

void
codegen_direct_unlink_target(uint32_t dst_nr)
{
    uint32_t site = codegen_direct_in_head[dst_nr];

    codegen_direct_in_head[dst_nr] = CODEGEN_DIRECT_NONE;
    while (site != CODEGEN_DIRECT_NONE) {
        codegen_direct_site_t *s     = &codegen_direct_sites[site];
        const uint32_t         next  = s->next_in;
        const uint32_t         psite = s->primary_site;

        CPUPROF_COUNT(direct_unlinks_target, 1);
        if (s->patch_addr != NULL) {
            const int32_t zero = 0;
            memcpy(s->patch_addr + 1, &zero, sizeof(zero));
        }
        codegen_direct_xp_remove(s);
        s->target_block = CODEGEN_DIRECT_NONE;
        s->prev_in      = CODEGEN_DIRECT_NONE;
        s->next_in      = CODEGEN_DIRECT_NONE;
        codegen_direct_full[psite >> 6] &= ~(1ull << (psite & 63));
        if (site == psite)
            codegen_direct_patched[psite >> 6] &= ~(1ull << (psite & 63));
        codegen_direct_sync_need(psite);
        codegen_direct_clear_tried(psite);
        site = next;
    }
    codegen_ras_unlink_target(dst_nr);
}

static void
codegen_xpage_restore_suppressed_need(void)
{
    const uint32_t nw = (uint32_t) (sizeof(codegen_direct_eligible) / sizeof(codegen_direct_eligible[0]));

    codegen_xpage_suppressed_dirty = 0;
    for (uint32_t w = 0; w < nw; w++) {
        uint64_t bits = codegen_direct_eligible[w] & ~codegen_direct_full[w];

        while (bits) {
            const uint32_t       bit   = (uint32_t) __builtin_ctzll(bits);
            const uint32_t       psite = (w << 6) | bit;
            codegen_link_slot_t *pslot = &(&codegen_link_slots[0][0])[psite];

            bits &= bits - 1u;
            if (pslot->direct_need == 0) {
                const uint64_t m = 1ull << bit;
                pslot->direct_need = (codegen_direct_patched[w] & m) ? 2u : 1u;
            }
        }
    }
}

void
codegen_direct_unlink_xpage(void)
{
    const uint64_t now = tsc;

    if (UNLIKELY(codegen_xpage_rm_any && (mem_exec_gen != codegen_xpage_rm_exec_gen))) {
        codegen_direct_unlink_all();
        codegen_xpage_rm_any      = 0;
        codegen_xpage_rm_exec_gen = mem_exec_gen;
    }
    if (codegen_xpage_last_unlink_tsc && (now >= codegen_xpage_last_unlink_tsc)
        && ((now - codegen_xpage_last_unlink_tsc) < 5000000ull)) {
        /* Full TLB flushes happening < 5M guest cycles apart (e.g. NTLDR/SETUPLDR
           toggling CR0.PG/PE for BIOS calls): suppress xpage SMC patching until
           flushes settle so link_rout avoids self-modifying-code pipeline clears. */
        codegen_xpage_suppress_until_tsc = now + 5000000ull;
    }
    codegen_xpage_last_unlink_tsc = now;
    while (codegen_xpage_active_cnt > 0)
        codegen_xpage_unlink_page_idx(codegen_xpage_hot[codegen_xpage_active_cnt - 1].page_idx & CODEGEN_XPAGE_IDX_MASK);
    memset(codegen_xpage_pidx_mask, 0, sizeof(codegen_xpage_pidx_mask));
    codegen_xpage_new_since_cr3 = 0;
}

void
codegen_direct_unlink_xpage_vpage(uint32_t vpage)
{
    uint16_t idx = codegen_xpage_vhash[vpage & (CODEGEN_XPAGE_VHASH_SZ - 1)];

    while (idx != CODEGEN_XPAGE_PAGE_NONE) {
        const uint16_t next = codegen_xpage_pages[idx].next_vhash;

        if (codegen_xpage_pages[idx].vpage == vpage)
            codegen_xpage_unlink_page_idx(idx);
        idx = next;
    }
}

static inline void
codegen_xpage_record_src(codegen_xpage_page_t *p, uint32_t src_vp, uint32_t src_pp)
{
    const uint16_t spde = (uint16_t) (src_vp >> 10);
    codegen_xpage_pidx_mask[spde >> 6] |= (1ull << (spde & 63u));
    codegen_xpage_new_since_cr3 = 1;

    if (p->nr_pde <= CODEGEN_XPAGE_INLINE_PDE) {
        int found = 0;

        for (uint8_t i = 0; i < p->nr_pde; i++) {
            if (p->src_pde[i] == spde) {
                found = 1;
                break;
            }
        }
        if (!found) {
            if (p->nr_pde < CODEGEN_XPAGE_INLINE_PDE)
                p->src_pde[p->nr_pde++] = spde;
            else
                p->nr_pde = CODEGEN_XPAGE_INLINE_PDE + 1;
            codegen_xpage_hot[p->hot_pos].sole_src_pde = (p->nr_pde == 1) ? p->src_pde[0] : 0xffffu;
        }
    }
    if (!p->src_overflow) {
        int found = 0;

        for (uint8_t i = 0; i < p->nr_src; i++) {
            if ((p->src_vp[i] == src_vp) && (p->src_pp[i] == src_pp)) {
                found = 1;
                break;
            }
        }
        if (!found) {
            for (uint16_t sn = p->src_extra_head; sn != CODEGEN_XPAGE_SRC_NONE; sn = codegen_xpage_src_pool[sn].next) {
                if ((codegen_xpage_src_pool[sn].vpage == src_vp) && (codegen_xpage_src_pool[sn].phys_page == src_pp)) {
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            if (p->nr_src < CODEGEN_XPAGE_INLINE_SRC) {
                p->src_vp[p->nr_src] = src_vp;
                p->src_pp[p->nr_src] = src_pp;
                p->nr_src++;
            } else if (codegen_xpage_src_free_head != CODEGEN_XPAGE_SRC_NONE) {
                const uint16_t sn                   = codegen_xpage_src_free_head;
                codegen_xpage_src_free_head         = codegen_xpage_src_pool[sn].next;
                codegen_xpage_src_pool[sn].vpage     = src_vp;
                codegen_xpage_src_pool[sn].phys_page = src_pp;
                codegen_xpage_src_pool[sn].next      = p->src_extra_head;
                p->src_extra_head                    = sn;
            } else {
                p->src_overflow = 1;
            }
        }
    }
}

void
codegen_direct_revalidate_xpage(const uint32_t *const *pde_pt, const uint8_t *pde_fl, const uint32_t *pde_val)
{
    if (UNLIKELY(codegen_xpage_suppressed_dirty
                 && ((tsc >= codegen_xpage_suppress_until_tsc)
                     || ((codegen_xpage_suppress_until_tsc - tsc) > 5000000ull))))
        codegen_xpage_restore_suppressed_need();
    if (codegen_xpage_active_cnt == 0)
        return;

    /* Scan the compact 12-byte dense hot array backwards so O(1) swap-delete
       in codegen_xpage_page_free() only moves already-processed tail entries.
       Uses the shared precomputed pde_pt[]/pde_fl[]/pde_val[] prepared by mem.c
       (zero stamp checks, branchless 12-ahead PTE prefetch, 4 MB PSE support). */
    for (int k = (int) codegen_xpage_active_cnt - 1; k >= 0; k--) {
#if defined(__GNUC__) || defined(__clang__)
        if (k >= 12) {
            const uint32_t nvp = codegen_xpage_hot[k - 12].vpage;

            __builtin_prefetch(&pde_pt[nvp >> 10][nvp & 0x3ffu], 0, 1);
        }
#endif
        const uint32_t  vp        = codegen_xpage_hot[k].vpage;
        const uint32_t  pp        = codegen_xpage_hot[k].phys_page;
        const uint16_t  raw_idx   = codegen_xpage_hot[k].page_idx;
        const uint16_t  pidx_real = raw_idx & CODEGEN_XPAGE_IDX_MASK;
        const int       sup_only  = !!(raw_idx & CODEGEN_XPAGE_SUP_BIT);
        const uint32_t  pidx      = vp >> 10;
        const uint8_t   dfl       = pde_fl[pidx];
        const uint32_t *dpt       = pde_pt[pidx];
        int             dst_ok    = 0;

        if (LIKELY(!sup_only)) {
            if (LIKELY(dfl & 0x04u)) {
                if (UNLIKELY(dfl & 0x80u)) {
                    if (LIKELY(((pde_val[pidx] & ~0x3fffffu) | ((vp & 0x3ffu) << 12)) == pp))
                        continue;
                } else {
                    const uint32_t dpte = dpt[vp & 0x3ffu];

                    if (LIKELY(((dpte & 0x25u) == 0x25u) && ((dpte & ~0xfffu) == pp)))
                        continue;
                }
            }
        } else if (LIKELY(dfl & 0x02u)) {
            if (UNLIKELY(dfl & 0x80u)) {
                dst_ok = (((pde_val[pidx] & ~0x3fffffu) | ((vp & 0x3ffu) << 12)) == pp);
            } else {
                const uint32_t dpte = dpt[vp & 0x3ffu];
                dst_ok              = (((dpte & 0x21u) == 0x21u) && ((dpte & ~0xfffu) == pp));
            }
            if (LIKELY(dst_ok)) {
                const uint16_t sole = codegen_xpage_hot[k].sole_src_pde;

                if (LIKELY(sole == pidx)) {
                    if (LIKELY(dfl & 0x10u))
                        continue;
                } else if (LIKELY(sole < 1024u)) {
                    const uint8_t sfl = pde_fl[sole];

                    if (LIKELY(!(sfl & 0x01u) || (sfl & 0x10u)))
                        continue;
                } else {
                    codegen_xpage_page_t *sp = &codegen_xpage_pages[pidx_real];

                    if (sp->nr_pde <= CODEGEN_XPAGE_INLINE_PDE) {
                        int all_sup = 1;

                        for (uint8_t i = 0; i < sp->nr_pde; i++) {
                            const uint8_t sfl = pde_fl[sp->src_pde[i]];

                            if ((sfl & 0x01u) && !(sfl & 0x10u)) {
                                all_sup = 0;
                                break;
                            }
                        }
                        if (all_sup)
                            continue;
                    }
                }
            }
        }

        /* Ultra-fast path: when all callers share a single source PDE (stored
           inline in the 12-byte hot entry), check that PDE without ever
           touching 256 KB codegen_xpage_pages[]. */
        const uint16_t sole = codegen_xpage_hot[k].sole_src_pde;
        if (LIKELY(sole < 1024u)) {
            if (!(pde_fl[sole] & 0x01u))
                continue;
        }

        codegen_xpage_page_t *p = &codegen_xpage_pages[pidx_real];

        /* Fast-path A: if every source PDE targeting p is non-present in this
           CR3, no source block targeting p can be reached at all. When
           sole < 1024, that sole PDE was already checked and found present. */
        if ((sole >= 1024u) && (p->nr_pde <= CODEGEN_XPAGE_INLINE_PDE)) {
            int any_pde = 0;

            for (uint8_t i = 0; i < p->nr_pde; i++) {
                if (pde_fl[p->src_pde[i]] & 0x01u) {
                    any_pde = 1;
                    break;
                }
            }
            if (!any_pde)
                continue;
        }

        /* Fast-path B: scan compact unique source-page list (inline + L2 pool)
           without walking site_head or touching cold 12.6 MB codeblock[]. */
        if (!p->src_overflow) {
            int any_src = 0;

            for (uint8_t i = 0; i < p->nr_src; i++) {
                const uint32_t svp   = p->src_vp[i];
                const uint32_t spidx = svp >> 10;

                if (pde_fl[spidx] & 0x01u) {
                    if (pde_fl[spidx] & 0x80u) {
                        if (((pde_val[spidx] & ~0x3fffffu) | ((svp & 0x3ffu) << 12)) == p->src_pp[i]) {
                            any_src = 1;
                            break;
                        }
                    } else {
                        const uint32_t spte = pde_pt[spidx][svp & 0x3ffu];

                        if ((spte & 0x01u) && ((spte & ~0xfffu) == p->src_pp[i])) {
                            any_src = 1;
                            break;
                        }
                    }
                }
            }
            if (!any_src) {
                for (uint16_t sn = p->src_extra_head; sn != CODEGEN_XPAGE_SRC_NONE; sn = codegen_xpage_src_pool[sn].next) {
                    const uint32_t svp   = codegen_xpage_src_pool[sn].vpage;
                    const uint32_t spidx = svp >> 10;

                    if (pde_fl[spidx] & 0x01u) {
                        if (pde_fl[spidx] & 0x80u) {
                            if (((pde_val[spidx] & ~0x3fffffu) | ((svp & 0x3ffu) << 12)) == codegen_xpage_src_pool[sn].phys_page) {
                                any_src = 1;
                                break;
                            }
                        } else {
                            const uint32_t spte = pde_pt[spidx][svp & 0x3ffu];

                            if ((spte & 0x01u) && ((spte & ~0xfffu) == codegen_xpage_src_pool[sn].phys_page)) {
                                any_src = 1;
                                break;
                            }
                        }
                    }
                }
            }
            if (!any_src)
                continue;
        }

        /* Prune stale source-page summaries while walking p->site_head: clear
           and rebuild src_pde[] / src_vp[] from only surviving sites so future
           CR3 switches skip this page immediately via Fast-path A/B. */
        {
            uint16_t sn = p->src_extra_head;

            while (sn != CODEGEN_XPAGE_SRC_NONE) {
                const uint16_t snext            = codegen_xpage_src_pool[sn].next;
                codegen_xpage_src_pool[sn].next = codegen_xpage_src_free_head;
                codegen_xpage_src_free_head     = sn;
                sn                              = snext;
            }
            p->src_extra_head                          = CODEGEN_XPAGE_SRC_NONE;
            p->nr_pde                                  = 0;
            p->nr_src                                  = 0;
            p->src_overflow                            = 0;
            codegen_xpage_hot[p->hot_pos].sole_src_pde = 0xffffu;
        }

        uint32_t site = p->site_head;
        while (site != CODEGEN_DIRECT_NONE) {
            const uint32_t     next_site = codegen_direct_sites[site].next_xp;
            const codeblock_t *src_b     = &codeblock[codegen_direct_site_src_nr(site)];
            const uint32_t     src_vp    = src_b->pc >> 12;
            const uint32_t     src_pp    = src_b->phys & ~0xfffu;
            const uint32_t     spidx     = src_vp >> 10;
            int                unlinked  = 0;

            if (pde_fl[spidx] & 0x01u) {
                int src_hit = 0;

                if (pde_fl[spidx] & 0x80u) {
                    src_hit = (((pde_val[spidx] & ~0x3fffffu) | ((src_vp & 0x3ffu) << 12)) == src_pp);
                } else {
                    const uint32_t spte = pde_pt[spidx][src_vp & 0x3ffu];
                    src_hit             = ((spte & 0x01u) && ((spte & ~0xfffu) == src_pp));
                }
                if (src_hit) {
                    const uint32_t psite = codegen_direct_sites[site].primary_site;

                    CPUPROF_COUNT(direct_unlinks_xpage, 1);
                    codegen_direct_unlink_site(site);
                    (&codegen_link_slots[0][0])[psite].entry = NULL;
                    unlinked                                 = 1;
                }
            }
            if (!unlinked)
                codegen_xpage_record_src(p, src_vp, src_pp);
            site = next_site;
        }
    }
}

void
codegen_direct_clear_block(uint32_t src_nr)
{
    const uint32_t sec_base = CODEGEN_DIRECT_PRIMARY_SITES + src_nr * CODEGEN_DIRECT_SEC_WAYS;

    codegen_direct_unlink_target(src_nr);
    codegen_ras_unlink_caller(src_nr);
    codegen_ras_call_links[src_nr].entry_imm  = NULL;
    codegen_ras_call_links[src_nr].status_imm = NULL;
    codegen_ras_call_links[src_nr].rebind_cnt = 0;
    codegen_direct_entry[src_nr]              = NULL;
    for (uint32_t c = 0; c < CODEGEN_LINK_SLOTS; c++) {
        const uint32_t site = src_nr * CODEGEN_LINK_SLOTS + c;

        codegen_direct_tail_jmp[site] = NULL;
        if (codegen_direct_eligible[site >> 6] & (1ull << (site & 63))) {
            codegen_direct_unlink_site(site);
            codegen_direct_sites[site].patch_addr   = NULL;
            codegen_direct_sites[site].cmp_imm_addr = NULL;
            codegen_direct_sites[site].target_pc    = 0;
            codegen_direct_eligible[site >> 6] &= ~(1ull << (site & 63));
            (&codegen_link_slots[0][0])[site].direct_need = 0;
        }
    }
    if (UNLIKELY(codegen_direct_has_sec[src_nr >> 6] & (1ull << (src_nr & 63u)))) {
        codegen_direct_has_sec[src_nr >> 6] &= ~(1ull << (src_nr & 63u));
        for (uint32_t w = 0; w < CODEGEN_DIRECT_SEC_WAYS; w++) {
            const uint32_t sec_site = sec_base + w;

            if (codegen_direct_sites[sec_site].patch_addr != NULL) {
                codegen_direct_unlink_site(sec_site);
                codegen_direct_sites[sec_site].patch_addr   = NULL;
                codegen_direct_sites[sec_site].cmp_imm_addr = NULL;
                codegen_direct_sites[sec_site].target_pc    = 0;
                codegen_direct_sites[sec_site].primary_site = CODEGEN_DIRECT_NONE;
            }
        }
    }
}

void
codegen_direct_unlink_all(void)
{
    for (uint32_t c = 0; c < BLOCK_SIZE; c++) {
        if ((codegen_direct_in_head[c] != CODEGEN_DIRECT_NONE) || (codegen_ras_in_head[c] != CODEGEN_DIRECT_NONE))
            codegen_direct_unlink_target(c);
    }
    codegen_ras_flush();
}

void
codegen_direct_reset_all(void)
{
    codegen_direct_unlink_all();
    codegen_direct_init();
    mem_fastmem_clear_all();
}

void
codegen_direct_patch(codegen_link_slot_t *from, codeblock_t *block, uint32_t dst_nr)
{
    const uint32_t         site     = (uint32_t) (from - &codegen_link_slots[0][0]);
    const uint64_t         mask     = 1ull << (site & 63);
    const uint32_t         src_nr   = site / CODEGEN_LINK_SLOTS;
    const uint32_t         sec_base = CODEGEN_DIRECT_PRIMARY_SITES + src_nr * CODEGEN_DIRECT_SEC_WAYS;
    const codeblock_t     *src;
    codegen_direct_site_t *s;
    codegen_direct_site_t *ts         = NULL;
    uint32_t               patch_site = site;
    uint8_t               *entry;
    int32_t                rel;
    int                    xpage;
    uint32_t               xp_vp;
    uint32_t               xp_pp;

    const int xpage_suppressed = (tsc < codegen_xpage_suppress_until_tsc)
                                 && ((codegen_xpage_suppress_until_tsc - tsc) <= 5000000ull);
    if (UNLIKELY(codegen_xpage_suppressed_dirty && !xpage_suppressed))
        codegen_xpage_restore_suppressed_need();

    /* Fast L2-resident bitmap filter: skip ineligible sites and sites already
       full (direct target patched, or all ways of a 4-way indirect cache full)
       before touching cold arrays. */
    if (!((codegen_direct_eligible[site >> 6] & ~codegen_direct_full[site >> 6]) & mask)) {
        from->direct_need = 0;
        codegen_direct_sync_tail(site, 1);
        return;
    }
    if (codegen_block_get_runs_left(block) > 1)
        return;
    s = &codegen_direct_sites[site];
    if (s->cmp_imm_addr != NULL) {
        if (s->target_block == dst_nr) {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
            return;
        }
        if (s->target_block == CODEGEN_DIRECT_NONE) {
            patch_site = site;
            ts         = s;
        }
        for (uint32_t w = 0; w < CODEGEN_DIRECT_SEC_WAYS; w++) {
            const uint32_t         sw_idx = sec_base + w;
            codegen_direct_site_t *sw     = &codegen_direct_sites[sw_idx];

            if (sw->primary_site != site)
                continue;
            if (sw->target_block == dst_nr) {
                from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
                return;
            }
            if ((ts == NULL) && (sw->target_block == CODEGEN_DIRECT_NONE)) {
                patch_site = sw_idx;
                ts         = sw;
            }
        }
        if (ts == NULL) {
            codegen_direct_full[site >> 6] |= mask;
            from->direct_need = 0;
            codegen_direct_sync_tail(site, 1);
            return;
        }
    } else {
        if (s->target_block == dst_nr) {
            from->direct_need = 0;
            codegen_direct_sync_tail(site, 1);
            return;
        }
        if (s->target_pc != cpu_state.pc) {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
            return;
        }
        ts = s;
    }
    if (ts->patch_addr == NULL) {
        codegen_direct_eligible[site >> 6] &= ~mask;
        from->direct_need = 0;
        codegen_direct_sync_tail(site, 1);
        return;
    }
    if (block->flags & (CODEBLOCK_NO_IMMEDIATES | CODEBLOCK_CHECKED)) {
        if (s->cmp_imm_addr == NULL) {
            codegen_direct_eligible[site >> 6] &= ~mask;
            from->direct_need = 0;
            codegen_direct_sync_tail(site, 1);
        } else {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
        }
        return;
    }
    entry = codegen_direct_entry[dst_nr];
    if (entry == NULL) {
        if (s->cmp_imm_addr == NULL) {
            codegen_direct_eligible[site >> 6] &= ~mask;
            from->direct_need = 0;
            codegen_direct_sync_tail(site, 1);
        } else {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
        }
        return;
    }
    src = &codeblock[src_nr];
    if ((block->_cs != src->_cs)
        || ((block->status ^ src->status) & CPU_STATUS_HASH_FLAGS)
        || ((src->status & CPU_STATUS_MASK) & ~block->status)) {
        if (s->cmp_imm_addr == NULL) {
            codegen_direct_eligible[site >> 6] &= ~mask;
            from->direct_need = 0;
            codegen_direct_sync_tail(site, 1);
        } else {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
        }
        return;
    }
    {
        const int same_p1 = !(((block->phys ^ src->phys) & ~0xfffu) || ((block->pc ^ src->pc) & ~0xfffu));

        xpage = same_p1 ? 0 : 1;
        xp_vp = block->pc >> 12;
        xp_pp = block->phys & ~0xfffu;
        if (block->page_mask2) {
            const uint32_t vp2 = (block->pc + ((block->flags & CODEBLOCK_BYTE_MASK) ? 0x40u : 0x400u)) >> 12;

            if (vp2 != xp_vp) {
                if (!same_p1) {
                    /* Cross-page entry to a target that also crosses a 4 KB boundary
                       would need two independent xpage tracks; leave on link_rout. */
                    if (s->cmp_imm_addr == NULL) {
                        codegen_direct_eligible[site >> 6] &= ~mask;
                        from->direct_need = 0;
                        codegen_direct_sync_tail(site, 1);
                    } else {
                        from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
                    }
                    return;
                }
                xpage = 1;
                xp_vp = vp2;
                xp_pp = block->phys_2 & ~0xfffu;
            }
        }
    }
    if (xpage && !(src->status & CPU_STATUS_PMODE)) {
        /* Real-mode blocks cannot execute with paging enabled, and addresses
           below 1 MB are invariant across A20 and CR0.PE/PG toggles (invalidated
           only on mem_exec_gen changes). Keep BIOS/NTLDR real-mode chains live
           across CR0 toggle storms without xpage SMC thrashing. */
        const uint32_t blk_p2_va = (block->pc + ((block->flags & CODEBLOCK_BYTE_MASK) ? 0x40u : 0x400u)) & ~0xfffu;
        if ((src->pc < 0x100000u) && (block->pc < 0x100000u) && (block->phys == block->pc)
            && (!block->page_mask2 || ((blk_p2_va < 0x100000u) && ((block->phys_2 & ~0xfffu) == blk_p2_va)))) {
            xpage = 0;
            if (!codegen_xpage_rm_any)
                codegen_xpage_rm_exec_gen = mem_exec_gen;
            codegen_xpage_rm_any = 1;
        }
    }
    if (xpage && UNLIKELY(xpage_suppressed)) {
        from->direct_need              = 0;
        codegen_xpage_suppressed_dirty = 1;
        return;
    }
    int xp_sup = 0;
    if (xpage && (cr0 >> 31) && (CPL != 3)) {
        const uint32_t pd_phys = cr3 & ~0xfffu;
        uint8_t       *pd_base = mem_exec_ptr_fast(pd_phys);
        int            ok      = 0;

        if (pd_base != NULL) {
            const uint32_t *pd      = (const uint32_t *) (pd_base + (pd_phys & (MEM_GRANULARITY_SIZE - 1)));
            const uint32_t  dst_pde = pd[xp_vp >> 10];
            const uint32_t  src_pde = pd[src->pc >> 22];
            const int       src_sup = ((src_pde & 0x85u) == 0x01u)
                                      || ((cr4 & CR4_PSE) && ((src_pde & 0x85u) == 0x81u));

            if ((dst_pde & 0x81u) == 0x01u) {
                const uint32_t pt_phys = dst_pde & ~0xfffu;
                uint8_t       *pt_base = mem_exec_ptr_fast(pt_phys);

                if (pt_base != NULL) {
                    const uint32_t *pt      = (const uint32_t *) (pt_base + (pt_phys & (MEM_GRANULARITY_SIZE - 1)));
                    const uint32_t  dst_pte = pt[xp_vp & 0x3ffu];

                    if ((dst_pte & ~0xfffu) == xp_pp) {
                        if (((dst_pde & 0x25u) == 0x25u) && ((dst_pte & 0x25u) == 0x25u)) {
                            ok = 1;
                        } else if (((dst_pde & 0x21u) == 0x21u) && ((dst_pte & 0x21u) == 0x21u) && src_sup) {
                            xp_sup = 1;
                            ok     = 1;
                        }
                    }
                }
            } else if ((cr4 & CR4_PSE) && ((dst_pde & 0x81u) == 0x81u)
                       && !((cpu_features & CPU_FEATURE_PSE36) && (dst_pde & 0x1e000u))) {
                const uint32_t pse_pp = (dst_pde & ~0x3fffffu) | ((xp_vp & 0x3ffu) << 12);

                if (pse_pp == xp_pp) {
                    if ((dst_pde & 0x25u) == 0x25u) {
                        ok = 1;
                    } else if (((dst_pde & 0x21u) == 0x21u) && src_sup) {
                        xp_sup = 1;
                        ok     = 1;
                    }
                }
            }
        }
        if (!ok) {
            if (s->cmp_imm_addr == NULL) {
                codegen_direct_eligible[site >> 6] &= ~mask;
                from->direct_need = 0;
                codegen_direct_sync_tail(site, 1);
            } else {
                from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
            }
            return;
        }
    }
    if (ts->target_block != CODEGEN_DIRECT_NONE)
        codegen_direct_unlink_site(patch_site);

    uint16_t xp_idx = CODEGEN_XPAGE_PAGE_NONE;
    if (xpage) {
        xp_idx = codegen_xpage_page_get_or_alloc(xp_vp, xp_pp, xp_sup);
        if (xp_idx == CODEGEN_XPAGE_PAGE_NONE) {
            from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
            return;
        }
    }

    if (ts->cmp_imm_addr != NULL) {
        ts->target_pc = cpu_state.pc;
        memcpy(ts->cmp_imm_addr, &ts->target_pc, sizeof(ts->target_pc));
    }
    rel = (int32_t) ((intptr_t) entry - (intptr_t) (ts->patch_addr + 5));
    memcpy(ts->patch_addr + 1, &rel, sizeof(rel));
    CPUPROF_COUNT(direct_patches, 1);

    ts->target_block = dst_nr;
    /* Mark way-0 patched immediately so 386_dynarec.c stays on its L1-hot fast
       path for monomorphic indirect sites; mark full only when all ways are
       populated so up to 4 distinct indirect targets can chain inline. */
    if (patch_site == site)
        codegen_direct_patched[site >> 6] |= mask;
    if (s->cmp_imm_addr == NULL) {
        codegen_direct_full[site >> 6] |= mask;
    } else {
        int all_full = (s->target_block != CODEGEN_DIRECT_NONE);

        for (uint32_t w = 0; all_full && (w < CODEGEN_DIRECT_SEC_WAYS); w++) {
            const codegen_direct_site_t *sw = &codegen_direct_sites[sec_base + w];

            if ((sw->primary_site == site) && (sw->target_block == CODEGEN_DIRECT_NONE))
                all_full = 0;
        }
        if (all_full)
            codegen_direct_full[site >> 6] |= mask;
    }
    codegen_direct_sync_need(site);
    if ((s->cmp_imm_addr != NULL) && (from->direct_need == 2u))
        from->direct_need = 2u | LINK_SLOT_DIRECT_TRIED;
    ts->prev_in      = CODEGEN_DIRECT_NONE;
    ts->next_in      = codegen_direct_in_head[dst_nr];
    if (ts->next_in != CODEGEN_DIRECT_NONE)
        codegen_direct_sites[ts->next_in].prev_in = patch_site;
    codegen_direct_in_head[dst_nr] = patch_site;
    if (xpage) {
        codegen_xpage_page_t *p      = &codegen_xpage_pages[xp_idx];
        const uint32_t        src_vp = src->pc >> 12;
        const uint32_t        src_pp = src->phys & ~0xfffu;

        codegen_xpage_record_src(p, src_vp, src_pp);
        ts->xpage_idx = xp_idx;
        ts->prev_xp   = CODEGEN_DIRECT_NONE;
        ts->next_xp   = p->site_head;
        if (ts->next_xp != CODEGEN_DIRECT_NONE)
            codegen_direct_sites[ts->next_xp].prev_xp = patch_site;
        p->site_head = patch_site;
    }
}

void
codegen_backend_add_cycles_mem(codeblock_t *block, int32_t delta)
{
    if (delta)
        host_x86_ADD32_ABS_IMM(block, &cpu_state._cycles, (uint32_t) delta);
}

static void
codegen_direct_emit_entry(codeblock_t *block)
{
    const uint32_t nr         = get_block_nr(block);
    uint8_t       *link_entry = block_direct_entry_base ? block_direct_entry_base : &block->data[BLOCK_START + CODEGEN_LINK_ENTRY_OFFSET];

    if (block->flags & CODEBLOCK_NO_IMMEDIATES) {
        codegen_direct_entry[nr] = NULL;
        return;
    }
    {
        const uint32_t vp = (block->pc >> 12) & 32767u;
        codegen_code_vpage_bloom[vp >> 6] |= (1ull << (vp & 63u));
    }
    const int has_npxc = (block->flags & CODEBLOCK_NPXC_DEP) != 0;
    const int has_top  = (block->flags & CODEBLOCK_STATIC_TOP) != 0;
    if (!has_npxc && !has_top) {
        codegen_direct_entry[nr] = link_entry;
        return;
    }
    /* NPXC-dependent and/or static-TOP target: verify runtime npxc_class and/or
       (cpu_state.TOP & 7) before entering link_entry. On mismatch, exit cleanly
       to C which dispatches the matching variant or recompiles dynamic TOP. */
    codegen_alloc(block, 64);
    codegen_direct_entry[nr] = &block_write_data[block_pos];
    if (has_npxc) {
        const uint32_t exp_npxc = ((block->status & CPU_STATUS_FPU_PC24) ? 0u : 0x0100u)
                                  | ((block->status & CPU_STATUS_FPU_RC_NZ) ? 0x0400u : 0u);
        host_x86_MOV32_REG_ABS(block, REG_EAX, &codegen_ras_state.npxc_class);
        host_x86_CMP32_REG_IMM(block, REG_EAX, exp_npxc);
        rx_patch(rx_jcc(block, RX_CC_NZ), codegen_exit_rout);
    }
    if (has_top) {
        host_x86_MOV32_REG_ABS(block, REG_EAX, &cpu_state.TOP);
        host_x86_AND32_REG_IMM(block, REG_EAX, 7);
        host_x86_CMP32_REG_IMM(block, REG_EAX, block->TOP);
        rx_patch(rx_jcc(block, RX_CC_NZ), codegen_exit_rout);
    }
    host_x86_JMP(block, link_entry);
}
#    endif

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
/*Leave the block with every register written back and cpu_state.pc set, as
  at its end. The link routine returns through the same register restores on
  a miss. Each exit has a slot of its own, so the block's end and its taken
  branches do not take turns filling the same one; a block with more exits
  than slots shares them from the first again.*/
static void
codegen_x64_link_exit_slot(codeblock_t *block, int slot_idx, int can_direct)
{
    const uint32_t       src_nr = get_block_nr(block);
    codegen_link_slot_t *slot   = &codegen_link_slots[src_nr][slot_idx];

#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
    const int use_direct = ((direct_exit_valid == 1) || (direct_exit_valid == 2)) && can_direct;
    const int use_ibtc   = (direct_exit_valid == 3) || ((direct_exit_valid != 0) && !can_direct);
    if (use_direct) {
        const uint32_t         site = src_nr * CODEGEN_LINK_SLOTS + (uint32_t) slot_idx;
        codegen_direct_site_t *s    = &codegen_direct_sites[site];

        codegen_alloc(block, 192);
        host_x86_MOV32_REG_ABS(block, REG_EAX, &cpu_state._cycles);
        rx_rm(block, 0, 0, 0x3b, REG_RAX, REG_RBP, rx_state(&cpu_state.chain_stop));
        if (direct_exit_valid == 2) {
            /* 4-way polymorphic inline indirect-branch cache (JMP/CALL r/m32):
               compares runtime pc against up to four in-stream patched imm32s
               before taking a direct rel32 jump to the cached target. */
            static const uint8_t jle_op[2]  = { 0x7e, 0x00 };
            static const uint8_t cmp_eax[5] = { 0x3d, 0xff, 0xff, 0xff, 0xff };
            static const uint8_t jne_5[2]   = { 0x75, 0x05 };
            const uint32_t       sec_base   = CODEGEN_DIRECT_PRIMARY_SITES + src_nr * CODEGEN_DIRECT_SEC_WAYS;
            uint8_t             *jle_disp;

            rx_bytes(block, jle_op, 2);
            jle_disp = &block_write_data[block_pos - 1];
            rx_rm(block, 0, 0, 0x8b, REG_RAX, REG_RBP, rx_state(&cpu_state.pc));
            /* Way 0 */
            rx_bytes(block, cmp_eax, 5);
            s->cmp_imm_addr = &block_write_data[block_pos - 4];
            rx_bytes(block, jne_5, 2);
            s->patch_addr   = &block_write_data[block_pos];
            s->target_pc    = 0xffffffffu;
            s->target_block = CODEGEN_DIRECT_NONE;
            s->prev_in      = CODEGEN_DIRECT_NONE;
            s->next_in      = CODEGEN_DIRECT_NONE;
            s->prev_xp      = CODEGEN_DIRECT_NONE;
            s->next_xp      = CODEGEN_DIRECT_NONE;
            s->primary_site = site;
            s->xpage_idx    = CODEGEN_XPAGE_PAGE_NONE;
            rx_jmp(block); /* 0xE9 0x00000000: falls through to way 1 until patched */
            /* Ways 1..3 (three secondary slots per block for polymorphic indirect exits) */
            for (uint32_t w = 0; w < CODEGEN_DIRECT_SEC_WAYS; w++) {
                codegen_direct_site_t *sw = &codegen_direct_sites[sec_base + w];

                if (sw->patch_addr == NULL) {
                    rx_bytes(block, cmp_eax, 5);
                    sw->cmp_imm_addr = &block_write_data[block_pos - 4];
                    rx_bytes(block, jne_5, 2);
                    sw->patch_addr   = &block_write_data[block_pos];
                    sw->target_pc    = 0xffffffffu;
                    sw->target_block = CODEGEN_DIRECT_NONE;
                    sw->prev_in      = CODEGEN_DIRECT_NONE;
                    sw->next_in      = CODEGEN_DIRECT_NONE;
                    sw->prev_xp      = CODEGEN_DIRECT_NONE;
                    sw->next_xp      = CODEGEN_DIRECT_NONE;
                    sw->primary_site = site;
                    sw->xpage_idx    = CODEGEN_XPAGE_PAGE_NONE;
                    codegen_direct_has_sec[src_nr >> 6] |= (1ull << (src_nr & 63u));
                    rx_jmp(block); /* 0xE9 0x00000000: falls through until patched */
                }
            }
            codegen_direct_eligible[site >> 6] |= (1ull << (site & 63));
            codegen_direct_patched[site >> 6] &= ~(1ull << (site & 63));
            codegen_direct_full[site >> 6] &= ~(1ull << (site & 63));
            slot->direct_need = 1;
            *jle_disp = (uint8_t) (&block_write_data[block_pos] - (jle_disp + 1));
        } else {
            static const uint8_t jle_5[2] = { 0x7e, 0x05 }; /* JLE +5 over 5-byte JMP rel32 */

            rx_bytes(block, jle_5, 2);
            s->cmp_imm_addr = NULL;
            s->patch_addr   = &block_write_data[block_pos];
            s->target_pc    = direct_exit_pc;
            s->target_block = CODEGEN_DIRECT_NONE;
            s->prev_in      = CODEGEN_DIRECT_NONE;
            s->next_in      = CODEGEN_DIRECT_NONE;
            s->prev_xp      = CODEGEN_DIRECT_NONE;
            s->next_xp      = CODEGEN_DIRECT_NONE;
            s->primary_site = site;
            s->xpage_idx    = CODEGEN_XPAGE_PAGE_NONE;
            codegen_direct_eligible[site >> 6] |= (1ull << (site & 63));
            codegen_direct_patched[site >> 6] &= ~(1ull << (site & 63));
            codegen_direct_full[site >> 6] &= ~(1ull << (site & 63));
            slot->direct_need = 1;
            rx_jmp(block); /* 0xE9 0x00000000: falls through to slow_exit until patched */
        }
    }
    direct_exit_valid = 0;
    if (use_ibtc && !(block->flags & CODEBLOCK_NO_IMMEDIATES)) {
        /* Inline per-site 2-way IBTC fast path so each clean indirect/non-direct
           exit owns its own host indirect JMP R15 (eliminating BTB/IT-TAGE
           thrashing on the shared codegen_ibtc_link_rout). */
        static const uint8_t jmp_r15[3]  = { 0x41, 0xff, 0xe7 }; /* JMP R15 */
        static const uint8_t jz_rel8[2]  = { 0x74, 0x00 };       /* JZ rel8 */
        static const uint8_t jnz_rel8[2] = { 0x75, 0x00 };       /* JNZ rel8 */
        const uint32_t       site        = src_nr * CODEGEN_LINK_SLOTS + (uint32_t) slot_idx;
        int32_t             *j_cycles;
        uint8_t             *j_way0;
        uint8_t             *j_way1_miss;
        uint8_t             *j_status_miss;
        uint8_t             *slow_miss;
        void                *slow_cycles;

        codegen_direct_tail_jmp[site] = NULL;
        codegen_alloc(block, 192);
        /* Event/IRQ/timer/SMC gate: _cycles > chain_stop */
        rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));
        rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RBP, rx_state(&cpu_state.chain_stop));
        j_cycles = rx_jcc(block, LX_CC_LE);

        /* 2-way set-associative IBTC probe: set = (pc ^ (pc >> 12)) & 0xfff */
        rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
        rx_rm(block, 0, 0, 0x8b, REG_RSI, REG_RBP, rx_state(&cpu_state.seg_cs.base));
        rx_rr(block, 0, 0, 0x89, REG_RCX, REG_RDX);
        rx_shift_ri(block, 5, REG_RDX, CODEGEN_IBTC_SET_BITS);
        rx_rr(block, 0, 0, 0x31, REG_RCX, REG_RDX);
        rx_alu_ri(block, 0, 4, REG_RDX, CODEGEN_IBTC_SET_MASK);
        rx_shift_ri(block, 4, REG_RDX, 6);
        lx_lea_abs_index(block, REG_RDI, codegen_ibtc, REG_RDX);

        rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, entry));
        host_x86_SHL64_IMM(block, REG_RSI, 32);
        rx_rr(block, 0, 1, 0x09, REG_RCX, REG_RSI); /* OR RSI, RCX */
        rx_rm(block, 0, 1, 0x3b, REG_RSI, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, key));
        rx_bytes(block, jz_rel8, 2);
        j_way0 = &block_write_data[block_pos - 1];

        rx_rm(block, 0, 1, 0x3b, REG_RSI, REG_RDI, (int32_t) (32 + offsetof(codegen_ibtc_entry_t, key)));
        rx_bytes(block, jnz_rel8, 2);
        j_way1_miss = &block_write_data[block_pos - 1];
        rx_alu_ri(block, 1, 0, REG_RDI, 32);
        rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, entry));

        *j_way0 = (uint8_t) (&block_write_data[block_pos] - (j_way0 + 1));
        lx_abs(block, 0, 1, 0x8b, REG_R9, &codegen_ras_state.link_status);
        rx_rm(block, 0, 1, 0x3b, REG_R9, REG_RDI, (int32_t) offsetof(codegen_ibtc_entry_t, status));
        rx_bytes(block, jnz_rel8, 2);
        j_status_miss = &block_write_data[block_pos - 1];
        rx_bytes(block, jmp_r15, 3);

        slow_miss      = &block_write_data[block_pos];
        *j_way1_miss   = (uint8_t) (slow_miss - (j_way1_miss + 1));
        *j_status_miss = (uint8_t) (slow_miss - (j_status_miss + 1));
        host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
        host_x86_JMP(block, codegen_link_from_ibtc);

        slow_cycles = rx_here();
        rx_patch(j_cycles, slow_cycles);
        host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
        host_x86_JMP(block, codegen_link_rout);
        return;
    }
    codegen_alloc(block, 24);
    host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
    {
        const uint32_t site = src_nr * CODEGEN_LINK_SLOTS + (uint32_t) slot_idx;

        codegen_direct_tail_jmp[site] = use_direct ? &block_write_data[block_pos] : NULL;
    }
    /* Exits with direct_exit_valid==0 may have ibtc_unsafe==1 or !cycles_decreased
       (e.g. STI/IRET/POPF/INT/MOV CR0/OUT) and MUST always enter link_rout.
       Clean non-direct exits (direct_exit_valid==3, e.g. FLDCW/LOAD_SEG/NO_IMMEDIATES,
       or overflow slots on clean exits) enter codegen_ibtc_link_rout directly. */
    host_x86_JMP(block, use_ibtc ? codegen_ibtc_link_rout : codegen_link_rout);
#        else
    host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
    host_x86_JMP(block, codegen_link_rout);
#        endif
}

void
codegen_link_exit(codeblock_t *block)
{
    const int idx      = link_site++;
    const int slot_idx = (idx < CODEGEN_LINK_SLOTS) ? idx : (1 + ((idx - 1) % (CODEGEN_LINK_SLOTS - 1)));

    codegen_x64_link_exit_slot(block, slot_idx, idx < CODEGEN_LINK_SLOTS);
}
#    endif

void
codegen_backend_epilogue(codeblock_t *block)
{
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    if (codegen_block_link) {
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        if (ras_call_valid && ras_epilogue_call_ok && !block->page_mask2
            && !(block->flags & CODEBLOCK_NO_IMMEDIATES)
            && (((block->_cs + ras_call_ret_pc) >> 12) == (block->pc >> 12))) {
            const uint32_t           nr  = get_block_nr(block);
            const uint64_t           key = ((uint64_t) block->_cs << 32) | (uint64_t) ras_call_ret_pc;
            codegen_ras_call_link_t *cl  = &codegen_ras_call_links[nr];

            codegen_alloc(block, 100);
            if (block->_cs == 0)
                rx_mov_ri(block, REG_RCX, ras_call_ret_pc);
            else
                rx_mov_ri64(block, REG_RCX, key);
            rx_mov_ri64(block, REG_RAX, 0);
            cl->entry_imm = &block_write_data[block_pos - 8];
            rx_mov_ri64(block, REG_RDX, ((uint64_t) nr << 32));
            cl->status_imm = &block_write_data[block_pos - 8];
            lx_lea_abs(block, REG_R11, &codegen_ras_state);
            rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R11, (int32_t) offsetof(codegen_ras_state_t, tos));
            rx_alu_ri(block, 0, 0, REG_R8, CODEGEN_RAS_STEP);
            rx_alu_ri(block, 0, 4, REG_R8, CODEGEN_RAS_BYTE_MASK);
            rx_rm(block, 0, 0, 0x89, REG_R8, REG_R11, (int32_t) offsetof(codegen_ras_state_t, tos));
            rx_rr(block, 0, 1, 0x01, REG_R8, REG_R11); /*ADD R11, R8 (&entries[tos])*/
            rx_rm(block, 0, 1, 0x89, REG_RCX, REG_R11, (int32_t) offsetof(codegen_ras_entry_t, key));
            rx_rm(block, 0, 1, 0x89, REG_RAX, REG_R11, (int32_t) offsetof(codegen_ras_entry_t, entry));
            rx_rm(block, 0, 1, 0x89, REG_RDX, REG_R11, (int32_t) offsetof(codegen_ras_entry_t, status));
        }
        if (ras_ret_valid && ras_epilogue_ret_ok) {
            codegen_link_slot_t *slot = &codegen_link_slots[get_block_nr(block)][0];

            direct_exit_valid = 0;
            ras_call_valid    = 0;
            ras_ret_valid     = 0;
            if ((block->_cs == 0) && !(block->flags & CODEBLOCK_NO_IMMEDIATES)) {
                /* Inline per-site RAS hit fast path so each RET site owns its own
                   host indirect JMP R15 in the CPU's BTB/IT-TAGE predictor,
                   eliminating BTB thrashing across hundreds of guest RET sites on
                   the shared codegen_ras_ret_rout. Since block->_cs == 0 and near
                   RET never modifies CS, seg_cs.base is 0 and 32-bit MOV ECX, [RBP+pc]
                   zero-extends RCX to match the 64-bit RAS key ((0 << 32) | pc) in a
                   single compare. Any miss falls back to codegen_ras_ret_rout. */
                static const uint8_t jmp_r15[3]        = { 0x41, 0xff, 0xe7 };       /* JMP R15 */
                static const uint8_t lea_rdi_r10_r8[4] = { 0x4b, 0x8d, 0x3c, 0x02 }; /* LEA RDI, [R10+R8] */
                static const uint8_t jle_rel8[2]       = { 0x7e, 0x00 };             /* JLE rel8 */
                static const uint8_t jnz_rel8[2]       = { 0x75, 0x00 };             /* JNZ rel8 */
                static const uint8_t jbe_rel8[2]       = { 0x76, 0x00 };             /* JBE rel8 */
                uint8_t             *j_cycles;
                uint8_t             *j_key;
                uint8_t             *j_entry;
                uint8_t             *j_status;
                uint8_t             *slow_target;

                codegen_alloc(block, 128);
                /* Event/IRQ/timer/SMC gate: _cycles > chain_stop */
                rx_rm(block, 0, 0, 0x8b, REG_R9, REG_RBP, rx_state(&cpu_state._cycles));
                rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RBP, rx_state(&cpu_state.chain_stop));
                rx_bytes(block, jle_rel8, 2);
                j_cycles = &block_write_data[block_pos - 1];

                /* R10 = &codegen_ras_state; R8D = tos; RDI = &entries[tos] */
                lx_lea_abs(block, REG_R10, &codegen_ras_state);
                rx_rm(block, 0, 0, 0x8b, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
                rx_bytes(block, lea_rdi_r10_r8, 4);

                /* Pre-load entry into R15, zero-extend pc into RCX, compare 64-bit key */
                rx_rm(block, 0, 1, 0x8b, REG_R15, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, entry));
                rx_rm(block, 0, 0, 0x8b, REG_RCX, REG_RBP, rx_state(&cpu_state.pc));
                rx_rm(block, 0, 1, 0x3b, REG_RCX, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, key));
                rx_bytes(block, jnz_rel8, 2);
                j_key = &block_write_data[block_pos - 1];

                /* Entry state: > 1 means bound direct_entry */
                rx_alu_ri(block, 1, 7, REG_R15, 1); /* CMP R15, 1 */
                rx_bytes(block, jbe_rel8, 2);
                j_entry = &block_write_data[block_pos - 1];

                /* Verify packed link_status (same cache line as tos via R10) */
                rx_rm(block, 0, 0, 0x8b, REG_R9, REG_R10, (int32_t) offsetof(codegen_ras_state_t, link_status));
                rx_rm(block, 0, 0, 0x3b, REG_R9, REG_RDI, (int32_t) offsetof(codegen_ras_entry_t, status));
                rx_bytes(block, jnz_rel8, 2);
                j_status = &block_write_data[block_pos - 1];

                /* HIT: pop tos = (tos - 32) & CODEGEN_RAS_BYTE_MASK and jump straight to target */
                rx_alu_ri(block, 0, 5, REG_R8, CODEGEN_RAS_STEP);
                rx_alu_ri(block, 0, 4, REG_R8, CODEGEN_RAS_BYTE_MASK);
                rx_rm(block, 0, 0, 0x89, REG_R8, REG_R10, (int32_t) offsetof(codegen_ras_state_t, tos));
                rx_bytes(block, jmp_r15, 3);

                /* Slow path: fall back to shared codegen_ras_ret_rout */
                slow_target = &block_write_data[block_pos];
                *j_cycles   = (uint8_t) (slow_target - (j_cycles + 1));
                *j_key      = (uint8_t) (slow_target - (j_key + 1));
                *j_entry    = (uint8_t) (slow_target - (j_entry + 1));
                *j_status   = (uint8_t) (slow_target - (j_status + 1));
                host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
                host_x86_JMP(block, codegen_ras_ret_rout);
            } else {
                host_x86_MOV64_REG_ADDR(block, REG_RAX, slot);
                host_x86_JMP(block, codegen_ras_ret_rout);
            }
            codegen_ir_emit_cold_regions(block);
            codegen_mem_slow_emit(block);
            codegen_lazy_stubs_emit(block);
            codegen_direct_emit_entry(block);
            return;
        }
        ras_call_valid = 0;
        ras_ret_valid  = 0;
#        endif
        codegen_x64_link_exit_slot(block, 0, 1);
        codegen_ir_emit_cold_regions(block);
        codegen_mem_slow_emit(block);
        codegen_lazy_stubs_emit(block);
#        ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
        codegen_direct_emit_entry(block);
#        endif
        return;
    }
#    endif
#ifdef _WIN64
    /* XMM6 and XMM7 hold guest FPU/MMX values in blocks, and the Windows
       x64 ABI makes them the caller's: put back what the caller had. */
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM6, REG_RSP, CODEGEN_XMM6_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM7, REG_RSP, CODEGEN_XMM7_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM8, REG_RSP, CODEGEN_XMM8_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM9, REG_RSP, CODEGEN_XMM9_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM10, REG_RSP, CODEGEN_XMM10_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM11, REG_RSP, CODEGEN_XMM11_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM12, REG_RSP, CODEGEN_XMM12_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM13, REG_RSP, CODEGEN_XMM13_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM14, REG_RSP, CODEGEN_XMM14_SAVE);
    host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM15, REG_RSP, CODEGEN_XMM15_SAVE);
    host_x86_ADD64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
#else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x48);
#endif
    host_x86_POP(block, REG_R15);
    host_x86_POP(block, REG_R14);
    host_x86_POP(block, REG_R13);
    host_x86_POP(block, REG_R12);
#ifdef _WIN64
    host_x86_POP(block, REG_RDI);
    host_x86_POP(block, REG_RSI);
#endif
    host_x86_POP(block, REG_RBP);
    host_x86_POP(block, REG_RBX);
    host_x86_RET(block);
    codegen_ir_emit_cold_regions(block);
    codegen_mem_slow_emit(block);
    codegen_lazy_stubs_emit(block);
}
#endif
