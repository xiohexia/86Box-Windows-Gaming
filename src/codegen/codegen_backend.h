#ifndef _CODEGEN_BACKEND_H_
#define _CODEGEN_BACKEND_H_

#if defined __amd64__ || defined _M_X64
#    include "codegen_backend_x86-64.h"
#elif defined __aarch64__ || defined _M_ARM64
#    include "codegen_backend_arm64.h"
#elif defined __loongarch_lp64
#    include "codegen_backend_loongarch64.h"
#else
#    error New dynamic recompiler not implemented on your platform
#endif

void codegen_backend_init(void);
void codegen_backend_prologue(codeblock_t *block);
void codegen_backend_epilogue(codeblock_t *block);

struct ir_data_t;
struct uop_t;

#if defined __amd64__ || defined _M_X64
#    define CODEGEN_BACKEND_HAS_FPU_RC
void codegen_backend_mxcsr_reset(void);
void codegen_backend_mxcsr_flush(codeblock_t *block);
int  codegen_backend_mxcsr_uop_preserves(const struct uop_t *uop);
#else
static __inline void codegen_backend_mxcsr_reset(void) { }
static __inline void codegen_backend_mxcsr_flush(codeblock_t *block) { (void) block; }
static __inline int  codegen_backend_mxcsr_uop_preserves(const struct uop_t *uop) { (void) uop; return 1; }
#endif

struct ir_data_t *codegen_get_ir_data(void);

typedef int (*uOpFn)(codeblock_t *codeblock, struct uop_t *uop);

extern const uOpFn uop_handlers[];

/*MMX_ENTER's fault: #UD with CR0.EM set, #NM for CR0.TS*/
void codegen_mmx_unavailable(void);
/*SSE_ENTER's fault: #UD with !SSE / CR0.EM / !CR4.OSFXSR, #NM for CR0.TS*/
void codegen_sse_unavailable(void);
/*Cold-path upper-page write probe for page-crossing MOVUPS [mem], xmm*/
int codegen_sse_probe_write_byte(uint32_t addr);

/*Register will not be preserved across function calls*/
#define HOST_REG_FLAG_VOLATILE (1 << 0)
/*Register has no byte forms usable here (x86-64 R8-R15: AH-BH can't be
  encoded next to them), so it never holds a register accessed by byte*/
#define HOST_REG_FLAG_NO_BYTE (1 << 1)

typedef struct host_reg_def_t {
    int reg;
    int flags;
} host_reg_def_t;

extern host_reg_def_t codegen_host_reg_list[CODEGEN_HOST_REGS];
extern host_reg_def_t codegen_host_fp_reg_list[CODEGEN_HOST_FP_REGS];

#ifdef CODEGEN_HASH_2WAY
#    if defined(CODEGEN_BACKEND_HAS_BLOCK_LINK) && (defined(__amd64__) || defined(_M_X64))
extern void codegen_link_gen_bump(uint32_t nr);
#    elif defined(CODEGEN_BACKEND_HAS_BLOCK_LINK)
extern void codegen_link_block_changed(codeblock_t *block);
#    endif
static inline void
codegen_hash_insert(uint32_t phys, uint16_t status, uint32_t nr)
{
    static uint32_t evict_rr = 0;
    const uint32_t  base     = HASH_BASE(phys, status);
    const uint32_t  htag     = HASH_TAG(phys, status);

    if ((codeblock_hash[base].nr == nr) || (codeblock_hash[base + 1].nr == nr))
        return;
    if (codeblock_hash[base].nr == BLOCK_INVALID) {
        codeblock_hash[base].tag = htag;
        codeblock_hash[base].nr  = nr;
    } else if (codeblock_hash[base + 1].nr == BLOCK_INVALID) {
        codeblock_hash[base + 1].tag = htag;
        codeblock_hash[base + 1].nr  = nr;
    } else {
        codeblock_hash_entry_t *slot   = &codeblock_hash[base + (evict_rr++ & 1u)];
        uint32_t                old_nr = slot->nr;
        slot->tag                      = htag;
        slot->nr                       = nr;
#    if defined(CODEGEN_BACKEND_HAS_BLOCK_LINK) && (defined(__amd64__) || defined(_M_X64))
        if ((old_nr != BLOCK_INVALID) && (old_nr != nr))
            codegen_link_gen_bump(old_nr);
#    elif defined(CODEGEN_BACKEND_HAS_BLOCK_LINK)
        if ((old_nr != BLOCK_INVALID) && (old_nr != nr))
            codegen_link_block_changed(&codeblock[old_nr]);
#    endif
    }
}

static inline void
codegen_hash_remove(uint32_t phys, uint16_t status, uint32_t nr)
{
    const uint32_t base = HASH_BASE(phys, status);

    if (codeblock_hash[base].nr == nr) {
        codeblock_hash[base].tag = 0;
        codeblock_hash[base].nr  = BLOCK_INVALID;
    }
    if (codeblock_hash[base + 1].nr == nr) {
        codeblock_hash[base + 1].tag = 0;
        codeblock_hash[base + 1].nr  = BLOCK_INVALID;
    }
}

static inline uint32_t *
codegen_hash_find_slot(uint32_t phys, uint16_t status, uint32_t nr)
{
    const uint32_t base = HASH_BASE(phys, status);

    if (codeblock_hash[base].nr == nr)
        return &codeblock_hash[base].nr;
    if (codeblock_hash[base + 1].nr == nr)
        return &codeblock_hash[base + 1].nr;
    return NULL;
}
#else
static inline void
codegen_hash_insert(uint32_t phys, uint16_t status, uint32_t nr)
{
    (void) status;
    codeblock_hash[HASH(phys)] = nr;
}

static inline void
codegen_hash_remove(uint32_t phys, uint16_t status, uint32_t nr)
{
    const uint32_t h = HASH(phys);

    (void) status;
    if (codeblock_hash[h] == nr)
        codeblock_hash[h] = BLOCK_INVALID;
}

static inline uint32_t *
codegen_hash_find_slot(uint32_t phys, uint16_t status, uint32_t nr)
{
    const uint32_t h = HASH(phys);

    (void) status;
    return (codeblock_hash[h] == nr) ? &codeblock_hash[h] : NULL;
}
#endif

#endif
