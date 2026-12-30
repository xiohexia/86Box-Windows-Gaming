#ifndef _CODEGEN_LINK_H_
#define _CODEGEN_LINK_H_

#ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK

/*Block linking. A block that ends normally branches to a shared routine
  with the exit's own slot in the return register (x0 on arm64, RAX on
  x86-64). If cpu_state.pc and the CS base match the slot, the routine repeats, inline,
  every check exec386_dynarec() and exec386_dynarec_dyn() would make between
  this block and the next one, and if they all pass it does their stores and
  jumps to the next block's link entry, skipping its register saves.
  Anything else returns to C as before, still returning the slots
  (codegen_exit_rout returns NULL).

  An exit tries a direct routine first (codegen_link_kind_t), which makes
  most of those checks with one compare: the slot holds the state it was
  filled for and the epoch at which every check of its target last passed,
  cpu_state.link_short and link_epoch the ones now. No timer due and the
  slice not used up are one compare too, with cpu_state.link_floor.

  A slot never needs cutting to stay correct: it is checked on every use,
  and link_gen changes whenever the target block is freed, recompiled or has
  any field below changed.*/

/*cpu_state.link_epoch moves after every change that can make a check of the
  target fail: the block itself, its codeblock_hash[] entry, _mem_exec[],
  readlookup2[], rammask, or a dirty bit that gets set. The eviction sweep,
  which clears used, moves it by the block it ends up deleting. A target that
  passed at one epoch passes for as long as it stays.

  It is moved by the CPU thread only and never 0. Other threads set
  cpu_events.link_stop, which stops every link until codegen_link_patch()
  turns it into a move.*/

/*Four per block, covering its end and three mid-block exits; a fifth
  exit shares the first. Keeping 4 keeps codegen_link_slots[] and
  codegen_direct_sites[] compact inside L3 cache.*/
#define CODEGEN_LINK_SLOTS 4

#if defined(__amd64__) || defined(_M_X64)
#    define LINK_SLOT_FLAG_TWO_PAGE  1u
#    define LINK_SLOT_FLAG_CHK_DIRTY 2u
#    define LINK_SLOT_FLAG_ALIAS     4u
#    define LINK_SLOT_FLAG_NPXC_DEP  8u
#    define LINK_SLOT_TOP_NO_IMMED   0x08u
#    define LINK_SLOT_TOP_CHECKED    0x80u
#    define LINK_SLOT_DIRECT_MASK    0x03u
#    define LINK_SLOT_DIRECT_TRIED   0x80u

/* Compact 4-byte L2-resident hot block metadata (256 KB for 64K blocks vs
   512 KB previously / 12.6 MB for codeblock[]):
     bits  0..22: 23-bit block link generation (1..0x007fffff, wraps with reset)
     bit      23: unused marker (0 = used==1, 1 = needs marking used)
     bits 24..31: SMC thrash countdown runs_left (0 when warm)
   When used==1 && runs_left==0, the high 9 bits are 0, so a single 32-bit
   CMP against slot->gen checks gen, used, and runs_left simultaneously! */
#    define CODEGEN_HOT_GEN_MASK   0x007fffffu
#    define CODEGEN_HOT_UNUSED_BIT 0x00800000u
#    define CODEGEN_HOT_RUNS_SHIFT 24u

extern uint32_t codegen_block_hot[BLOCK_SIZE];
extern void     codegen_link_gen_bump(uint32_t nr);

static inline uint16_t
codegen_npxc_class(uint16_t npxc)
{
    /* Collapse x87 PC/RC to the 4 equivalence classes the dynarec compiles for:
       bit 8  (0x0100) = (npxc & 0x0300) != 0  (!CPU_STATUS_FPU_PC24: 53/64-bit)
       bit 10 (0x0400) = (npxc & 0x0c00) != 0  (CPU_STATUS_FPU_RC_NZ: non-nearest)
       Treats 53-bit (0x0200, e.g. atioglxx/MSVC) and 64-bit (0x0300, x87
       default/Win98) identically so switching between them never thrashes RAS,
       IBTC, or link_rout. */
    return (uint16_t) ((npxc | (npxc >> 1)) & 0x0500u);
}

/* 64-byte single-cache-line slot on x86-64:
   - block_nr (16-bit) indexes 256 KB L2-resident codegen_block_hot[]
   - dirty_bit indexes 8 KB L1-resident mem_page_dirty_bitmap[] (0 -> slow *dirty_mask)
   - dirty_mask and page_mask stay inline for dirty_slow fallback
   - vpage = (exit_cs + exit_pc) >> 12 is computed in registers for readlookup2
   - set index lives inline (eliminates 512 KB codegen_link_site_set[] miss)
   - power-of-2 size (64 B) keeps set indexing shift-only */
typedef struct codegen_link_slot_t {
    uint32_t   exit_pc;      /*  0.. 3: cpu_state.pc at the exit */
    uint32_t   exit_cs;      /*  4.. 7: CS base at the exit */
    uint8_t   *entry;        /*  8..15: Link entry of the target; NULL = empty slot */
    uint32_t   block_nr;     /* 16..19: target block index into codegen_block_hot[] */
    uint32_t   gen;          /* 20..23: expected 23-bit gen (high 9 bits = 0) */
    uint16_t   status;       /* 24..25: cpu_cur_status after the FPU refresh */
    uint16_t   npxc;         /* 26..27: cpu_state.npxc & 0x0f00 */
    uint32_t   mem_exec_gen; /* 28..31: expected mem_exec_gen */
    uintptr_t  xlat_val;     /* 32..39: readlookup2[vpage] (or rammask when !paging) */
    uint64_t  *dirty_mask;   /* 40..47: target block->dirty_mask (slow fallback) */
    uint64_t   page_mask;    /* 48..55: target block->page_mask */
    uint16_t   set;          /* 56..57: set index in codegen_link_sets (0 = none) */
    uint16_t   dirty_bit;    /* 58..59: 1-based bit in mem_page_dirty_bitmap[] (0 = sentinel) */
    uint8_t    cr0_top2;     /* 60:     (cr0 >> 30) & 3 (PG|CD) */
    uint8_t    flags;        /* 61:     LINK_SLOT_FLAG_TWO_PAGE | LINK_SLOT_FLAG_CHK_DIRTY */
    uint8_t    top_spec;     /* 62:     bits 0..2 = top, bits 4..6 = top_mask (0|7), bit 7 = checked */
    uint8_t    direct_need;  /* 63:     0 = done/ineligible, 1 = way-0 open, 2 = current target handled (way open for other target), 3 = new target pending */
} codegen_link_slot_t;
#else
typedef struct codegen_link_slot_t {
    uint32_t     exit_pc;     /*cpu_state.pc at the exit*/
    uint32_t     exit_cs;     /*CS base at the exit*/
    uint32_t     state;       /*CODEGEN_LINK_STATE(), never 0 in a filled slot*/
    uint32_t     epoch;       /*cpu_state.link_epoch when the target last passed
                                every check, 0 = not yet*/
    uint8_t     *entry;       /*Link entry of the target; NULL = empty slot*/
    codeblock_t *block;       /*Target block*/
    uint32_t     gen;         /*block->link_gen when the slot was filled*/
    uint32_t     phys_page;   /*get_phys(virt) & ~0xfff*/
    uint32_t     rammask;     /*rammask, compared when paging is off*/
    uint32_t     fixed;       /*1 if the exit always leaves with exit_pc and
                                exit_cs, which it is given as it is compiled*/
    uintptr_t   *xlat;        /*&readlookup2[virt >> 12], compared when paging is on*/
    uintptr_t    xlat_val;    /*readlookup2[virt >> 12], never (int)-1*/
    uint8_t    **mem_exec;    /*&_mem_exec[phys >> MEM_GRANULARITY_BITS]*/
    uint32_t    *hash;        /*&codeblock_hash[BLOCK_HASH(phys, status)]*/
#    if defined(__aarch64__) || defined(_M_ARM64)
    /*Fits 16 bits there (BLOCK_SIZE 0x10000); the arm64 routine loads it with
      the three fields after it as one word*/
    uint16_t     block_nr;    /*get_block_nr(block)*/
#    else
    uint32_t     block_nr;    /*get_block_nr(block)*/
#    endif
    uint8_t      top_mask;    /*7 if the block has a static TOP, otherwise 0*/
    uint8_t      top;         /*block->TOP if top_mask is 7, otherwise 0*/
    uint8_t      two_page;    /*1 if block->page_mask2 is set*/
#    if defined(CODEGEN_BACKEND_HAS_LINK_SETS) && (defined(__aarch64__) || defined(_M_ARM64))
    /*In the padding of the word block_nr starts, which the routine's hit
      path tests only below bit 33. Every slot record of a set holds the
      set's number, so a record keeps it right wherever it is copied. There
      is no room for it on x86-64, whose routine reads
      codegen_link_site_set.*/
    uint16_t     set;         /*the exit's set in codegen_link_sets, 0 = none*/
#    endif
    uint64_t     page_mask;   /*block->page_mask*/
    uint64_t    *dirty_mask;  /*block->dirty_mask*/
} codegen_link_slot_t;
#endif

/*What cpu_state.link_short and a slot's state hold: cpu_cur_status, with
  FPU_PC24 set and FPU_RC_NZ clear as npxc says what they are, the rounding
  and precision fields of npxc above it, and PG and CD of CR0*/
#define CODEGEN_LINK_STATE(status, npxc, cr0)                                    \
    ((((status) | CPU_STATUS_FPU_PC24) & ~CPU_STATUS_FPU_RC_NZ & 0xffff)       \
     | ((uint32_t) ((npxc) & 0x0f00) << 16) | ((cr0) & 0xc0000000))

/*The direct routines. All but ANY are for an exit whose slot is fixed: with
  nothing changed by C since, it leaves where the slot says, without a look.*/
typedef enum codegen_link_kind_t {
    CODEGEN_LINK_SAME_PAGE = 0, /*to the page its own block starts on, whose
                                  translation get_phys() still holds*/
    CODEGEN_LINK_OTHER_PAGE,
    CODEGEN_LINK_ANY,
    CODEGEN_LINK_KINDS
} codegen_link_kind_t;

/*Indexed by the number of the block whose exit uses them.*/
extern codegen_link_slot_t codegen_link_slots[BLOCK_SIZE][CODEGEN_LINK_SLOTS];

#    if defined(__amd64__) || defined(_M_X64)
/* L2-hot 2-way set-associative (2048 sets x 2 ways = 256 KB) fast dispatch
   cache for unlinked returns (from == NULL: post-IRQ, IRET, RETF, MOV CR3,
   I/O, exit_rout), bypassing get_phys(), codeblock_hash[], and 23 MB codeblock[]. */
#        define CODEGEN_EXEC_CACHE_SETS 2048
#        define CODEGEN_EXEC_CACHE_MASK (CODEGEN_EXEC_CACHE_SETS - 1)
#        define CODEGEN_EXEC_CACHE_WAYS 2
extern codegen_link_slot_t codegen_exec_cache[CODEGEN_EXEC_CACHE_SETS][CODEGEN_EXEC_CACHE_WAYS];
extern void                codegen_exec_cache_fill(codeblock_t *block, uint32_t phys);

static inline uint32_t
codegen_exec_cache_idx(uint32_t virt)
{
    return (virt ^ (virt >> 11)) & CODEGEN_EXEC_CACHE_MASK;
}
#    endif

#ifdef CODEGEN_BACKEND_HAS_LINK_SETS
/*A slot whose target changed more than once gets a set holding the three
  records it held most recently before its current one. After a key
  mismatch the routine looks for the target there and, if it is found,
  swaps that record with the slot's and goes on with the same checks; the
  slot always holds the target its exit last went to, so a set changes
  nothing for an exit that matches the slot. Records are only ever made by
  codegen_link_patch() and copied whole, and none of their fields depends on
  where they sit.*/
#    define CODEGEN_LINK_SETS 16384
#    if defined(__amd64__) || defined(_M_X64)
#        define CODEGEN_LINK_SET_WAYS 7
typedef struct codegen_link_set_t {
    uint8_t             order; /*round-robin replacement index (0..6)*/
    uint8_t             pad[7];
    uint64_t            key[CODEGEN_LINK_SET_WAYS]; /*packed in cache line 0: exit_pc | (exit_cs << 32)*/
    codegen_link_slot_t e[CODEGEN_LINK_SET_WAYS];   /*7 * 64 = 448 bytes -> total 512 bytes exact*/
} codegen_link_set_t;
#    else
#        define CODEGEN_LINK_SET_WAYS 3
typedef struct codegen_link_set_t {
    uint8_t             order;   /*codegen_link_set_mtf state*/
    uint8_t             pad[7];
    codegen_link_slot_t e[3];
} codegen_link_set_t;
#    endif

/*Number 0 is never used*/
extern codegen_link_set_t codegen_link_sets[CODEGEN_LINK_SETS];
/*[order][n]: order after e[n] was used*/
extern const uint8_t codegen_link_set_mtf[6][4];

/*Per slot, indexed as codegen_link_slots[0][]: 0 = its target has not
  changed since it was emptied, CODEGEN_LINK_SET_ONE = once, otherwise the
  number of its set. A target that changes once, and then stays, gets no
  set.*/
#    define CODEGEN_LINK_SET_ONE 0xffff
extern uint16_t codegen_link_site_set[BLOCK_SIZE * CODEGEN_LINK_SLOTS];

/*Records shared by every exit whose target changes, by the target's address.
  After a miss in the set the routine takes the record here if its key
  matches, with the same checks, and leaves slot and set as they are. Meant
  for returns and calls through a register with more targets than a set
  holds.*/
#    define CODEGEN_LINK_TARGETS       4096
#    define CODEGEN_LINK_TARGET(virt) (((virt) ^ ((virt) >> 12)) & (CODEGEN_LINK_TARGETS - 1))
extern codegen_link_slot_t codegen_link_targets[CODEGEN_LINK_TARGETS];
#endif

/*Byte offset of the link entry from &block->data[BLOCK_START]: the first
  instruction after the prologue's register saves.*/
#if defined(__aarch64__) || defined(_M_ARM64)
/*Ten register pair stores*/
#    define CODEGEN_LINK_ENTRY_OFFSET 40
#elif defined(__amd64__) || defined(_M_X64)
/*Shared codegen_enter_rout in Block 0 holds the callee-saved prologue;
  each block starts directly at its link entry (0 bytes of prologue).*/
#    define CODEGEN_LINK_ENTRY_OFFSET 0
#else
#    define CODEGEN_LINK_ENTRY_OFFSET 24
#endif

/*Fill a slot of the pair the previous block returned, for the block about
  to run at cs:pc from physical address phys. Does nothing if the block or
  the state does not qualify.*/
extern void codegen_link_patch(codegen_link_slot_t *from, codeblock_t *block, uint32_t phys);
/*The slot of a block's exit number site, as the exit is compiled, and the
  routine it tries first*/
extern codegen_link_slot_t *codegen_link_exit_slot(codeblock_t *block, int site, codegen_link_kind_t *kind);
/*Set by codegen_ir_compile(): how many exits the block has, and for the one
  about to be compiled whether cpu_state.pc is always codegen_link_pc there*/
extern int      codegen_link_exits;
extern int      codegen_link_pc_known;
extern uint32_t codegen_link_pc;
/*Give a block a new link_gen, so no slot links to it any more.*/
extern void codegen_link_block_changed(codeblock_t *block);
/*Empty every slot.*/
extern void codegen_link_reset(void);

#    ifdef CODEGEN_BACKEND_HAS_DIRECT_CHAIN
extern void codegen_direct_patch(codegen_link_slot_t *from, codeblock_t *block, uint32_t dst_nr);
#    endif

#endif

#if defined(CODEGEN_BACKEND_HAS_BLOCK_LINK) && (defined(__amd64__) || defined(_M_X64))
static inline uint8_t
codegen_block_get_used(const codeblock_t *b)
{
    return (codegen_block_hot[(uint32_t) (b - codeblock)] & CODEGEN_HOT_UNUSED_BIT) ? 0u : 1u;
}
static inline void
codegen_block_set_used(const codeblock_t *b, uint8_t v)
{
    uint32_t *h = &codegen_block_hot[(uint32_t) (b - codeblock)];

    if (v)
        *h &= ~CODEGEN_HOT_UNUSED_BIT;
    else
        *h |= CODEGEN_HOT_UNUSED_BIT;
}
static inline uint8_t
codegen_block_get_runs_left(const codeblock_t *b)
{
    return (uint8_t) (codegen_block_hot[(uint32_t) (b - codeblock)] >> CODEGEN_HOT_RUNS_SHIFT);
}
static inline void
codegen_block_set_runs_left(const codeblock_t *b, uint8_t v)
{
    uint32_t *h = &codegen_block_hot[(uint32_t) (b - codeblock)];

    *h = (*h & ~(0xffu << CODEGEN_HOT_RUNS_SHIFT)) | ((uint32_t) v << CODEGEN_HOT_RUNS_SHIFT);
}
#else
static inline uint8_t
codegen_block_get_used(const codeblock_t *b)
{
    return b->used;
}
static inline void
codegen_block_set_used(codeblock_t *b, uint8_t v)
{
    b->used = v;
}
static inline uint8_t
codegen_block_get_runs_left(const codeblock_t *b)
{
    return b->runs_left;
}
static inline void
codegen_block_set_runs_left(codeblock_t *b, uint8_t v)
{
    b->runs_left = v;
}
#endif

#endif
