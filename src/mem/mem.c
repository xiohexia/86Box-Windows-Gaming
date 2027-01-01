/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Memory handling and MMU.
 *
 * Authors: Sarah Walker, <https://pcem-emulator.co.uk/>
 *          Miran Grca, <mgrca8@gmail.com>
 *          Fred N. van Kempen, <decwiz@yahoo.com>
 *
 *          Copyright 2008-2020 Sarah Walker.
 *          Copyright 2016-2020 Miran Grca.
 *          Copyright 2017-2020 Fred N. van Kempen.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <wchar.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/version.h>
#include "cpu.h"
#include "x86_ops.h"
#include "x86.h"
#include "x86seg_common.h"
#include <86box/machine.h>
#include <86box/m_xt_xi8088.h>
#include <86box/config.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/mem_fastmem.h>
#include <86box/agpgart.h>
#include <86box/plat.h>
#include <86box/rom.h>
#include <86box/gdbstub.h>
#include <86box/thread.h>
#include <86box/cpu_profile.h>
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
#if defined(__GNUC__) || defined(__clang__)
#    include <immintrin.h>
#    define MEM_CR3_HAVE_AVX2_DISPATCH 1
#else
#    include <emmintrin.h>
#endif
#endif
#ifdef USE_DYNAREC
#    include "codegen_public.h"
#else
#    define PAGE_MASK_SHIFT 6
#    define PAGE_MASK_MASK 63
#endif
#if (!defined(USE_DYNAREC))
#    define BLOCK_PC_INVALID 0xffffffff
#    define BLOCK_INVALID    0
#endif

mem_mapping_t ram_low_mapping;       /* 0..640K mapping */
mem_mapping_t ram_mid_mapping;       /* 640..1024K mapping */
mem_mapping_t ram_mid_mapping2;      /* 640..1024K mapping, second part, for SiS 471 in relocate mode  */
mem_mapping_t ram_remapped_mapping;  /* 640..1024K mapping */
mem_mapping_t ram_remapped_mapping2; /* 640..1024K second mapping, for SiS 471 mode */
mem_mapping_t ram_high_mapping;      /* 1024K+ mapping */
mem_mapping_t ram_split_mapping;
mem_mapping_t bios_mapping;
mem_mapping_t bios_high_mapping;

page_t  *pages;       /* RAM page table */
uint32_t pages_sz;    /* #pages in table */

uint8_t *ram;  /* the virtual RAM */
uint8_t  page_ff[4096];
uint32_t rammask;

/* IN530 INIT reset path. */
static int mem_a20_reset_vector_bypass = 0;

void
mem_a20_reset_vector_bypass_once(void)
{
    mem_a20_reset_vector_bypass = 1;
}
uint32_t addr_space_size;

uint8_t *rom; /* the virtual ROM */
uint32_t biosmask;
uint32_t biosaddr;

uint32_t pccache;
uint8_t *pccache2;
int      cpu_fetch_device;

int        readlnext[2];
int        readlookup[MEM_READLOOKUP_SIZE];
uintptr_t  old_rl2;
int        writelnext;
int        writelookup[MEM_LOOKUP_SIZE];
/* Slots filled since the last flush; the rings restart at 0 after a flush. */
static int readl_used[2];
static int writel_used;

/* The lookup tables. */
page_t *page_lookup[1048576] = { 0 };
uintptr_t readlookup2[2097152] = { 0 };
/* What a read entry may be used for besides reads, one byte per page.
   READLOOKUP_FETCH: a code fetch may take the entry without a walk, its RAM
   page being the bus page the processor's own walk translated the page to;
   not one that get_phys_noabrt() made (the emulator checking a block's
   pages) or one a remapping read handler made.
   READLOOKUP_MOVED: the entry's RAM page is not its bus page (a remapping
   read handler's, or get_phys()'s for remapped RAM), so get_phys() and
   get_phys_noabrt() walk rather than take its RAM address for the bus
   address. Never set together with READLOOKUP_FETCH. */
uint8_t readlookup_flags[1048576];
uintptr_t writelookup2[1048576] = { 0 };
#ifdef LOOKUP_HI_FIRST
uintptr_t readlookup2_hi[1048576];
uintptr_t writelookup2_hi[1048576];

/* Set once a compiled access uses them (mem_lookup_hi_start()). They are not
   kept before that, which DOS programs need not pay for. */
static int lookup_hi_used;
#endif

/* Every change of a lookup2 entry goes through these four, which make it in
   the _hi tables too. A read index from 1048576 up is the compare set. */
static __inline void
readlookup2_set(uint32_t index, uintptr_t ptr)
{
    readlookup2[index] = ptr;
#ifdef LOOKUP_HI_FIRST
    if (lookup_hi_used && ((index - LOOKUP_HI_FIRST) < (1048576 - LOOKUP_HI_FIRST)))
        readlookup2_hi[index] = ptr;
#endif
#ifdef USE_FASTMEM
    if (UNLIKELY(index == mem_fastmem_pending_vpage))
        mem_fastmem_on_slow_install(index, ptr);
#endif
}

static __inline void
readlookup2_clear(uint32_t index)
{
    readlookup2[index] = LOOKUP_INV;
#ifdef LOOKUP_HI_FIRST
    if (lookup_hi_used && (index < 1048576))
        readlookup2_hi[index] = LOOKUP_INV;
#endif
}

static __inline void
writelookup2_set(uint32_t page, uintptr_t ptr)
{
    writelookup2[page] = ptr;
#ifdef LOOKUP_HI_FIRST
    if (lookup_hi_used && (page >= LOOKUP_HI_FIRST))
        writelookup2_hi[page] = ptr;
#endif
#ifdef USE_FASTMEM
    if (UNLIKELY(page == mem_fastmem_pending_write_vpage))
        mem_fastmem_on_write_install(page, ptr);
#endif
}

static __inline void
writelookup2_clear(uint32_t page)
{
    writelookup2[page] = LOOKUP_INV;
#ifdef LOOKUP_HI_FIRST
    if (lookup_hi_used)
        writelookup2_hi[page] = LOOKUP_INV;
#endif
}

uint32_t mem_logical_addr;

int shadowbios = 0;
int shadowbios_write;
int readlnum  = 0;
int writelnum = 0;
int cachesize = MEM_LOOKUP_SIZE;

uint32_t get_phys_virt;
uint32_t get_phys_phys;

int mem_a20_key     = 0;
int mem_a20_alt     = 0;
int mem_a20_chipset = 0;
int mem_a20_state   = 0;
/* A chipset that can only force A20 low, whatever the requests say (the
   NEAT's RB12 bit 1): while set, A20 stays masked. */
int mem_a20_inhibit = 0;

int mmuflush        = 0;
int is_compare      = 0;

uint64_t *byte_dirty_mask;
uint64_t *byte_code_present_mask;

/* Bit 0 is permanently 1 so slots with dirty_bit == 0 fall through to the
   exact *dirty_mask & page_mask check without an extra branch. */
uint64_t mem_page_dirty_bitmap[MEM_PAGE_DIRTY_MAX_BITS >> 6] __attribute__((aligned(64))) = { 1ULL };

/* L1-resident 1-bit-per-4KB-page bitmap (16 KB for 512 MB RAM): bit pfn is 0
   iff pfn >= 256 (above 1 MB), has no compiled code (block == 0 && block_2 == 0),
   owns its byte masks, points to &ram[pfn << 12], and uses standard RAM page
   write handlers. Lets addwritelookup_remapped() and RAM miss writes bypass
   the 150 MB pages[] and 64 MB byte_*_mask[] arrays for pure data pages. */
static uint64_t *mem_page_tracked_bm = NULL;
static uint32_t  mem_page_tracked_sz = 0;

/* Per-physical-page write-watch / dirty bitmaps for shadowed guest Page Tables.
   While mem_pt_watch_bm[pfn] is set, pfn is marked in mem_page_tracked_bm and
   its page write handlers are swapped to mem_write_pt_ram*_page (with
   store_fast_mask/store_full_mask cleared) so both direct writelookup2 and the
   JIT's inline build_store_tracked() fast path trap through C -> mem_pt_on_write,
   marking mem_pt_dirty_bm[pfn] while keeping the watch armed so
   mem_flush_write_page() is only called once per PT page lifetime.  Clean
   watched PTs skip the 4 KB AVX2 diff in flushmmucache_cr3_revalidate(). */
static uint64_t *mem_pt_watch_bm    = NULL;
static uint64_t *mem_pt_dirty_bm    = NULL;
static uint32_t  mem_pt_watched_cnt = 0;

static void mem_write_pt_ramb_page(uint32_t addr, uint8_t val, page_t *page);
static void mem_write_pt_ramw_page(uint32_t addr, uint16_t val, page_t *page);
static void mem_write_pt_raml_page(uint32_t addr, uint32_t val, page_t *page);

/* AGP GART table write-watch + direct-TLB acceleration for untracked AGP RAM
   pages. While mem_agp_gart_watch_ok is 1, all RAM pages holding the guest's
   GART table [pfn_lo..pfn_hi] are write-watched via mem_write_gart_ram*_page
   (and marked in mem_page_tracked_bm so DMA/phys writes also trap), allowing
   untracked AGP aperture pages to live directly in writelookup2/readlookup2
   for 1-cycle native JIT stores/loads. Any GART write or invalidation flushes
   only the installed AGP virtual pages in O(mem_agp_tlb_cnt). CPU thread only. */
#define MEM_AGP_TLB_MAX       8192u
#define MEM_AGP_TLB_HASH_SIZE 4096u
#define MEM_AGP_TLB_HASH_MASK (MEM_AGP_TLB_HASH_SIZE - 1u)
static uint32_t mem_agp_gart_pfn_lo = 0u;
static uint32_t mem_agp_gart_pfn_hi = 0u;
static uint32_t mem_agp_gart_base   = 0u;
static uint32_t mem_agp_gart_len    = 0u;
static uint32_t mem_agp_ap_base     = 0u;
static uint32_t mem_agp_ap_mask     = 0u;
static uint64_t mem_agp_gart_pg_watched[4];
static int      mem_agp_gart_watch_ok = 0;
static uint32_t mem_agp_tlb_vpg[MEM_AGP_TLB_MAX];
static uint32_t mem_agp_tlb_ra[MEM_AGP_TLB_MAX];
static uint32_t mem_agp_tlb_ap_pfn[MEM_AGP_TLB_MAX];
static uint16_t mem_agp_tlb_pfn_cnt[MEM_AGP_TLB_HASH_SIZE];
static uint32_t mem_agp_tlb_cnt = 0u;

static void mem_write_gart_ramb_page(uint32_t addr, uint8_t val, page_t *page);
static void mem_write_gart_ramw_page(uint32_t addr, uint16_t val, page_t *page);
static void mem_write_gart_raml_page(uint32_t addr, uint32_t val, page_t *page);
static void mem_agp_tlb_flush(void);
static void mem_agp_tlb_flush_sw(void);
static void mem_agp_tlb_flush_ap_pfn(uint32_t ap_pfn);
static void mem_agp_tlb_clear_tracking(void);
static void mem_agp_gart_note_write(uint32_t phys_addr, uint32_t len);

static inline int
mem_gart_is_watched(uint32_t pfn)
{
    if (UNLIKELY(mem_agp_gart_watch_ok && (pfn >= mem_agp_gart_pfn_lo) && (pfn <= mem_agp_gart_pfn_hi))) {
        const uint32_t rel = pfn - mem_agp_gart_pfn_lo;
        return (int) ((mem_agp_gart_pg_watched[rel >> 6] >> (rel & 63u)) & 1ULL);
    }
    return 0;
}

static inline void
mem_gart_on_write_range(uint32_t phys_addr, uint32_t len)
{
    if (UNLIKELY(mem_gart_is_watched(phys_addr >> 12)))
        mem_agp_gart_note_write(phys_addr, len);
}

static inline int
mem_pt_is_watched(uint32_t pfn)
{
    if (UNLIKELY((mem_pt_watch_bm == NULL) || (pfn >= mem_page_tracked_sz)))
        return 0;
    return ((mem_pt_watch_bm[pfn >> 6] & (1ull << (pfn & 63u))) != 0)
        && (pages[pfn].write_l == mem_write_pt_raml_page);
}

static inline int
mem_pt_is_dirty(uint32_t pfn)
{
    if (UNLIKELY((mem_pt_dirty_bm == NULL) || (pfn >= mem_page_tracked_sz)))
        return 1;
    return (mem_pt_dirty_bm[pfn >> 6] & (1ull << (pfn & 63u))) != 0;
}

static inline void
mem_pt_mark_dirty_only(uint32_t pfn)
{
    if (UNLIKELY((mem_pt_watch_bm != NULL) && (pfn < mem_page_tracked_sz)
                 && ((mem_pt_watch_bm[pfn >> 6] & (1ull << (pfn & 63u))) != 0)))
        mem_pt_dirty_bm[pfn >> 6] |= (1ull << (pfn & 63u));
}

static inline int
mem_page_is_tracked(uint32_t pfn)
{
    if (UNLIKELY((mem_page_tracked_bm == NULL) || (pfn >= mem_page_tracked_sz)))
        return 1;
    return (mem_page_tracked_bm[pfn >> 6] & (1ull << (pfn & 63u))) != 0;
}

void
mem_page_track_set(uint32_t pfn)
{
    if ((mem_page_tracked_bm != NULL) && (pfn < mem_page_tracked_sz))
        mem_page_tracked_bm[pfn >> 6] |= (1ull << (pfn & 63u));
    mem_fastmem_protect_pfn_ro(pfn);
}

void
mem_page_track_update(uint32_t pfn)
{
    if ((mem_page_tracked_bm == NULL) || (pfn >= mem_page_tracked_sz))
        return;

    const int tracked = (pfn < 256u) || pages[pfn].block || pages[pfn].block_2
        || mem_pt_is_watched(pfn)
        || mem_gart_is_watched(pfn)
        || !pages[pfn].byte_masks_own
        || (pages[pfn].mem != &ram[(uintptr_t) pfn << 12])
        || (pages[pfn].write_b != mem_write_ramb_page)
        || (pages[pfn].write_w != mem_write_ramw_page)
        || (pages[pfn].write_l != mem_write_raml_page);

    if (tracked) {
        mem_page_tracked_bm[pfn >> 6] |= (1ull << (pfn & 63u));
        mem_fastmem_protect_pfn_ro(pfn);
    } else
        mem_page_tracked_bm[pfn >> 6] &= ~(1ull << (pfn & 63u));
}

static inline void
mem_pt_on_write(uint32_t pfn)
{
    if (UNLIKELY((mem_pt_watch_bm != NULL) && (pfn < mem_page_tracked_sz)
                 && ((mem_pt_watch_bm[pfn >> 6] & (1ull << (pfn & 63u))) != 0))) {
        mem_pt_dirty_bm[pfn >> 6] |= (1ull << (pfn & 63u));
        mem_fastmem_pt_note_write(pfn);
    }
}

static int
mem_pt_watch_arm_one(uint32_t pt_pfn)
{
    if (UNLIKELY((mem_pt_watch_bm == NULL) || (pt_pfn < 256u) || (pt_pfn >= mem_page_tracked_sz)))
        return 0;

    const uint64_t bit = 1ull << (pt_pfn & 63u);
    if ((mem_pt_watch_bm[pt_pfn >> 6] & bit) && (pages[pt_pfn].write_l == mem_write_pt_raml_page)) {
        mem_pt_dirty_bm[pt_pfn >> 6] &= ~bit;
        return 0;
    }

    if (UNLIKELY((pages[pt_pfn].mem != &ram[(uintptr_t) pt_pfn << 12])
                 || (pages[pt_pfn].write_b != mem_write_ramb_page)
                 || (pages[pt_pfn].write_w != mem_write_ramw_page)
                 || (pages[pt_pfn].write_l != mem_write_raml_page)))
        return 0;

    mem_pt_dirty_bm[pt_pfn >> 6] &= ~bit;
    if (!(mem_pt_watch_bm[pt_pfn >> 6] & bit)) {
        mem_pt_watch_bm[pt_pfn >> 6] |= bit;
        mem_pt_watched_cnt++;
    }
    pages[pt_pfn].store_fast_mask = 0;
    pages[pt_pfn].store_full_mask = 0;
    pages[pt_pfn].write_b         = mem_write_pt_ramb_page;
    pages[pt_pfn].write_w         = mem_write_pt_ramw_page;
    pages[pt_pfn].write_l         = mem_write_pt_raml_page;
    mem_page_track_set(pt_pfn);
    return 1;
}

static void mem_flush_write_pt_watched(void);

static void
mem_pt_watch_arm_batch(const uint32_t *pfns, uint32_t cnt)
{
    uint32_t newly_armed  = 0u;
    uint32_t last_new_pfn = 0u;

    for (uint32_t i = 0; i < cnt; i++) {
        if (UNLIKELY(mem_pt_watch_arm_one(pfns[i]))) {
            newly_armed++;
            last_new_pfn = pfns[i];
        }
    }
    if (UNLIKELY(newly_armed == 1u))
        mem_flush_write_page(last_new_pfn << 12, 0);
    else if (UNLIKELY(newly_armed > 1u))
        mem_flush_write_pt_watched();
}

static void
mem_pt_watch_mark_all_dirty(void)
{
    if (mem_pt_watched_cnt && mem_pt_dirty_bm != NULL && mem_pt_watch_bm != NULL && mem_page_tracked_sz > 0u)
        memcpy(mem_pt_dirty_bm, mem_pt_watch_bm, (((size_t) mem_page_tracked_sz + 63u) >> 6) * sizeof(uint64_t));
    mem_fastmem_pt_note_all_dirty();
}

uint32_t purgable_page_list_head = 0;
int      purgeable_page_count    = 0;

uint8_t high_page = 0; /* if a high (> 4 gb) page was detected */

mem_mapping_t        *read_mapping[MEM_MAPPINGS_NO];
mem_mapping_t        *write_mapping[MEM_MAPPINGS_NO];

uint8_t              *_mem_exec[MEM_MAPPINGS_NO];
uint32_t              mem_exec_gen = 1;

/* Moves on whenever the map is rebuilt: a pointer mem_phys_ptr gave holds
   while it is unchanged. */
_Atomic uint32_t mem_mapping_gen;

/* Device threads (a video card's FIFO or command processor) rebuild their
   own mappings from their own threads, so two rebuilds can run at once.
   Their slot walks must not interleave. */
static mutex_t *mem_mapping_mutex;

static mem_mapping_t *base_mapping;
static mem_mapping_t *last_mapping;
static mem_mapping_t *read_mapping_bus[MEM_MAPPINGS_NO];
static mem_mapping_t *write_mapping_bus[MEM_MAPPINGS_NO];
static uint8_t       _mem_wp[MEM_MAPPINGS_NO];
static uint8_t       _mem_wp_bus[MEM_MAPPINGS_NO];
static mem_state_t    _mem_state[MEM_MAPPINGS_NO];
static uint32_t       remap_start_addr;
static uint32_t       remap_start_addr2;
static size_t         ram_size = 0;

/* The bytes of guest RAM behind ram[]. */
size_t
mem_ram_size(void)
{
    return ram_size;
}

#ifdef ENABLE_MEM_LOG
int mem_do_log = ENABLE_MEM_LOG;

static void
mem_log(const char *fmt, ...)
{
    va_list ap;

    if (mem_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define mem_log(fmt, ...)
#endif

int
mem_addr_is_ram(uint32_t addr)
{
    return mem_addr_is_ram_fast(addr);
}

/* Linear pages whose writes go through an AGP aperture to RAM, so that a
   word, dword or aligned qword write there can skip the page walk and the GART lookup.
   Aligned word reads may share entries only when both the aperture mapping
   and the target host page agree for reads and writes.
   Each entry keeps every value the walk and the GART lookup read for that
   page, and a write uses it only while all of them still hold, so it does
   exactly what the walk and the aperture handler would do. Kept apart from
   the lookup tables: those writes are not added to them, charge no cycles
   and mark the target page dirty on every write. CPU thread only. */
#define MEM_AP_ENTRIES 1024
#define MEM_AP_VALID   0x00100000

typedef struct mem_ap_entry_t {
    uint64_t          epoch; /* mem_ap_epoch at fill */
    uint32_t          tag;   /* linear page | MEM_AP_VALID */
    uint32_t          gen;   /* mem_mapping_gen at fill */
    uintptr_t         host;  /* target host page - linear page address */
    uint32_t         *pde_ptr;
    uint32_t         *pte_ptr;
    const uint32_t   *gart_ptr;
    _Atomic uint32_t *gart_gen;
    uint32_t          pde;
    uint32_t          pte;
    uint32_t          gart;
    uint32_t          ra; /* target bus page */
    int               read_ok; /* read mapping reaches the same host page */
} mem_ap_entry_t;

static mem_ap_entry_t mem_ap[MEM_AP_ENTRIES];
static uint64_t       mem_ap_epoch  = 1;
static int            mem_ap_used;
static uint32_t       mem_ap_min_pg = 0xffffffffu;
static uint32_t       mem_ap_max_pg = 0u;

/* Direct-mapped TLB for external non-AGP MMIO/VRAM pages (e.g. PCI video
   framebuffers and MMIO registers). External device handlers never use
   readlookup2/writelookup2 (which only hold RAM) and charge no page-walk
   cycles, so caching (virt_page -> phys_page, handler, priv, ring3_ok) avoids
   redundant 2-level page walks and mapping lookups on every access.
   Invalidated in O(1) via atomic epochs on flush_read_lookup /
   flush_write_lookup / resetreadlookup, and checked against mem_mapping_gen
   and CPL on every hit. CPU thread fills/reads; device threads may bump
   epochs/gen. */
#define MEM_MMIO_ENTRIES 1024
#define MEM_MMIO_VALID   0x00100000u

typedef struct mem_mmio_w_entry_t {
    uint64_t             epoch;
    uint32_t             tag;
    uint32_t             gen;
    uint32_t             phys_base;
    uint32_t             ring3_ok;
    void (*write_l)(uint32_t addr, uint32_t val, void *priv);
    void (*write_w)(uint32_t addr, uint16_t val, void *priv);
    void (*write_b)(uint32_t addr, uint8_t val, void *priv);
    void                *priv;
    const mem_mapping_t *map;
} mem_mmio_w_entry_t;

typedef struct mem_mmio_r_entry_t {
    uint64_t             epoch;
    uint32_t             tag;
    uint32_t             gen;
    uint32_t             phys_base;
    uint32_t             ring3_ok;
    uint32_t (*read_l)(uint32_t addr, void *priv);
    uint16_t (*read_w)(uint32_t addr, void *priv);
    uint8_t (*read_b)(uint32_t addr, void *priv);
    void                *priv;
    const mem_mapping_t *map;
} mem_mmio_r_entry_t;

static mem_mmio_w_entry_t mem_mmio_w[MEM_MMIO_ENTRIES];
static mem_mmio_r_entry_t mem_mmio_r[MEM_MMIO_ENTRIES];
static uint64_t           mem_mmio_w_present[MEM_MMIO_ENTRIES / 64];
static uint64_t           mem_mmio_r_present[MEM_MMIO_ENTRIES / 64];
static uint64_t           mem_mmio_w_pidx_mask[16];
static uint64_t           mem_mmio_r_pidx_mask[16];
static uint32_t           mem_mmio_prev_pde[1024];
static uint64_t           mem_mmio_prev_re;
static uint64_t           mem_mmio_prev_we;
static uint64_t           mem_read_pidx_mask[16];
static uint64_t           mem_write_pidx_mask[16];
static int                writelookup_has_tracked;
#define MEM_WRITELOOKUP_TRACKED_MAX 2048u
static uint32_t           writelookup_tracked[MEM_WRITELOOKUP_TRACKED_MAX];
static uint32_t           writelookup_tracked_num;
static _Atomic uint64_t   mem_mmio_w_epoch = 1;
static _Atomic uint64_t   mem_mmio_r_epoch = 1;

static __inline void
mem_writelookup_note_tracked(int slot)
{
    writelookup_has_tracked = 1;
    if (writelookup_tracked_num < MEM_WRITELOOKUP_TRACKED_MAX)
        writelookup_tracked[writelookup_tracked_num++] = (uint32_t) slot;
    else
        writelookup_tracked_num = MEM_WRITELOOKUP_TRACKED_MAX + 1u;
}

/* Compact 1-bit-per-granule bitmaps (128 KB total, 4-16 KB active in L1d)
   identifying plain-RAM read/write granules so TLB miss paths bypass the
   8 MB read_mapping[] / write_mapping[] pointer tables. */
#define MEM_RAM_BITMAP_WORDS (MEM_MAPPINGS_NO / 64u)
static uint64_t mem_ram_read_bitmap[MEM_RAM_BITMAP_WORDS];
static uint64_t mem_ram_write_bitmap[MEM_RAM_BITMAP_WORDS];
uint64_t        mem_is_ram_bitmap[MEM_RAM_BITMAP_WORDS];
uint64_t        mem_exec_ram_bitmap[MEM_RAM_BITMAP_WORDS];

static __inline void
mem_mmio_w_invalidate(void)
{
    memset(mem_mmio_w_present, 0, sizeof(mem_mmio_w_present));
    memset(mem_mmio_w_pidx_mask, 0, sizeof(mem_mmio_w_pidx_mask));
    atomic_fetch_add_explicit(&mem_mmio_w_epoch, 1, memory_order_relaxed);
}

static __inline void
mem_mmio_r_invalidate(void)
{
    memset(mem_mmio_r_present, 0, sizeof(mem_mmio_r_present));
    memset(mem_mmio_r_pidx_mask, 0, sizeof(mem_mmio_r_pidx_mask));
    atomic_fetch_add_explicit(&mem_mmio_r_epoch, 1, memory_order_relaxed);
}

static void mem_mmio_w_fill(uint32_t va, uint32_t pa, const mem_mapping_t *map, uint32_t ring3_ok);
static void mem_mmio_r_fill(uint32_t va, uint32_t pa, const mem_mapping_t *map, uint32_t ring3_ok);

static void
mem_ap_clear(void)
{
    if (mem_ap_used) {
        mem_ap_epoch++;
        mem_ap_used   = 0;
        mem_ap_min_pg = 0xffffffffu;
        mem_ap_max_pg = 0u;
    }
}

static inline void
mem_agp_tlb_remove_at(uint32_t i)
{
    const uint32_t bucket = mem_agp_tlb_ap_pfn[i] & MEM_AGP_TLB_HASH_MASK;
    if (mem_agp_tlb_pfn_cnt[bucket] > 0u)
        mem_agp_tlb_pfn_cnt[bucket]--;
    mem_agp_tlb_cnt--;
    mem_agp_tlb_vpg[i]    = mem_agp_tlb_vpg[mem_agp_tlb_cnt];
    mem_agp_tlb_ra[i]     = mem_agp_tlb_ra[mem_agp_tlb_cnt];
    mem_agp_tlb_ap_pfn[i] = mem_agp_tlb_ap_pfn[mem_agp_tlb_cnt];
}

static void
mem_agp_tlb_clear_tracking(void)
{
    if (mem_agp_tlb_cnt > 0u) {
        for (uint32_t i = 0; i < mem_agp_tlb_cnt; i++)
            mem_agp_tlb_pfn_cnt[mem_agp_tlb_ap_pfn[i] & MEM_AGP_TLB_HASH_MASK] = 0u;
        mem_agp_tlb_cnt = 0u;
    }
}

static void
mem_agp_tlb_flush_sw(void)
{
    if (mem_agp_tlb_cnt == 0u)
        return;
    if (!is_cpu_thread || (ram == NULL)) {
        mem_agp_tlb_clear_tracking();
        return;
    }
    mmut_hit_r  = (uintptr_t) LOOKUP_INV;
    mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
    mmut_hit_w  = (uintptr_t) LOOKUP_INV;
    for (uint32_t i = 0; i < mem_agp_tlb_cnt; i++) {
        const uint32_t  vpg        = mem_agp_tlb_vpg[i];
        const uintptr_t expect_ptr = (uintptr_t) &ram[mem_agp_tlb_ra[i]] - ((uintptr_t) vpg << 12);
        if (writelookup2[vpg] == expect_ptr) {
            writelookup2_clear(vpg);
            page_lookup[vpg] = NULL;
        }
        if (readlookup2[vpg] == expect_ptr) {
            readlookup2_clear(vpg);
            readlookup_flags[vpg] = 0;
        }
        mem_agp_tlb_pfn_cnt[mem_agp_tlb_ap_pfn[i] & MEM_AGP_TLB_HASH_MASK] = 0u;
    }
    mem_agp_tlb_cnt = 0u;
}

static void
mem_agp_tlb_flush(void)
{
    mem_fastmem_unmap_all_agp();
    mem_agp_tlb_flush_sw();
}

static void
mem_agp_tlb_flush_ap_pfn(uint32_t ap_pfn)
{
    mem_fastmem_unmap_agp_pfn(ap_pfn);
    if ((mem_agp_tlb_cnt == 0u) || !is_cpu_thread || (ram == NULL))
        return;
    const uint32_t bucket = ap_pfn & MEM_AGP_TLB_HASH_MASK;
    if (LIKELY(mem_agp_tlb_pfn_cnt[bucket] == 0u))
        return;
    for (uint32_t i = 0; i < mem_agp_tlb_cnt;) {
        if (mem_agp_tlb_ap_pfn[i] == ap_pfn) {
            const uint32_t  vpg        = mem_agp_tlb_vpg[i];
            const uintptr_t expect_ptr = (uintptr_t) &ram[mem_agp_tlb_ra[i]] - ((uintptr_t) vpg << 12);
            if (writelookup2[vpg] == expect_ptr) {
                if (mmut_hit_w_page == vpg)
                    mmut_hit_w = (uintptr_t) LOOKUP_INV;
                writelookup2_clear(vpg);
                page_lookup[vpg] = NULL;
            }
            if (readlookup2[vpg] == expect_ptr) {
                if (mmut_hit_r_page == vpg)
                    mmut_hit_r = (uintptr_t) LOOKUP_INV;
                if (mmut_hit_r2_page == vpg)
                    mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
                readlookup2_clear(vpg);
                readlookup_flags[vpg] = 0;
            }
            mem_agp_tlb_remove_at(i);
            if (mem_agp_tlb_pfn_cnt[bucket] == 0u)
                break;
        } else {
            i++;
        }
    }
}

static void
mem_agp_gart_note_write(uint32_t phys_addr, uint32_t len)
{
    if (UNLIKELY(!mem_agp_gart_watch_ok || (mem_agp_ap_mask == 0u) || ((mem_agp_ap_base & mem_agp_ap_mask) != 0u))) {
        mem_agp_tlb_flush();
        return;
    }
    const uint64_t g_lo = mem_agp_gart_base;
    const uint64_t g_hi = (uint64_t) mem_agp_gart_base + mem_agp_gart_len;
    const uint64_t w_lo = phys_addr;
    const uint64_t w_hi = (uint64_t) phys_addr + len;
    if (UNLIKELY((w_hi <= g_lo) || (w_lo >= g_hi)))
        return;
    const uint32_t lo_off = (w_lo > g_lo) ? (uint32_t) ((w_lo - g_lo) & ~3ULL) : 0u;
    const uint32_t hi_off = (w_hi < g_hi) ? (uint32_t) (((w_hi - 1ULL) - g_lo) & ~3ULL) : ((mem_agp_gart_len - 1u) & ~3u);
    for (uint32_t off = lo_off; off <= hi_off; off += 4u) {
        const uint32_t ap_pfn = (mem_agp_ap_base >> 12) + (off >> 2);
        mem_agp_tlb_flush_ap_pfn(ap_pfn);
    }
}

/* Lazily arm write-watching on the single 4 KB GART page covering aperture
   physical address ap_pa. Unused pages in the declared GART range (which OSes
   like Win98 may leave unallocated or reuse as hot RAM/vertex buffers) stay
   untracked and full-speed writable in both writelookup2 and Fastmem. */
static int
mem_agp_gart_watch_ap_pa(uint32_t ap_pa)
{
    if (!mem_agp_gart_watch_ok || !is_cpu_thread || (pages == NULL) || (mem_page_tracked_bm == NULL))
        return 0;
    if (UNLIKELY((mem_agp_ap_mask == 0u) || ((mem_agp_ap_base & mem_agp_ap_mask) != 0u)))
        return 0;
    const uint32_t off = ((ap_pa & mem_agp_ap_mask) >> 10) & 0xfffffffcu;
    if (UNLIKELY((off + 4u) > mem_agp_gart_len))
        return 0;
    const uint32_t gart_pfn = (mem_agp_gart_base + off) >> 12;
    if (UNLIKELY((gart_pfn < mem_agp_gart_pfn_lo) || (gart_pfn > mem_agp_gart_pfn_hi)))
        return 0;
    const uint32_t rel = gart_pfn - mem_agp_gart_pfn_lo;
    if (LIKELY((mem_agp_gart_pg_watched[rel >> 6] >> (rel & 63u)) & 1ULL))
        return 1;
    if ((pages[gart_pfn].mem != &ram[(uintptr_t) gart_pfn << 12])
        || (pages[gart_pfn].write_b != mem_write_ramb_page)
        || (pages[gart_pfn].write_w != mem_write_ramw_page)
        || (pages[gart_pfn].write_l != mem_write_raml_page))
        return 0;
    pages[gart_pfn].store_fast_mask = 0;
    pages[gart_pfn].store_full_mask = 0;
    pages[gart_pfn].write_b         = mem_write_gart_ramb_page;
    pages[gart_pfn].write_w         = mem_write_gart_ramw_page;
    pages[gart_pfn].write_l         = mem_write_gart_raml_page;
    mem_agp_gart_pg_watched[rel >> 6] |= (1ULL << (rel & 63u));
    mem_page_track_set(gart_pfn);
    mem_flush_write_page(gart_pfn << 12, 0);
    return 1;
}

void
mem_agp_gart_unwatch(void)
{
    if (!is_cpu_thread)
        return;
    mem_agp_tlb_flush();
    if (!mem_agp_gart_watch_ok)
        return;
    const uint32_t lo = mem_agp_gart_pfn_lo;
    uint64_t       bm[4];
    memcpy(bm, mem_agp_gart_pg_watched, sizeof(bm));
    memset(mem_agp_gart_pg_watched, 0, sizeof(mem_agp_gart_pg_watched));
    mem_agp_gart_watch_ok = 0;
    mem_agp_gart_pfn_lo   = 0u;
    mem_agp_gart_pfn_hi   = 0u;
    mem_agp_gart_base     = 0u;
    mem_agp_gart_len      = 0u;
    mem_agp_ap_base       = 0u;
    mem_agp_ap_mask       = 0u;
    if ((pages != NULL) && (mem_page_tracked_bm != NULL)) {
        for (uint32_t w = 0; w < 4u; w++) {
            uint64_t bits = bm[w];
            while (bits) {
                const uint32_t b   = (uint32_t) __builtin_ctzll(bits);
                const uint32_t pfn = lo + (w << 6) + b;
                bits &= bits - 1ULL;
                if (pfn < pages_sz) {
                    if (pages[pfn].write_b == mem_write_gart_ramb_page)
                        pages[pfn].write_b = mem_write_ramb_page;
                    if (pages[pfn].write_w == mem_write_gart_ramw_page)
                        pages[pfn].write_w = mem_write_ramw_page;
                    if (pages[pfn].write_l == mem_write_gart_raml_page)
                        pages[pfn].write_l = mem_write_raml_page;
                    mem_page_track_update(pfn);
                }
            }
        }
    }
}

void
mem_agp_gart_watch(uint32_t gart_base, uint32_t gart_len, uint32_t ap_base, uint32_t ap_mask)
{
    if (!is_cpu_thread || (pages == NULL) || (mem_page_tracked_bm == NULL) || (gart_len == 0u)
        || ((gart_base & 3u) != 0u) || (ap_mask == 0u) || ((ap_base & ap_mask) != 0u)) {
        mem_agp_gart_unwatch();
        return;
    }
    const uint32_t lo = gart_base >> 12;
    const uint32_t hi = (gart_base + gart_len - 1u) >> 12;
    if ((lo < 256u) || (hi < lo) || (hi >= mem_page_tracked_sz) || (hi >= pages_sz) || ((hi - lo) >= 256u)) {
        mem_agp_gart_unwatch();
        return;
    }
    if (mem_agp_gart_watch_ok && (mem_agp_gart_pfn_lo == lo) && (mem_agp_gart_pfn_hi == hi)
        && (mem_agp_gart_base == gart_base) && (mem_agp_gart_len == gart_len)
        && (mem_agp_ap_base == ap_base) && (mem_agp_ap_mask == ap_mask)) {
        mem_agp_tlb_flush();
        return;
    }
    mem_agp_gart_unwatch();

    mem_agp_gart_pfn_lo   = lo;
    mem_agp_gart_pfn_hi   = hi;
    mem_agp_gart_base     = gart_base;
    mem_agp_gart_len      = gart_len;
    mem_agp_ap_base       = ap_base;
    mem_agp_ap_mask       = ap_mask;
    memset(mem_agp_gart_pg_watched, 0, sizeof(mem_agp_gart_pg_watched));
    mem_agp_gart_watch_ok = 1;
}

/* An entry added by an access made for ring 3 under cpl_override (descriptor
   tables, the TSS) to a page ring 3 may not use takes its slot and is
   charged as any other, but is held out of the tables, which carry no
   user/supervisor bit. While the CPU stays in ring 3 only such accesses are
   served from it, as the table would serve them, and a ring 3 access walks
   and faults; when the CPU leaves ring 3 it goes into the tables
   (mem_held_release()). Per page (read: per set), the slot + 1 of the entry
   held, good only while that slot is marked held and still names the page:
   a flush, which may come from a device thread, ends an entry by clearing
   its slot as it always has, and writes nothing here. A write entry holds
   what writelookup2 and page_lookup would. */
static uint32_t  readlookup_held[2097152];
static uint32_t  writelookup_held[1048576];
static uint8_t   readlookup_held_slot[MEM_READLOOKUP_SIZE];
static uint8_t   writelookup_held_slot[MEM_LOOKUP_SIZE];
static uintptr_t readlookup_held_ptr[MEM_READLOOKUP_SIZE];
static uintptr_t writelookup_held_ptr[MEM_LOOKUP_SIZE];
static page_t   *writelookup_held_page[MEM_LOOKUP_SIZE];

/* Not zero while an entry may be held: the entries held since the CPU last
   left ring 3, up to INT_MAX, where the count stays until the CPU leaves
   ring 3. Written by the CPU thread only, as is the list of their
   slots (write slots from 512) for mem_held_promote(); one more than the
   size means the list overflowed and the slots get scanned. */
int              mem_held_num;
static uint32_t  mem_held_list[64];
static int       mem_held_list_num;

void
resetreadlookup(void)
{
    mem_ap_clear();
    mem_agp_tlb_clear_tracking();
    mem_mmio_r_invalidate();
    mem_mmio_w_invalidate();
    mmut_hit_r  = (uintptr_t) LOOKUP_INV;
    mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
    mmut_hit_w  = (uintptr_t) LOOKUP_INV;

    if (mem_held_num) {
        memset(readlookup_held, 0x00, sizeof(readlookup_held));
        memset(writelookup_held, 0x00, sizeof(writelookup_held));
        memset(readlookup_held_slot, 0x00, sizeof(readlookup_held_slot));
        memset(writelookup_held_slot, 0x00, sizeof(writelookup_held_slot));
        mem_held_num = 0;
    }
    mem_held_list_num = 0;

    /* Initialize the page lookup table. */
    memset(page_lookup, 0x00, (1 << 20) * sizeof(page_t *));

    /* Initialize the lookup slot rings. */
    for (int c = 0; c < MEM_READLOOKUP_SIZE; c++) {
        readlookup[c]  = 0xffffffff;

        if (c < MEM_LOOKUP_SIZE)
            writelookup[c] = 0xffffffff;
    }

    /* Initialize the tables for high (> 1024K) RAM. */
    memset(readlookup2, 0xff, (2 << 20) * sizeof(uintptr_t));
    mem_fastmem_flush_all();
    codegen_link_epoch_move();

    memset(writelookup2, 0xff, (1 << 20) * sizeof(uintptr_t));
#ifdef LOOKUP_HI_FIRST
    if (lookup_hi_used) {
        memset(readlookup2_hi, 0xff, sizeof(readlookup2_hi));
        memset(writelookup2_hi, 0xff, sizeof(writelookup2_hi));
    }
#endif

    readlnext[0]  = 0;
    readlnext[1]  = 0;
    writelnext    = 0;
    readl_used[0] = 0;
    readl_used[1] = 0;
    writel_used   = 0;
    memset(mem_read_pidx_mask, 0, sizeof(mem_read_pidx_mask));
    memset(mem_write_pidx_mask, 0, sizeof(mem_write_pidx_mask));
    writelookup_has_tracked = 0;
    writelookup_tracked_num = 0u;
    pccache       = 0xffffffff;
    high_page     = 0;
}

/* Whether a ring 3 access may use each lookup entry: set when the entry is
   added, from the page walk that translated it (flushmmucache_ring3()). */
static uint8_t readlookup_ring3[MEM_READLOOKUP_SIZE];
static uint8_t writelookup_ring3[MEM_LOOKUP_SIZE];

/* Compact 64 KB sequential metadata parallel to readlookup[0..MEM_LOOKUP_SIZE-1]
   and writelookup[0..MEM_LOOKUP_SIZE-1] so flushmmucache_cr3_revalidate() and
   mem_flush_write_page() validate surviving entries without random-access reads
   into the three 8 MB lookup tables (readlookup2/writelookup2/page_lookup):
     bits 31..12: physical page frame (phys & ~0xfffu)
     bit       0: ring3_may_use
     bit       1: MEM_META_TRACKED (page_lookup != NULL or remapped RAM) */
#define MEM_META_TRACKED 2u
static uint32_t readlookup_meta[MEM_LOOKUP_SIZE];
static uint32_t writelookup_meta[MEM_LOOKUP_SIZE];
/* Reverse map vpage -> ring slot for readlookup[0..MEM_LOOKUP_SIZE-1] and
   writelookup[0..MEM_LOOKUP_SIZE-1] so re-inserting an invalidated page reuses
   its existing slot (preventing duplicate ghost entries and false evictions
   once readl_used/writel_used reaches 65,536). */
static uint16_t readlookup_slot[1048576];
static uint16_t writelookup_slot[1048576];

/* The slots of the entries ring 3 may not use, added since the last flush,
   so that entering ring 3 visits only those and not the whole tables. A
   slot may have been reused since, so its bit is checked again. One more
   than the size means the list overflowed and the tables get scanned. */
static uint32_t readlookup_ring0[MEM_READLOOKUP_SIZE];
static int      readlookup_ring0_num;
static uint32_t writelookup_ring0[MEM_LOOKUP_SIZE];
static int      writelookup_ring0_num;

/* The page of the last successful walk and its combined user (bit 2) and
   writable (bit 1) bits, for the ring 3 bits of the lookup entries, and
   MMU_WALK_WP_EXEMPT when the walk let a write through only because its
   cpl_override kind is exempt from CR0.WP. */
static uint32_t mmu_walk_page = 0xffffffff;
static uint32_t mmu_walk_flags;

/* The walk before it: an access across a page boundary walks both pages
   before the first one's entry is added. */
static uint32_t mmu_walk_prev_page = 0xffffffff;
static uint32_t mmu_walk_prev_flags;

/* The bus pages those two walks translated to. */
static uint64_t mmu_walk_frame      = 0xffffffffffffffffULL;
static uint64_t mmu_walk_prev_frame = 0xffffffffffffffffULL;

/* An access that reaches memory without a walk that records (the 386 loop's
   walks, the walk that raises nothing, physical accesses) leaves no frame,
   so an entry its read handler makes proves nothing from an older walk. */
void
mmu_walk_forget(void)
{
    mmu_walk_frame      = 0xffffffffffffffffULL;
    mmu_walk_prev_frame = 0xffffffffffffffffULL;
}

static __inline uint64_t
mmu_walk_frame_of(uint32_t virt)
{
    if (mmu_walk_page == (virt >> 12))
        return mmu_walk_frame;
    if (mmu_walk_prev_page == (virt >> 12))
        return mmu_walk_prev_frame;
    return 0xffffffffffffffffULL;
}

/* Whether the page's own walk, when it is one of the last two, found it
   without the bits in need. */
static __inline int
mmu_walk_denies(uint32_t virt, uint32_t need)
{
    if (!(cr0 & 0x80000000))
        return 0;
    if (mmu_walk_page == (virt >> 12))
        return (mmu_walk_flags & need) != need;
    if (mmu_walk_prev_page == (virt >> 12))
        return (mmu_walk_prev_flags & need) != need;
    return 0;
}

#define MMU_WALK_WP_EXEMPT 8

/* MMU_WALK_WP_EXEMPT for a walk of a write that passes with R/W clear
   while CR0.WP is set, which only an exempt cpl_override kind gets past. */
static __inline uint32_t
mmu_walk_wp_exempt(int rw, uint64_t flags)
{
    return (rw && (cpl_override & cpl_override_wp_exempt) && !(flags & 2) && (cr0 & WP_FLAG)) ? MMU_WALK_WP_EXEMPT : 0;
}

/* Whether the page's own walk, when it is one of the last two, let the
   write that is now being made through only because of its kind. */
static __inline int
mmu_walk_wp_exempted(uint32_t virt)
{
    if (!(cpl_override & cpl_override_wp_exempt))
        return 0;
    if (mmu_walk_page == (virt >> 12))
        return !!(mmu_walk_flags & MMU_WALK_WP_EXEMPT);
    if (mmu_walk_prev_page == (virt >> 12))
        return !!(mmu_walk_prev_flags & MMU_WALK_WP_EXEMPT);
    return 0;
}

static __inline void
mem_held_listed(int slot)
{
    if (mem_held_list_num < 64)
        mem_held_list[mem_held_list_num] = slot;
    if (mem_held_list_num <= 64)
        mem_held_list_num++;
}

/* The slot of the entry held for a read index or a write page, or -1. */
static __inline int
readlookup_held_at(uint32_t index)
{
    int slot = (int) readlookup_held[index] - 1;

    if ((slot < 0) || !readlookup_held_slot[slot] || (readlookup[slot] != (int) (index & 0xfffff)) ||
        ((uint32_t) (slot >> MEM_LOOKUP_SHIFT) != (index >> 20)))
        return -1;
    return slot;
}

static __inline int
writelookup_held_at(uint32_t page)
{
    int slot = (int) writelookup_held[page] - 1;

    if ((slot < 0) || !writelookup_held_slot[slot] || (writelookup[slot] != (int) page))
        return -1;
    return slot;
}

static void mem_held_promote_read(int slot);
static void mem_held_promote_write(int slot);

/* Taken by the move of a held entry into the tables and by a flush while
   it clears the slots. A flush may come from a device thread
   (mem_mapping_recalc()): it has either cleared the slot before the move
   looks at it, and nothing goes in, or it finds the entry in the table. */
static atomic_flag mem_held_lock = ATOMIC_FLAG_INIT;

static __inline void
mem_held_lock_take(void)
{
    while (atomic_flag_test_and_set_explicit(&mem_held_lock, memory_order_acquire))
        plat_cpu_pause();
}

static __inline void
mem_held_lock_drop(void)
{
    atomic_flag_clear_explicit(&mem_held_lock, memory_order_release);
}

#ifdef LOOKUP_HI_FIRST
/* On the CPU thread, before the first block that uses the _hi tables runs */
void
mem_lookup_hi_start(void)
{
    if (lookup_hi_used)
        return;
    mem_held_lock_take();
    memset(readlookup2_hi, 0xff, LOOKUP_HI_FIRST * sizeof(uintptr_t));
    memset(writelookup2_hi, 0xff, LOOKUP_HI_FIRST * sizeof(uintptr_t));
    memcpy(&readlookup2_hi[LOOKUP_HI_FIRST], &readlookup2[LOOKUP_HI_FIRST], (1048576 - LOOKUP_HI_FIRST) * sizeof(uintptr_t));
    memcpy(&writelookup2_hi[LOOKUP_HI_FIRST], &writelookup2[LOOKUP_HI_FIRST], (1048576 - LOOKUP_HI_FIRST) * sizeof(uintptr_t));
    lookup_hi_used = 1;
    mem_held_lock_drop();
}
#endif

/* How the caller would have used the entry before calling, had it been in
   the table. The memory macros and the recompiler's ordinary routines
   (MEM_HELD_MACRO) use it for an aligned access and call for the rest.
   MEM_HELD_CALLED: the call is made whatever the tables hold (a segment
   base of FFFFFFFFh, an access with no test before it). The operand
   pointer rule (fetch_ea's eal_r and eal_w, the recompiler's routines of
   that name) uses it up to page offset FFCh, aligned or not, and past that
   the macro's rule applies (MEM_HELD_PTR_MACRO, geteab(), seteab() and
   their like). */
enum {
    MEM_HELD_MACRO = 0,
    MEM_HELD_CALLED,
    MEM_HELD_PTR_MACRO
};
static int mem_held_mode;

static __inline int
mem_held_before_call(uint32_t addr, uint32_t mask)
{
    switch (mem_held_mode) {
        case MEM_HELD_MACRO:
            return !(addr & mask);
        case MEM_HELD_CALLED:
            return 0;
        default:
            return ((addr & 0xfff) <= 0xffc) || !(addr & mask);
    }
}

/* What the last test for a held entry found. */
static uintptr_t mem_held_hit;

/* What readlookup2 / writelookup2 would hold for addr, from the entry held:
   for an access the entry is held for, and for a ring 3 access when the
   page tables as they are now let ring 3 make it. That one is the table's
   hit like any other, and the entry goes into the table: it is looked at
   with the walk that writes nothing and raises nothing, and only that
   walk's refusal keeps it held: a frame above 4 GB is an answer. */
static __inline uintptr_t
mem_held_r(uint32_t addr)
{
    uintptr_t ptr;
    int       slot;

    if (CPL != 3)
        return (uintptr_t) LOOKUP_INV;
    slot = readlookup_held_at((is_compare ? 1048576 : 0) | (addr >> 12));
    if (slot < 0)
        return (uintptr_t) LOOKUP_INV;
    ptr = readlookup_held_ptr[slot];
    if (!cpl_override) {
        if (mmutranslate_noabrt(addr, 0) == 0xffffffffffffffffULL)
            return (uintptr_t) LOOKUP_INV;
        mem_held_promote_read(slot);
    }
    return ptr;
}

static __inline uintptr_t
mem_held_w(uint32_t addr)
{
    uintptr_t ptr;
    int       slot;

    if (CPL != 3)
        return (uintptr_t) LOOKUP_INV;
    slot = writelookup_held_at(addr >> 12);
    if (slot < 0)
        return (uintptr_t) LOOKUP_INV;
    ptr = writelookup_held_ptr[slot];
    if (!cpl_override) {
        if (mmutranslate_noabrt(addr, 1) == 0xffffffffffffffffULL)
            return (uintptr_t) LOOKUP_INV;
        mem_held_promote_write(slot);
    }
    return ptr;
}

int
mem_held_write_listed(uint32_t page)
{
    return mem_held_num && (CPL == 3) && (writelookup_held_at(page) >= 0);
}

uintptr_t
mem_held_read(uint32_t addr)
{
    return mem_held_r(addr);
}

page_t *
mem_held_write_page(uint32_t page)
{
    page_t *pl;
    int     slot;

    if (CPL != 3)
        return NULL;
    slot = writelookup_held_at(page);
    if (slot < 0)
        return NULL;
    pl = writelookup_held_page[slot];
    if (pl && !cpl_override) {
        if (mmutranslate_noabrt(page << 12, 1) == 0xffffffffffffffffULL)
            return NULL;
        mem_held_promote_write(slot);
    }
    return pl;
}

/* The entry a slot holds, if it still does, into the tables; with
   mem_held_lock taken, so the slot's page is read once and stays. */
static void
mem_held_promote_read_locked(int slot)
{
    uint32_t index;

    if (!readlookup_held_slot[slot])
        return;
    readlookup_held_slot[slot] = 0;
    if (readlookup[slot] == (int) 0xffffffff)
        return;
    index = ((slot & MEM_LOOKUP_SIZE) ? 1048576 : 0) | (uint32_t) readlookup[slot];
    if (readlookup_held[index] == (slot + 1)) {
        readlookup2_set(index, readlookup_held_ptr[slot]);
        readlookup_held[index] = 0;
    }
}

static void
mem_held_promote_write_locked(int slot)
{
    uint32_t page;

    if (!writelookup_held_slot[slot])
        return;
    writelookup_held_slot[slot] = 0;
    if (writelookup[slot] == (int) 0xffffffff)
        return;
    page = (uint32_t) writelookup[slot];
    if (writelookup_held[page] == (slot + 1)) {
        if (writelookup_held_page[slot])
            page_lookup[page] = writelookup_held_page[slot];
        if (writelookup_held_ptr[slot] != (uintptr_t) LOOKUP_INV)
            writelookup2_set(page, writelookup_held_ptr[slot]);
        writelookup_held[page] = 0;
    }
}

static void
mem_held_promote_read(int slot)
{
    mem_held_lock_take();
    mem_held_promote_read_locked(slot);
    mem_held_lock_drop();
}

static void
mem_held_promote_write(int slot)
{
    mem_held_lock_take();
    mem_held_promote_write_locked(slot);
    mem_held_lock_drop();
}

/* The CPU has left ring 3: every entry held goes into the tables, which
   are from here on what they would be had nothing been held. No walk and
   no charge: the slots were taken and charged when the entries were added. */
void
mem_held_promote(void)
{
    mem_held_lock_take();
    if (mem_held_list_num > 64) {
        for (int c = 0; c < MEM_READLOOKUP_SIZE; c++)
            mem_held_promote_read_locked(c);
        for (int c = 0; c < MEM_LOOKUP_SIZE; c++)
            mem_held_promote_write_locked(c);
    } else {
        for (int c = 0; c < mem_held_list_num; c++) {
            if (mem_held_list[c] >= MEM_READLOOKUP_SIZE)
                mem_held_promote_write_locked(mem_held_list[c] - MEM_READLOOKUP_SIZE);
            else
                mem_held_promote_read_locked(mem_held_list[c]);
        }
    }
    mem_held_lock_drop();
    mem_held_list_num = 0;
    mem_held_num      = 0;
}

static void mem_ap_fill(uint32_t addr, int read);
static void mem_ap_install_tlb(const mem_ap_entry_t *e, uint32_t addr);
static void mem_phys_written_range(uint32_t addr, uint32_t len);
#ifdef USE_DYNAREC
extern void codegen_untrack_queue_add(uint32_t pfn);
extern void codegen_smc_queue_add(uint32_t pfn);
#endif

/* The aperture entry for a write at linear addr, while every value it was
   made from still holds; NULL for the walk and the handler to run. */
static __inline const mem_ap_entry_t *
mem_ap_lookup(uint32_t addr)
{
    const uint32_t vpg = addr >> 12;

    if (LIKELY((vpg < mem_ap_min_pg) || (vpg > mem_ap_max_pg)))
        return NULL;

    const mem_ap_entry_t *e = &mem_ap[vpg & (MEM_AP_ENTRIES - 1)];

    if ((e->tag != (vpg | MEM_AP_VALID)) || (e->epoch != mem_ap_epoch) || cpu_state.abrt || cpu_dr_armed)
        return NULL;
    /* The generations in agpgart_translate()'s order. */
    if ((atomic_load_explicit(e->gart_gen, memory_order_acquire) != e->gen) || (mem_mapping_gen != e->gen))
        return NULL;
    if ((*e->pde_ptr != e->pde) || (*e->pte_ptr != e->pte) || (*e->gart_ptr != e->gart))
        return NULL;
    return e;
}

/* What the walk and the physical write leave behind, before the store. */
static __inline void
mem_ap_walked(const mem_ap_entry_t *e, uint32_t addr)
{
    mmu_walk_prev_page  = mmu_walk_page;
    mmu_walk_prev_flags = mmu_walk_flags;
    mmu_walk_prev_frame = mmu_walk_frame;
    mmu_walk_page    = addr >> 12;
    mmu_walk_flags   = 6;
    mmu_walk_frame   = e->pte & ~0xfff;
    addr64a[0]       = (e->pte & ~0xfff) + (addr & 0xfff);
    mem_logical_addr = 0xffffffff;
}

#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
extern void codegen_direct_unlink_xpage(void);
extern void codegen_direct_unlink_xpage_vpage(uint32_t vpage);
extern void codegen_direct_revalidate_xpage(const uint32_t *const *pde_pt, const uint8_t *pde_fl, const uint32_t *pde_val);
extern void codegen_ras_flush(void);
extern void codegen_ras_flush_vpage(uint32_t vpage);
extern uint64_t codegen_xpage_pidx_mask[16];
extern int      codegen_xpage_new_since_cr3;
static uint32_t mem_full_flush_gen = 1u;
#endif

static uint64_t mem_pse_pidx_mask[16];

static void
flush_read_lookup_body(int unlink_xpage)
{
    mem_ap_clear();
    /* The page tables may have changed (CR3 load, INVLPG), so the last walk
       no longer describes them. */
    mem_mmio_r_invalidate();
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    codegen_ras_flush();
    if (unlink_xpage)
        codegen_direct_unlink_xpage();
#else
    (void) unlink_xpage;
#endif
    mmu_walk_page        = 0xffffffff;
    mmu_walk_prev_page   = 0xffffffff;
    readlookup_ring0_num = 0;
    if (is_cpu_thread) {
        mmut_hit_r  = (uintptr_t) LOOKUP_INV;
        mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
    }

    mem_held_lock_take();
    mem_fastmem_flush_all();
    for (int c = 0; c < readl_used[0]; c++) {
        const int pg = readlookup[c];

        if (pg != (int) 0xffffffff) {
            readlookup2_clear(pg);
            readlookup_flags[pg] = 0;
            readlookup[c]        = 0xffffffff;
        }
    }
    readl_used[0] = 0;
    readlnext[0]  = 0;
    memset(mem_read_pidx_mask, 0, sizeof(mem_read_pidx_mask));
    memset(mem_pse_pidx_mask, 0, sizeof(mem_pse_pidx_mask));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    if (unlink_xpage)
        mem_full_flush_gen++;
#endif
    if (UNLIKELY(readl_used[1] > 0)) {
        for (int c = MEM_LOOKUP_SIZE; c < (MEM_LOOKUP_SIZE + readl_used[1]); c++) {
            const int pg = readlookup[c];

            if (pg != (int) 0xffffffff) {
                readlookup2_clear(pg | 1048576);
                readlookup[c] = 0xffffffff;
            }
        }
        readl_used[1] = 0;
        readlnext[1]  = 0;
    }
    mem_held_lock_drop();
    codegen_link_epoch_move();
}

static void
flush_read_lookup(void)
{
    flush_read_lookup_body(1);
}

static void
flush_write_lookup(void)
{
    mem_ap_clear();
    mem_mmio_w_invalidate();
    writelookup_ring0_num = 0;
    if (is_cpu_thread)
        mmut_hit_w = (uintptr_t) LOOKUP_INV;

    mem_held_lock_take();
    for (int c = 0; c < writel_used; c++) {
        if (writelookup[c] != (int) 0xffffffff) {
            page_lookup[writelookup[c]] = NULL;
            writelookup2_clear(writelookup[c]);
            writelookup[c] = 0xffffffff;
        }
    }
    writel_used = 0;
    writelnext  = 0;
    memset(mem_write_pidx_mask, 0, sizeof(mem_write_pidx_mask));
    writelookup_has_tracked = 0;
    writelookup_tracked_num = 0u;
    mem_held_lock_drop();
}

void
flushmmucache(void)
{
    mem_pt_watch_mark_all_dirty();
    flush_read_lookup();
    flush_write_lookup();
    mmuflush++;

    pccache  = (uint32_t) 0xffffffff;
    pccache2 = (uint8_t *) 0xffffffff;

#ifdef USE_DYNAREC
    codegen_flush();
#endif
}

void
flushmmucache_write(void)
{
    flush_write_lookup();
    mem_fastmem_on_wp_change();
    mmuflush++;
}

void
flushmmucache_pc(void)
{
    mmuflush++;

    pccache  = (uint32_t) 0xffffffff;
    pccache2 = (uint8_t *) 0xffffffff;

#ifdef USE_DYNAREC
    codegen_flush();
#endif
}

void
flushmmucache_nopc(void)
{
    flush_read_lookup();
    flush_write_lookup();
}

void
flushmmucache_page(uint32_t addr)
{
    const uint32_t vpage = addr >> 12;
    const uint32_t pidx  = vpage >> 10;

    if (!(cr0 >> 31))
        return;
    /* PAE or held entries fall back to full flush. Under CR4.PSE, fall back
       only when the target PDE is (or cached) a 4 MB large page so 4 KB pages
       under Windows 2000/XP still get O(1) single-page INVLPG. */
    if ((cr4 & CR4_PAE) || mem_held_num) {
        flushmmucache_pc();
        flushmmucache_nopc();
        return;
    }
    if (cr4 & CR4_PSE) {
        int is_pse = (int) ((mem_pse_pidx_mask[pidx >> 6] >> (pidx & 63)) & 1u);

        if (!is_pse) {
            const uint32_t pd_phys = cr3 & ~0xfffu;
            uint8_t       *pd_base = mem_exec_ptr_fast(pd_phys);

            if (pd_base == NULL) {
                is_pse = 1;
            } else {
                const uint32_t *pd = (const uint32_t *) (pd_base + (pd_phys & (MEM_GRANULARITY_SIZE - 1)));
                if ((pd[pidx] & 0x81u) == 0x81u)
                    is_pse = 1;
            }
        }
        if (is_pse) {
            flushmmucache_pc();
            flushmmucache_nopc();
            return;
        }
    }

    mmuflush++;
    if (pccache == vpage) {
        pccache  = (uint32_t) 0xffffffff;
        pccache2 = (uint8_t *) 0xffffffff;
    }
#ifdef USE_DYNAREC
    if ((get_phys_virt >> 12) == vpage)
        get_phys_phys = 0xffffffff;
#    if (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    codegen_direct_unlink_xpage_vpage(vpage);
    codegen_ras_flush_vpage(vpage);
#    endif
#endif
    mem_ap_clear();
    mem_mmio_r_invalidate();
    mem_mmio_w_invalidate();
    if (mmu_walk_page == vpage)
        mmu_walk_page = 0xffffffff;
    if (mmu_walk_prev_page == vpage)
        mmu_walk_prev_page = 0xffffffff;
    if (is_cpu_thread) {
        if (mmut_hit_r_page == vpage)
            mmut_hit_r = (uintptr_t) LOOKUP_INV;
        if (mmut_hit_r2_page == vpage)
            mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
        if (mmut_hit_w_page == vpage)
            mmut_hit_w = (uintptr_t) LOOKUP_INV;
    }
    if ((readlookup2[vpage] != (uintptr_t) LOOKUP_INV)
        || (readlookup2[vpage | 1048576] != (uintptr_t) LOOKUP_INV)) {
        const uint32_t rs = readlookup_slot[vpage];

        readlookup2_clear(vpage);
        readlookup2_clear(vpage | 1048576);
        readlookup_flags[vpage] = 0;
        codegen_link_epoch_move_cpu();
        if ((rs < (uint32_t) readl_used[0]) && (readlookup[rs] == (int) vpage))
            readlookup[rs] = 0xffffffff;
        if (UNLIKELY(readl_used[1] > 0)) {
            for (int c = MEM_LOOKUP_SIZE; c < (MEM_LOOKUP_SIZE + readl_used[1]); c++) {
                if (readlookup[c] == (int) vpage)
                    readlookup[c] = 0xffffffff;
            }
        }
    }
    mem_fastmem_unmap_vpage_all(vpage);
    if ((writelookup2[vpage] != (uintptr_t) LOOKUP_INV) || (page_lookup[vpage] != NULL)) {
        const uint32_t ws = writelookup_slot[vpage];

        writelookup2_clear(vpage);
        page_lookup[vpage] = NULL;
        if ((ws < (uint32_t) writel_used) && (writelookup[ws] == (int) vpage))
            writelookup[ws] = 0xffffffff;
    }
}

static void
drop_ring0_read_entry(int c)
{
    const uint32_t page = (uint32_t) readlookup[c];

    if ((page < 1048576) && !readlookup_ring3[c]) {
        if (c < MEM_LOOKUP_SIZE) {
            if (readlookup_slot[page] == (uint16_t) c) {
                readlookup2_clear(page);
                readlookup_flags[page] = 0;
            }
        } else {
            readlookup2_clear(page | 1048576);
        }
        readlookup[c] = 0xffffffff;
        codegen_link_epoch_move_cpu();
    }
}

static void
drop_ring0_write_entry(int c)
{
    if ((writelookup[c] != (int) 0xffffffff) && !writelookup_ring3[c]) {
        const int pg = writelookup[c];
        if (writelookup_slot[pg] == (uint16_t) c) {
            page_lookup[pg] = NULL;
            writelookup2_clear(pg);
        }
        writelookup[c] = 0xffffffff;
    }
}

/* Entering ring 3. The lookup tables carry no user/supervisor bit, and an
   entry added in ring 0 skipped the ring 3 checks of the page walk, so it
   must not be used from ring 3 unless the page allows it: user, and also
   writable for a write entry. Those entries stay. A processor's TLB keeps
   them as well and checks the cached bits on each access.
   Windows 9x maps nearly everything as user pages and enters ring 3 for
   every V86 call, every return to an application and every CLI or STI a
   DOS extender traps on, so flushing all entries there made each switch
   start from empty tables. */
void
flushmmucache_ring3(void)
{
    mmut_hit_r  = (uintptr_t) LOOKUP_INV;
    mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
    mmut_hit_w  = (uintptr_t) LOOKUP_INV;
    if (readlookup_ring0_num > MEM_READLOOKUP_SIZE) {
        for (int set = 0; set < 2; set++) {
            for (int c = set << MEM_LOOKUP_SHIFT; c < ((set << MEM_LOOKUP_SHIFT) + readl_used[set]); c++)
                drop_ring0_read_entry(c);
        }
    } else {
        for (int i = 0; i < readlookup_ring0_num; i++)
            drop_ring0_read_entry(readlookup_ring0[i]);
    }
    readlookup_ring0_num = 0;

    if (writelookup_ring0_num > MEM_LOOKUP_SIZE) {
        for (int c = 0; c < writel_used; c++)
            drop_ring0_write_entry(c);
    } else {
        for (int i = 0; i < writelookup_ring0_num; i++)
            drop_ring0_write_entry(writelookup_ring0[i]);
    }
    writelookup_ring0_num = 0;
    mem_fastmem_sync_cpl(1u);
}

void
mem_flush_write_page(uint32_t addr, UNUSED(uint32_t virt))
{
    const page_t *page_target = &pages[addr >> 12];
    /* Where the page is stored, if not at ram[addr] (remapped RAM). */
    const uint8_t *mem        = ((page_target->mem != NULL) && (page_target->mem != page_ff)) ? page_target->mem : NULL;

    mem_fastmem_protect_pfn_ro(addr >> 12);
    mmut_hit_w = (uintptr_t) LOOKUP_INV;

    const uint32_t addr_page = addr & ~0xfffu;

    if (UNLIKELY(mem_agp_tlb_cnt > 0u)) {
        for (uint32_t i = 0; i < mem_agp_tlb_cnt;) {
            if (mem_agp_tlb_ra[i] == addr_page) {
                const uint32_t vpg = mem_agp_tlb_vpg[i];
                writelookup2_clear(vpg);
                page_lookup[vpg] = NULL;
                mem_agp_tlb_remove_at(i);
            } else {
                i++;
            }
        }
    }

    for (int c = 0; c < writel_used; c++) {
        if (writelookup[c] != (int) 0xffffffff) {
            if (LIKELY(!mem_held_num && ((writelookup_meta[c] & ~0xfffu) != addr_page) && !(writelookup_meta[c] & MEM_META_TRACKED)))
                continue;
            /* Match every virtual alias of the physical page, not only the
               one being compiled, as each holds its own RAM offset. */
            uintptr_t     virt_page = (uintptr_t) (uint32_t) writelookup[c] << 12;
            uintptr_t     target    = (uintptr_t) &ram[(uintptr_t) addr_page - virt_page];
            uintptr_t     w2        = writelookup2[writelookup[c]];
            const page_t *pl        = page_lookup[writelookup[c]];
            int           held      = mem_held_num ? writelookup_held_at(writelookup[c]) : -1;

            /* An entry held counts as what it would have put in the tables. */
            if (held >= 0) {
                if (pl == NULL)
                    pl = writelookup_held_page[held];
                if (w2 == (uintptr_t) LOOKUP_INV)
                    w2 = writelookup_held_ptr[held];
            }
            /* The translation stays where it is, as the processor's TLB
               keeps it: dropping it would make the next write walk the
               page tables again. Writes through it take the page's
               tracked path instead, the form an entry made for a page
               holding code has. */
            if ((w2 == target) || ((mem != NULL) && (w2 == ((uintptr_t) mem - virt_page))) || (pl == page_target)) {
                if ((writelookup2[writelookup[c]] != (uintptr_t) LOOKUP_INV) || (page_lookup[writelookup[c]] != NULL)) {
                    writelookup2_clear(writelookup[c]);
                    page_lookup[writelookup[c]] = (page_t *) page_target;
                    if (!(writelookup_meta[c] & MEM_META_TRACKED)) {
                        writelookup_meta[c] |= MEM_META_TRACKED;
                        mem_writelookup_note_tracked(c);
                    }
                }
                if (held >= 0) {
                    writelookup_held_page[held] = (page_t *) page_target;
                    writelookup_held_ptr[held]  = LOOKUP_INV;
                    if (!(writelookup_meta[c] & MEM_META_TRACKED)) {
                        writelookup_meta[c] |= MEM_META_TRACKED;
                        mem_writelookup_note_tracked(c);
                    }
                }
            }
        }
    }
}

/* Single-pass equivalent of mem_flush_write_page() for a batch of newly armed
   watched PT pages: converts any surviving direct writelookup2 entries for
   watched PFNs to tracked page_lookup entries in one writel_used scan. */
static void
mem_flush_write_pt_watched(void)
{
    mmut_hit_w = (uintptr_t) LOOKUP_INV;

    if (UNLIKELY(mem_agp_tlb_cnt > 0u)) {
        for (uint32_t i = 0; i < mem_agp_tlb_cnt;) {
            if (mem_pt_is_watched(mem_agp_tlb_ra[i] >> 12)) {
                const uint32_t vpg = mem_agp_tlb_vpg[i];
                writelookup2_clear(vpg);
                page_lookup[vpg] = NULL;
                mem_agp_tlb_remove_at(i);
            } else {
                i++;
            }
        }
    }

    for (int c = 0; c < writel_used; c++) {
        const int vpg = writelookup[c];
        if (vpg == (int) 0xffffffff)
            continue;
        const uint32_t meta = writelookup_meta[c];
        const uint32_t pfn  = meta >> 12;
        if (!mem_pt_is_watched(pfn))
            continue;
        page_t *const page_target = &pages[pfn];
        if ((writelookup2[vpg] != (uintptr_t) LOOKUP_INV) || (page_lookup[vpg] != NULL)) {
            writelookup2_clear(vpg);
            page_lookup[vpg] = page_target;
            if (!(meta & MEM_META_TRACKED)) {
                writelookup_meta[c] |= MEM_META_TRACKED;
                mem_writelookup_note_tracked(c);
            }
        }
        if (UNLIKELY(mem_held_num)) {
            const int held = writelookup_held_at(vpg);
            if (held >= 0) {
                writelookup_held_page[held] = page_target;
                writelookup_held_ptr[held]  = LOOKUP_INV;
                if (!(writelookup_meta[c] & MEM_META_TRACKED)) {
                    writelookup_meta[c] |= MEM_META_TRACKED;
                    mem_writelookup_note_tracked(c);
                }
            }
        }
    }
}

#define mmutranslate_read(addr)  mmutranslatereal(addr, 0)
#define mmutranslate_write(addr) mmutranslatereal(addr, 1)
/* A page-table walk can legitimately land on a physical page with no RAM behind it:
   `_mem_exec[]` is explicitly NULL both for addresses beyond installed RAM and for
   MMIO-style mappings that have no exec pointer. The old macros cast that NULL and
   indexed it, so a guest that merely pointed CR3 somewhere unbacked terminated the
   emulator - observed as an access violation at the `rammap(addr2)` in
   mmutranslatereal_normal() below, with an Intel Inboard 386/PC and Intel's own
   INBRDPC.SYS, which does exactly that. Hardware has no notion of "absent" here; it
   reads the bus and gets floating high bits. So substitute a shared page of 0xFF,
   matching this file's own convention that an unmapped read returns 0xFF.

   This keeps both macros usable as lvalues, which matters because several callers do
   `rammap(x) |= ...` to set accessed/dirty bits. Those writes land in the scratch page
   and are discarded, which is correct for memory that is not there - and the page stays
   all-ones because the only writes are ORs of a few bits, so it cannot drift into
   handing back a bogus present entry later. */
static uint8_t   mem_unbacked_pt_page[MEM_GRANULARITY_SIZE];
static uint32_t  mem_cr3_pd_phys = 0xffffffffu;
static uint32_t  mem_cr3_pd_gen  = 0;
static uint32_t *mem_cr3_pd_ptr  = NULL;

static __inline uint8_t *
rammap_backing_fast(uint32_t phys)
{
    const uint32_t g = phys >> MEM_GRANULARITY_BITS;

#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect(((mem_exec_ram_bitmap[g >> 6] >> (g & 63)) & 1u) != 0, 1))
#else
    if ((mem_exec_ram_bitmap[g >> 6] >> (g & 63)) & 1u)
#endif
        return &ram[phys & ~MEM_GRANULARITY_MASK];
    {
        uint8_t *p = _mem_exec[g];

        return p ? p : mem_unbacked_pt_page;
    }
}

#define rammap_backing(x)        rammap_backing_fast(x)
#define rammap(x)                ((uint32_t *) rammap_backing(x))[((x) >> 2) & MEM_GRANULARITY_QMASK]
#define rammap64(x)              ((uint64_t *) rammap_backing(x))[((x) >> 3) & MEM_GRANULARITY_PMASK]

#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
/* Shared precomputed 1024-entry PDE->PT cache used by both
   flushmmucache_cr3_revalidate() and codegen_direct_revalidate_xpage().
   Non-present / 4 MB / non-RAM PDEs point at mem_cr3_zero_pt so 16-ahead
   PTE prefetches are completely branchless with zero stamp/NULL checks.
   mem_cr3_fl[] bits:
     0x01 = Present RAM PT or 4 MB PSE page (xpage source presence)
     0x02 = 0x01 + Accessed (mem.c valid / xpage sup exec)
     0x04 = 0x02 + User (mem.c ring3 / xpage user exec)
     0x08 = 0x02 + Writable (mem.c write)
     0x10 = 0x01 + Supervisor-only (!User, xpage sup-only)
     0x40 = 0x02 + Dirty (4 MB PSE write)
     0x80 = 4 MB PSE large page (physical base in mem_cr3_prev_pd[idx]) */
static const uint32_t  mem_cr3_zero_pt[1024] __attribute__((aligned(64)));
static uint32_t        mem_cr3_prev_pd[1024] __attribute__((aligned(64)));
static const uint32_t *mem_cr3_pt[1024] __attribute__((aligned(64)));
static uint8_t         mem_cr3_fl[1024] __attribute__((aligned(64)));
static uint32_t        mem_cr3_prev_exec_gen;
static int             mem_cr3_prev_pse;
static int             mem_cr3_cache_ready;

/* Bit-exact 4 KB shadow page-table cache (512 slots) plus 1024-entry 4 MB PSE
   shadow PDE table. On CR3 writes, each active 4 KB PT is compared with SSE2/
   AVX2 against its shadow, and each active 4 MB PSE PDE is verified in a single
   uint32_t compare. ABA-free: every TLB/MMIO insertion checks that the new
   mapping satisfies the shadow PTE/PDE, invalidating the slot if not. */
#define MEM_CR3_SHADOW_SLOTS 512u
#define MEM_CR3_SHADOW_MASK  (MEM_CR3_SHADOW_SLOTS - 1u)
static uint32_t mem_cr3_shadow_pt[MEM_CR3_SHADOW_SLOTS][1024] __attribute__((aligned(64)));
static uint32_t mem_cr3_shadow_pde[MEM_CR3_SHADOW_SLOTS];
static uint32_t mem_cr3_shadow_pse_pde[1024] __attribute__((aligned(64)));
static uint16_t mem_cr3_pidx_to_slot[1024];
static uint16_t mem_cr3_slot_pidx[MEM_CR3_SHADOW_SLOTS];
static uint32_t mem_cr3_shadow_used;
static uint32_t mem_cr3_shadow_exec_gen;
static uint32_t mem_cr3_shadow_flush_gen;
static int      mem_cr3_shadow_wp;
static int      mem_cr3_shadow_pse;
static int      mem_cr3_shadow_ready;
static uint64_t mem_cr3_np_pidx_mask[16];
static uint32_t mem_cr3_shadow_epoch = 1u;
static struct {
    uint32_t pfn;
    uint32_t epoch;
} mem_pt_active_cache[64];

static inline void
mem_cr3_shadow_epoch_bump(void)
{
    if (UNLIKELY(++mem_cr3_shadow_epoch == 0u)) {
        memset(mem_pt_active_cache, 0, sizeof(mem_pt_active_cache));
        mem_cr3_shadow_epoch = 1u;
    }
}

static __inline void
mem_cr3_shadow_note_insert(uint32_t pg, uint32_t phys, uint32_t need)
{
    if (mem_cr3_shadow_ready && (mem_cr3_shadow_flush_gen == mem_full_flush_gen)) {
        const uint32_t pidx = pg >> 10;
        const uint32_t pse  = mem_cr3_shadow_pse_pde[pidx];

        if (UNLIKELY(pse != 0u)) {
            const uint32_t exp_pa = (pse & ~0x3fffffu) | ((pg & 0x3ffu) << 12);

            if (UNLIKELY((((exp_pa ^ phys) & ~0xfffu) | (~pse & (need & 0x67u))) != 0u)) {
                if ((((exp_pa ^ phys) & ~0xfffu) | (~pse & (need & ~0x60u))) == 0u)
                    mem_cr3_shadow_pse_pde[pidx] = pse | (need & 0x60u);
                else {
                    mem_cr3_shadow_pse_pde[pidx] = 0u;
                    mem_cr3_shadow_epoch_bump();
                }
            }
            return;
        }
        const uint32_t s = mem_cr3_pidx_to_slot[pidx];

        if (s != 0xffffu) {
            const uint32_t spte = mem_cr3_shadow_pt[s][pg & 0x3ffu];
            const uint32_t pde  = mem_cr3_shadow_pde[s];

            if (UNLIKELY((((spte ^ phys) & ~0xfffu) | (~spte & need) | (~pde & (need & 0x27u))) != 0u)) {
                /* If only PTE Accessed (0x20) and/or Dirty (0x40) transitioned 0->1
                   on the same present physical frame with matching U/W permissions,
                   promote those bits in the shadow PTE in place instead of throwing
                   away the entire 4 KB shadow page table. */
                if ((((spte ^ phys) & ~0xfffu) | (~spte & (need & ~0x60u)) | (~pde & (need & 0x27u))) == 0u) {
                    mem_cr3_shadow_pt[s][pg & 0x3ffu] = spte | (need & 0x60u);
                } else if (!(spte & 0x01u) && ((~pde & (need & 0x27u)) == 0u)
                           && mem_cr3_cache_ready && (mem_cr3_prev_pd[pidx] == pde)
                           && (mem_cr3_fl[pidx] & 0x02u)) {
                    /* Newly demand-mapped page (old shadow PTE was not-present):
                       mirror the live guest PTE in place so the next MOV CR3 does
                       not discard the 4 KB shadow PT or run a 32K TLB scan. */
                    const uint32_t cur_pte = mem_cr3_pt[pidx][pg & 0x3ffu];

                    if ((((cur_pte ^ phys) & ~0xfffu) | (~cur_pte & need)) == 0u)
                        mem_cr3_shadow_pt[s][pg & 0x3ffu] = cur_pte;
                    else {
                        mem_cr3_shadow_pde[s] = 0xffffffffu;
                        mem_cr3_shadow_epoch_bump();
                    }
                } else {
                    mem_cr3_shadow_pde[s] = 0xffffffffu;
                    mem_cr3_shadow_epoch_bump();
                }
            }
        }
    }
}

#ifdef MEM_CR3_HAVE_AVX2_DISPATCH
static int mem_cr3_has_avx2 = -1;

static __attribute__((target("avx2"), noinline)) int
mem_cr3_diff_pt_avx2(uint32_t pidx, const uint32_t *pt, uint32_t *shd, int *held_locked)
{
    int any_code_inval = 0;

    for (uint32_t outer = 0; outer < 1024u; outer += 64u) {
        __m256i acc = _mm256_set1_epi32(-1);

        for (uint32_t i = outer; i < (outer + 64u); i += 32u) {
            const __m256i c0 = _mm256_cmpeq_epi32(_mm256_loadu_si256((const __m256i *) &pt[i + 0u]),
                                                  _mm256_load_si256((const __m256i *) &shd[i + 0u]));
            const __m256i c1 = _mm256_cmpeq_epi32(_mm256_loadu_si256((const __m256i *) &pt[i + 8u]),
                                                  _mm256_load_si256((const __m256i *) &shd[i + 8u]));
            const __m256i c2 = _mm256_cmpeq_epi32(_mm256_loadu_si256((const __m256i *) &pt[i + 16u]),
                                                  _mm256_load_si256((const __m256i *) &shd[i + 16u]));
            const __m256i c3 = _mm256_cmpeq_epi32(_mm256_loadu_si256((const __m256i *) &pt[i + 24u]),
                                                  _mm256_load_si256((const __m256i *) &shd[i + 24u]));
            acc              = _mm256_and_si256(acc, _mm256_and_si256(_mm256_and_si256(c0, c1), _mm256_and_si256(c2, c3)));
        }
        if (UNLIKELY(_mm256_movemask_epi8(acc) != -1)) {
            for (uint32_t j = outer; j < (outer + 64u); j++) {
                const uint32_t old = shd[j];
                const uint32_t cur = pt[j];

                if (cur != old) {
                    shd[j] = cur;
                    if ((((old ^ cur) & ~0x60u) != 0u) || ((old & ~cur) != 0u) || !(old & 0x01u)) {
                        const uint32_t pg = (pidx << 10) | j;

                        if (!*held_locked) {
                            mem_held_lock_take();
                            *held_locked = 1;
                        }
                        if (readlookup2[pg] != (uintptr_t) LOOKUP_INV) {
                            readlookup2_clear(pg);
                            readlookup_flags[pg] = 0;
                        }
                        if ((writelookup2[pg] != (uintptr_t) LOOKUP_INV) || (page_lookup[pg] != NULL)) {
                            writelookup2_clear(pg);
                            page_lookup[pg] = NULL;
                        }
                        if ((old & 0x01u) ? mem_page_is_tracked(old >> 12) : (cur & 0x01u))
                            any_code_inval = 1;
                    }
                }
            }
        }
    }
    return any_code_inval;
}
#endif

/* Compare 4 KB guest page table `pt` against shadow `shd` in 256-byte (4 cache
   line) SSE2 blocks (1 movemask/branch per 64 PTEs instead of 16). On any
   differing PTE, update `shd[j]` in place (no 4 KB memcpy) and invalidate only
   the exact affected virtual page `pg` in readlookup2/writelookup2/page_lookup
   in O(1), avoiding the 32,768-entry lookup scans. Returns 1 iff any PTE
   required TLB invalidation (beyond pure A/D 0->1 transitions on the same
   present frame). */
static __inline int
mem_cr3_diff_pt_sse2(uint32_t pidx, const uint32_t *pt, uint32_t *shd, int *held_locked)
{
#ifdef MEM_CR3_HAVE_AVX2_DISPATCH
    if (LIKELY(mem_cr3_has_avx2 > 0))
        return mem_cr3_diff_pt_avx2(pidx, pt, shd, held_locked);
#endif
    int any_code_inval = 0;

    for (uint32_t outer = 0; outer < 1024u; outer += 64u) {
        __m128i acc = _mm_set1_epi32(-1);

        for (uint32_t i = outer; i < (outer + 64u); i += 16u) {
            const __m128i c0 = _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i *) &pt[i + 0u]),
                                               _mm_load_si128((const __m128i *) &shd[i + 0u]));
            const __m128i c1 = _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i *) &pt[i + 4u]),
                                               _mm_load_si128((const __m128i *) &shd[i + 4u]));
            const __m128i c2 = _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i *) &pt[i + 8u]),
                                               _mm_load_si128((const __m128i *) &shd[i + 8u]));
            const __m128i c3 = _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i *) &pt[i + 12u]),
                                               _mm_load_si128((const __m128i *) &shd[i + 12u]));
            acc              = _mm_and_si128(acc, _mm_and_si128(_mm_and_si128(c0, c1), _mm_and_si128(c2, c3)));
        }
        if (UNLIKELY(_mm_movemask_epi8(acc) != 0xffff)) {
            for (uint32_t j = outer; j < (outer + 64u); j++) {
                const uint32_t old = shd[j];
                const uint32_t cur = pt[j];

                if (cur != old) {
                    shd[j] = cur;
                    if ((((old ^ cur) & ~0x60u) != 0u) || ((old & ~cur) != 0u) || !(old & 0x01u)) {
                        const uint32_t pg = (pidx << 10) | j;

                        if (!*held_locked) {
                            mem_held_lock_take();
                            *held_locked = 1;
                        }
                        if (readlookup2[pg] != (uintptr_t) LOOKUP_INV) {
                            readlookup2_clear(pg);
                            readlookup_flags[pg] = 0;
                        }
                        if ((writelookup2[pg] != (uintptr_t) LOOKUP_INV) || (page_lookup[pg] != NULL)) {
                            writelookup2_clear(pg);
                            page_lookup[pg] = NULL;
                        }
                        if ((old & 0x01u) ? mem_page_is_tracked(old >> 12) : (cur & 0x01u))
                            any_code_inval = 1;
                    }
                }
            }
        }
    }
    return any_code_inval;
}

/* PDE permission bits changed on a shadowed PDE: invalidate every previously
   present PTE in O(1) while copying the new 4 KB page table into `shd`. */
static int
mem_cr3_replace_pt_sse2(uint32_t pidx, const uint32_t *pt, uint32_t *shd, int *held_locked)
{
    const __m128i zero           = _mm_setzero_si128();
    int           any_code_inval = 0;

    for (uint32_t outer = 0; outer < 1024u; outer += 64u) {
        __m128i acc = _mm_setzero_si128();

        for (uint32_t i = outer; i < (outer + 64u); i += 16u) {
            const __m128i s0 = _mm_load_si128((const __m128i *) &shd[i + 0u]);
            const __m128i s1 = _mm_load_si128((const __m128i *) &shd[i + 4u]);
            const __m128i s2 = _mm_load_si128((const __m128i *) &shd[i + 8u]);
            const __m128i s3 = _mm_load_si128((const __m128i *) &shd[i + 12u]);
            acc              = _mm_or_si128(acc, _mm_or_si128(_mm_or_si128(s0, s1), _mm_or_si128(s2, s3)));
        }
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(acc, zero)) != 0xffff) {
            for (uint32_t j = outer; j < (outer + 64u); j++) {
                const uint32_t old = shd[j];
                if (old & 0x01u) {
                    const uint32_t pg = (pidx << 10) | j;

                    if (!*held_locked) {
                        mem_held_lock_take();
                        *held_locked = 1;
                    }
                    if (readlookup2[pg] != (uintptr_t) LOOKUP_INV) {
                        readlookup2_clear(pg);
                        readlookup_flags[pg] = 0;
                    }
                    if ((writelookup2[pg] != (uintptr_t) LOOKUP_INV) || (page_lookup[pg] != NULL)) {
                        writelookup2_clear(pg);
                        page_lookup[pg] = NULL;
                    }
                    if (mem_page_is_tracked(old >> 12))
                        any_code_inval = 1;
                }
            }
        }
        for (uint32_t i = outer; i < (outer + 64u); i += 16u) {
            _mm_store_si128((__m128i *) &shd[i + 0u], _mm_loadu_si128((const __m128i *) &pt[i + 0u]));
            _mm_store_si128((__m128i *) &shd[i + 4u], _mm_loadu_si128((const __m128i *) &pt[i + 4u]));
            _mm_store_si128((__m128i *) &shd[i + 8u], _mm_loadu_si128((const __m128i *) &pt[i + 8u]));
            _mm_store_si128((__m128i *) &shd[i + 12u], _mm_loadu_si128((const __m128i *) &pt[i + 12u]));
        }
    }
    return any_code_inval;
}

/* Shadowed PDE became not-present (e.g. context switch out of user process):
   invalidate every previously present PTE in O(1) and zero `shd` without
   scanning the 32,768-entry readlookup/writelookup arrays. */
static int
mem_cr3_clear_pt_sse2(uint32_t pidx, uint32_t *shd, int *held_locked)
{
    const __m128i zero           = _mm_setzero_si128();
    int           any_code_inval = 0;

    for (uint32_t outer = 0; outer < 1024u; outer += 64u) {
        __m128i acc = _mm_setzero_si128();

        for (uint32_t i = outer; i < (outer + 64u); i += 16u) {
            const __m128i s0 = _mm_load_si128((const __m128i *) &shd[i + 0u]);
            const __m128i s1 = _mm_load_si128((const __m128i *) &shd[i + 4u]);
            const __m128i s2 = _mm_load_si128((const __m128i *) &shd[i + 8u]);
            const __m128i s3 = _mm_load_si128((const __m128i *) &shd[i + 12u]);
            acc              = _mm_or_si128(acc, _mm_or_si128(_mm_or_si128(s0, s1), _mm_or_si128(s2, s3)));
        }
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(acc, zero)) != 0xffff) {
            for (uint32_t j = outer; j < (outer + 64u); j++) {
                const uint32_t old = shd[j];
                if (old & 0x01u) {
                    const uint32_t pg = (pidx << 10) | j;

                    if (!*held_locked) {
                        mem_held_lock_take();
                        *held_locked = 1;
                    }
                    if (readlookup2[pg] != (uintptr_t) LOOKUP_INV) {
                        readlookup2_clear(pg);
                        readlookup_flags[pg] = 0;
                    }
                    if ((writelookup2[pg] != (uintptr_t) LOOKUP_INV) || (page_lookup[pg] != NULL)) {
                        writelookup2_clear(pg);
                        page_lookup[pg] = NULL;
                    }
                    if (mem_page_is_tracked(old >> 12))
                        any_code_inval = 1;
                }
                shd[j] = 0u;
            }
        }
    }
    return any_code_inval;
}

/* Clear all cached TLB entries belonging to a single 4 MB PDE `pidx` directly
   in O(1024) (~0.3 us), avoiding a 131,072-entry readlookup/writelookup scan
   when a single PDE is first shadowed or invalidated by mem_cr3_shadow_note_insert. */
static void
mem_cr3_clear_pidx_direct(uint32_t pidx, int clear_r, int clear_w, int *held_locked)
{
    const uint32_t base = pidx << 10;

    if (!*held_locked) {
        mem_held_lock_take();
        *held_locked = 1;
    }
    if (clear_r) {
        memset(&readlookup2[base], 0xff, 1024u * sizeof(readlookup2[0]));
#ifdef LOOKUP_HI_FIRST
        if (lookup_hi_used)
            memset(&readlookup2_hi[base], 0xff, 1024u * sizeof(readlookup2_hi[0]));
#endif
        memset(&readlookup_flags[base], 0, 1024u * sizeof(readlookup_flags[0]));
    }
    if (clear_w) {
        memset(&writelookup2[base], 0xff, 1024u * sizeof(writelookup2[0]));
#ifdef LOOKUP_HI_FIRST
        if (lookup_hi_used)
            memset(&writelookup2_hi[base], 0xff, 1024u * sizeof(writelookup2_hi[0]));
#endif
        memset(&page_lookup[base], 0, 1024u * sizeof(page_lookup[0]));
    }
}

static __inline void
mem_cr3_decode_pde(uint32_t idx, uint32_t pde, int pse_on)
{
    uint8_t         fl = 0u;
    const uint32_t *pt = mem_cr3_zero_pt;

    if ((pde & 0x81u) == 0x01u) {
        const uint32_t ptp = pde & ~0xfffu;
        uint8_t       *b   = mem_exec_ptr_fast(ptp);

        if (b != NULL) {
            pt = (const uint32_t *) (b + (ptp & (MEM_GRANULARITY_SIZE - 1)));
            fl = 0x01u;
            if (!(pde & 0x04u))
                fl |= 0x10u;
            if (pde & 0x20u) {
                fl |= 0x02u;
                if (pde & 0x04u)
                    fl |= 0x04u;
                if (pde & 0x02u)
                    fl |= 0x08u;
            }
        }
    } else if (pse_on && ((pde & 0x81u) == 0x81u)
               && !((cpu_features & CPU_FEATURE_PSE36) && (pde & 0x1e000u))) {
        fl = 0x81u;
        if (!(pde & 0x04u))
            fl |= 0x10u;
        if (pde & 0x20u) {
            fl |= 0x02u;
            if (pde & 0x04u)
                fl |= 0x04u;
            if (pde & 0x02u)
                fl |= 0x08u;
            if (pde & 0x40u)
                fl |= 0x40u;
        }
    }
    mem_cr3_pt[idx] = pt;
    mem_cr3_fl[idx] = fl;
}

static int
mem_cr3_pde_prepare(int *out_pde_changed, int *out_any_pde_changed)
{
    const uint32_t pd_phys = cr3 & ~0xfffu;
    uint8_t       *pd_base = mem_exec_ptr_fast(pd_phys);
    const int      pse_on  = !!(cr4 & CR4_PSE);

    *out_pde_changed     = 1;
    *out_any_pde_changed = 1;
    if (UNLIKELY(pd_base == NULL)) {
        mem_cr3_cache_ready = 0;
        return 0;
    }

    const uint32_t *const pd = (const uint32_t *) (pd_base + (pd_phys & (MEM_GRANULARITY_SIZE - 1)));
    if (UNLIKELY(!mem_cr3_cache_ready || (mem_exec_gen != mem_cr3_prev_exec_gen) || (pse_on != mem_cr3_prev_pse))) {
        for (uint32_t i = 0; i < 1024u; i++) {
            const uint32_t pde = pd[i];

            mem_cr3_prev_pd[i] = pde;
            mem_cr3_decode_pde(i, pde, pse_on);
        }
        mem_cr3_prev_exec_gen = mem_exec_gen;
        mem_cr3_prev_pse      = pse_on;
        mem_cr3_cache_ready   = 1;
        return 1;
    }

    /* SSE2 16-byte diff of pd[0..1023] against mem_cr3_prev_pd[0..1023]:
       256 compares (~60 ns) when CR3 or shared PDEs are unchanged. */
    int changed     = 0;
    int any_changed = 0;
    for (uint32_t i = 0; i < 1024u; i += 4u) {
        const __m128i cur     = _mm_loadu_si128((const __m128i *) &pd[i]);
        const __m128i prev    = _mm_load_si128((const __m128i *) &mem_cr3_prev_pd[i]);
        const int     eq_mask = _mm_movemask_epi8(_mm_cmpeq_epi32(cur, prev));

        if (UNLIKELY(eq_mask != 0xffff)) {
            const uint64_t xbits = (codegen_xpage_pidx_mask[i >> 6] >> (i & 63u)) & 0xfu;

            for (uint32_t lane = 0; lane < 4u; lane++) {
                if (!((eq_mask >> (lane * 4u)) & 1)) {
                    const uint32_t old_pde = mem_cr3_prev_pd[i + lane];
                    const uint32_t new_pde = pd[i + lane];

                    mem_cr3_prev_pd[i + lane] = new_pde;
                    mem_cr3_decode_pde(i + lane, new_pde, pse_on);
                    if ((old_pde ^ new_pde) & 0xfffff0a7u)
                        any_changed = 1;
                    if ((xbits >> lane) & 1u)
                        changed = 1;
                }
            }
        }
    }
    *out_pde_changed     = changed;
    *out_any_pde_changed = any_changed;
    return 1;
}

static int
flushmmucache_cr3_revalidate(void)
{
    if (UNLIKELY((readl_used[0] > MEM_LOOKUP_SIZE) || (writel_used > MEM_LOOKUP_SIZE))) {
        flush_read_lookup_body(0);
        flush_write_lookup();
        return 1;
    }

    mem_ap_clear();
    mmu_walk_page      = 0xffffffff;
    mmu_walk_prev_page = 0xffffffff;
    if (is_cpu_thread) {
        mmut_hit_r  = (uintptr_t) LOOKUP_INV;
        mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
        mmut_hit_w  = (uintptr_t) LOOKUP_INV;
    }

    const int      wp_on          = ((is486 || isibm486) && (cr0 & WP_FLAG));
    const int      pse_on         = !!(cr4 & CR4_PSE);
    int            cr3_read_inval = (readl_used[1] > 0);
    int            xpage_dirty    = 0;
    int            held_locked    = 0;
    int            full_reset     = 0;

    if (UNLIKELY(!mem_cr3_shadow_ready || (mem_exec_gen != mem_cr3_shadow_exec_gen)
                 || (mem_full_flush_gen != mem_cr3_shadow_flush_gen)
                 || (wp_on != mem_cr3_shadow_wp) || (pse_on != mem_cr3_shadow_pse))) {
#ifdef MEM_CR3_HAVE_AVX2_DISPATCH
        if (UNLIKELY(mem_cr3_has_avx2 < 0))
            mem_cr3_has_avx2 = __builtin_cpu_supports("avx2") ? 1 : 0;
#endif
        memset(mem_cr3_pidx_to_slot, 0xff, sizeof(mem_cr3_pidx_to_slot));
        memset(mem_cr3_shadow_pse_pde, 0, sizeof(mem_cr3_shadow_pse_pde));
        memset(mem_cr3_np_pidx_mask, 0, sizeof(mem_cr3_np_pidx_mask));
        memset(mem_mmio_prev_pde, 0xff, sizeof(mem_mmio_prev_pde));
        mem_mmio_prev_re         = 0u;
        mem_mmio_prev_we         = 0u;
        mem_pt_watch_mark_all_dirty();
        mem_cr3_shadow_used      = 0u;
        mem_cr3_shadow_exec_gen  = mem_exec_gen;
        mem_cr3_shadow_flush_gen = mem_full_flush_gen;
        mem_cr3_shadow_wp        = wp_on;
        mem_cr3_shadow_pse       = pse_on;
        mem_cr3_shadow_ready     = 1;
        cr3_read_inval          = 1;
        xpage_dirty             = 1;
        full_reset              = 1;
    }

    /* Check ONLY active PDEs (typically 15-40 of 1024) via collision-free shadow
       PT pool, per-PTE SSE2/AVX2 diff, and O(1) 4 MB PSE PDE compare. */
    uint64_t unchanged_pidx[16];
    uint32_t arm_pfns[2048];
    uint32_t arm_cnt             = 0u;
    int      all_read_unchanged  = 1;
    int      all_write_unchanged = (writelookup_tracked_num <= MEM_WRITELOOKUP_TRACKED_MAX);

    for (uint32_t w = 0; w < 16u; w++) {
        const uint64_t rmask  = mem_read_pidx_mask[w];
        const uint64_t wmask  = mem_write_pidx_mask[w];
        const uint64_t xmask  = codegen_xpage_pidx_mask[w];
        uint64_t       active = rmask | wmask | xmask;
        uint64_t       unch   = 0u;

        while (active) {
            const uint32_t bit  = (uint32_t) __builtin_ctzll(active);
            const uint32_t pidx = (w << 6) | bit;
            const uint64_t bbit = 1ull << bit;

            active &= active - 1u;
            if (UNLIKELY((mem_cr3_fl[pidx] & 0x82u) == 0x82u)) {
                /* 4 MB PSE large page: entire 4 MB mapping is defined by one PDE word. */
                const uint32_t pde     = mem_cr3_prev_pd[pidx];
                const uint32_t old_pse = mem_cr3_shadow_pse_pde[pidx];
                const uint32_t s       = mem_cr3_pidx_to_slot[pidx];

                mem_cr3_np_pidx_mask[w] &= ~bbit;
                if (UNLIKELY(s != 0xffffu))
                    mem_cr3_shadow_pde[s] = 0xffffffffu;
                if (LIKELY((old_pse == pde)
                           || (((old_pse & 0x81u) == 0x81u) && (((old_pse ^ pde) & ~0x60u) == 0u)
                               && ((old_pse & ~pde) == 0u)))) {
                    mem_cr3_shadow_pse_pde[pidx] = pde;
                    unch |= bbit;
                } else {
                    mem_cr3_shadow_pse_pde[pidx] = pde;
                    if (!full_reset) {
                        const int clear_r = (rmask & bbit) != 0u;
                        const int clear_w = (wmask & bbit) != 0u;

                        if (clear_r || clear_w) {
                            mem_cr3_clear_pidx_direct(pidx, clear_r, clear_w, &held_locked);
                            mem_read_pidx_mask[w] &= ~bbit;
                            mem_write_pidx_mask[w] &= ~bbit;
                        }
                        unch |= bbit;
                    }
                    if (rmask & bbit)
                        cr3_read_inval = 1;
                    if (xmask & bbit)
                        xpage_dirty = 1;
                }
            } else if (mem_cr3_fl[pidx] & 0x02u) {
                const uint32_t        pde = mem_cr3_prev_pd[pidx];
                const uint32_t *const pt  = mem_cr3_pt[pidx];
                uint32_t              s   = mem_cr3_pidx_to_slot[pidx];

                mem_cr3_np_pidx_mask[w] &= ~bbit;
                if (UNLIKELY(mem_cr3_shadow_pse_pde[pidx] != 0u)) {
                    mem_cr3_shadow_pse_pde[pidx] = 0u;
                    mem_pse_pidx_mask[w] &= ~bbit;
                    if (s != 0xffffu)
                        mem_cr3_shadow_pde[s] = 0xffffffffu;
                }
                if (LIKELY((s != 0xffffu) && (mem_cr3_shadow_pde[s] == pde))) {
                    const uint32_t pt_pfn = pde >> 12;
                    if (UNLIKELY(!mem_pt_is_watched(pt_pfn) || mem_pt_is_dirty(pt_pfn))) {
                        if (UNLIKELY(mem_cr3_diff_pt_sse2(pidx, pt, mem_cr3_shadow_pt[s], &held_locked))) {
                            if (rmask & bbit)
                                cr3_read_inval = 1;
                            if (xmask & bbit)
                                xpage_dirty = 1;
                        }
                        arm_pfns[arm_cnt++] = pt_pfn;
                    }
                    unch |= bbit;
                } else if ((s != 0xffffu) && (mem_cr3_shadow_pde[s] != 0xffffffffu) && (mem_cr3_shadow_pde[s] != 0u)) {
                    /* Context-switch PDE swap on a shadowed PDE: diff or replace
                       directly against the old shadow PT without a 32K TLB scan. */
                    if ((rmask | wmask) & bbit) {
                        const uint32_t old_pde = mem_cr3_shadow_pde[s];

                        if (LIKELY((old_pde & 0x27u) == (pde & 0x27u))) {
                            if (mem_cr3_diff_pt_sse2(pidx, pt, mem_cr3_shadow_pt[s], &held_locked)) {
                                if (rmask & bbit)
                                    cr3_read_inval = 1;
                            }
                        } else {
                            if (mem_cr3_replace_pt_sse2(pidx, pt, mem_cr3_shadow_pt[s], &held_locked)) {
                                if (rmask & bbit)
                                    cr3_read_inval = 1;
                            }
                        }
                    } else {
                        memcpy(mem_cr3_shadow_pt[s], pt, 4096);
                    }
                    if (xmask & bbit)
                        xpage_dirty = 1;
                    mem_cr3_shadow_pde[s] = pde;
                    arm_pfns[arm_cnt++]   = pde >> 12;
                    unch |= bbit;
                } else {
                    if (s == 0xffffu) {
                        if (mem_cr3_shadow_used < MEM_CR3_SHADOW_SLOTS) {
                            s = mem_cr3_shadow_used++;
                        } else {
                            /* Reclaim any dead/stale slot first before evicting a live PDE. */
                            uint32_t found = 0xffffffffu;
                            for (uint32_t i = 0; i < MEM_CR3_SHADOW_SLOTS; i++) {
                                const uint32_t spde = mem_cr3_shadow_pde[i];
                                if ((spde == 0u) || (spde == 0xffffffffu)
                                    || (mem_cr3_prev_pd[mem_cr3_slot_pidx[i]] != spde)) {
                                    found = i;
                                    break;
                                }
                            }
                            s = (found != 0xffffffffu) ? found : ((pidx ^ (pidx >> 8)) & MEM_CR3_SHADOW_MASK);
                            mem_cr3_pidx_to_slot[mem_cr3_slot_pidx[s]] = 0xffffu;
                        }
                        mem_cr3_pidx_to_slot[pidx] = (uint16_t) s;
                        mem_cr3_slot_pidx[s]       = (uint16_t) pidx;
                    }
                    mem_cr3_shadow_pde[s] = pde;
                    memcpy(mem_cr3_shadow_pt[s], pt, 4096);
                    arm_pfns[arm_cnt++] = pde >> 12;
                    if (!full_reset) {
                        const int clear_r = (rmask & bbit) != 0u;
                        const int clear_w = (wmask & bbit) != 0u;

                        if (clear_r || clear_w) {
                            mem_cr3_clear_pidx_direct(pidx, clear_r, clear_w, &held_locked);
                            mem_read_pidx_mask[w] &= ~bbit;
                            mem_write_pidx_mask[w] &= ~bbit;
                        }
                        unch |= bbit;
                    }
                    if (rmask & bbit)
                        cr3_read_inval = 1;
                    if (xmask & bbit)
                        xpage_dirty = 1;
                }
            } else {
                const int clear_r = (rmask & bbit) != 0u;
                const int clear_w = (wmask & bbit) != 0u;
                const int is_np   = !(mem_cr3_prev_pd[pidx] & 0x01u);

                if (UNLIKELY(mem_cr3_shadow_pse_pde[pidx] != 0u)) {
                    mem_cr3_shadow_pse_pde[pidx] = 0u;
                    mem_pse_pidx_mask[w] &= ~bbit;
                }
                if (LIKELY(is_np && ((mem_cr3_np_pidx_mask[w] & bbit) != 0u) && !clear_r && !clear_w)) {
                    unch |= bbit;
                    continue;
                }

                const uint32_t s = mem_cr3_pidx_to_slot[pidx];
                if ((s != 0xffffu) && (mem_cr3_shadow_pde[s] != 0xffffffffu) && (mem_cr3_shadow_pde[s] != 0u)) {
                    if (clear_r || clear_w) {
                        if (mem_cr3_clear_pt_sse2(pidx, mem_cr3_shadow_pt[s], &held_locked)) {
                            if (clear_r)
                                cr3_read_inval = 1;
                        }
                    }
                    if (xmask & bbit)
                        xpage_dirty = 1;
                    mem_cr3_shadow_pde[s] = is_np ? 0u : 0xffffffffu;
                    mem_read_pidx_mask[w] &= ~bbit;
                    mem_write_pidx_mask[w] &= ~bbit;
                    unch |= bbit;
                } else {
                    if (s != 0xffffu)
                        mem_cr3_shadow_pde[s] = is_np ? 0u : 0xffffffffu;
                    if (!full_reset) {
                        if (clear_r || clear_w) {
                            mem_cr3_clear_pidx_direct(pidx, clear_r, clear_w, &held_locked);
                            mem_read_pidx_mask[w] &= ~bbit;
                            mem_write_pidx_mask[w] &= ~bbit;
                        }
                        unch |= bbit;
                    }
                    if (clear_r)
                        cr3_read_inval = 1;
                    if (xmask & bbit)
                        xpage_dirty = 1;
                }
                if (is_np)
                    mem_cr3_np_pidx_mask[w] |= bbit;
                else
                    mem_cr3_np_pidx_mask[w] &= ~bbit;
            }
        }
        unchanged_pidx[w] = unch;
        if (rmask & ~unch)
            all_read_unchanged = 0;
        if (mem_write_pidx_mask[w] & ~unch)
            all_write_unchanged = 0;
    }

    /* Check whether all active MMIO/LFB read/write PDEs are unchanged and
       their watched page tables are clean BEFORE arm_pfns clears dirty bits.
       In Win98SE 3D workloads, Radeon LFB/VRAM populates hundreds of MMIO
       slots inside steady kernel PDEs; skipping the 1024-slot scatter scan on
       every CR3 switch eliminates the #1 C hotspot. */
    const uint64_t re           = atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed);
    const uint64_t we           = atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed);
    int            mmio_r_clean = (!full_reset && (re == mem_mmio_prev_re));
    int            mmio_w_clean = (!full_reset && (we == mem_mmio_prev_we));
    if (mmio_r_clean || mmio_w_clean) {
        for (uint32_t w = 0; w < 16u; w++) {
            uint64_t mm = (mmio_r_clean ? mem_mmio_r_pidx_mask[w] : 0u)
                        | (mmio_w_clean ? mem_mmio_w_pidx_mask[w] : 0u);
            while (mm) {
                const uint32_t bit  = (uint32_t) __builtin_ctzll(mm);
                const uint32_t pidx = (w << 6) | bit;
                const uint64_t bbit = 1ull << bit;

                mm &= mm - 1u;
                const uint32_t pde   = mem_cr3_prev_pd[pidx];
                const uint8_t  fl    = mem_cr3_fl[pidx];
                const int      match = (fl & 0x02u) && (pde == mem_mmio_prev_pde[pidx])
                                       && ((fl & 0x80u) || (mem_pt_is_watched(pde >> 12) && !mem_pt_is_dirty(pde >> 12)));
                if (!match) {
                    if (mem_mmio_r_pidx_mask[w] & bbit)
                        mmio_r_clean = 0;
                    if (mem_mmio_w_pidx_mask[w] & bbit)
                        mmio_w_clean = 0;
                    if (!mmio_r_clean && !mmio_w_clean)
                        break;
                }
            }
            if (!mmio_r_clean && !mmio_w_clean)
                break;
        }
    }

    if (!mmio_r_clean) {
        memset(mem_mmio_r_pidx_mask, 0, sizeof(mem_mmio_r_pidx_mask));
        for (uint32_t w = 0; w < (MEM_MMIO_ENTRIES / 64u); w++) {
            uint64_t bits = mem_mmio_r_present[w];
            uint64_t keep = bits;

            while (bits) {
                const uint32_t            bit  = (uint32_t) __builtin_ctzll(bits);
                const uint32_t            slot = (w << 6) | bit;
                mem_mmio_r_entry_t *const mr   = &mem_mmio_r[slot];
                const uint32_t            tag  = mr->tag;
                const uint32_t            pg   = tag & 0xfffffu;
                const uint32_t            pidx = pg >> 10;
                const uint32_t            r3   = mr->ring3_ok;
                int                       ok   = 0;

                bits &= bits - 1u;
                if ((tag & MEM_MMIO_VALID) && (mr->epoch == re) && (mem_cr3_fl[pidx] & (2u << r3))) {
                    if (UNLIKELY(mem_cr3_fl[pidx] & 0x80u)) {
                        const uint32_t pse_pa = (mem_cr3_prev_pd[pidx] & ~0x3fffffu) | ((pg & 0x3ffu) << 12);
                        if (pse_pa == (mr->phys_base & ~0xfffu))
                            ok = 1;
                    } else {
                        const uint32_t pte  = mem_cr3_pt[pidx][pg & 0x3ffu];
                        const uint32_t need = 0x21u | (r3 << 2);

                        if ((((pte ^ mr->phys_base) & ~0xfffu) | (~pte & need)) == 0u)
                            ok = 1;
                    }
                }
                if (!ok) {
                    mr->tag = 0;
                    keep &= ~(1ull << bit);
                } else {
                    mem_mmio_r_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
                }
            }
            mem_mmio_r_present[w] = keep;
        }
        mem_mmio_prev_re = re;
    }

    if (!mmio_w_clean) {
        const uint8_t  w_fl[2]  = { (uint8_t) (wp_on ? 0x08u : 0x02u), 0x0cu };
        const uint32_t w_pte[2] = { wp_on ? 0x63u : 0x61u, 0x67u };

        memset(mem_mmio_w_pidx_mask, 0, sizeof(mem_mmio_w_pidx_mask));
        for (uint32_t w = 0; w < (MEM_MMIO_ENTRIES / 64u); w++) {
            uint64_t bits = mem_mmio_w_present[w];
            uint64_t keep = bits;

            while (bits) {
                const uint32_t            bit  = (uint32_t) __builtin_ctzll(bits);
                const uint32_t            slot = (w << 6) | bit;
                mem_mmio_w_entry_t *const mw   = &mem_mmio_w[slot];
                const uint32_t            tag  = mw->tag;
                const uint32_t            pg   = tag & 0xfffffu;
                const uint32_t            pidx = pg >> 10;
                const uint32_t            r3   = mw->ring3_ok;
                int                       ok   = 0;

                bits &= bits - 1u;
                if ((tag & MEM_MMIO_VALID) && (mw->epoch == we) && ((mem_cr3_fl[pidx] & w_fl[r3]) == w_fl[r3])) {
                    if (UNLIKELY(mem_cr3_fl[pidx] & 0x80u)) {
                        const uint32_t pse_pa = (mem_cr3_prev_pd[pidx] & ~0x3fffffu) | ((pg & 0x3ffu) << 12);
                        if ((mem_cr3_fl[pidx] & 0x40u) && (pse_pa == (mw->phys_base & ~0xfffu)))
                            ok = 1;
                    } else {
                        const uint32_t pte = mem_cr3_pt[pidx][pg & 0x3ffu];

                        if ((((pte ^ mw->phys_base) & ~0xfffu) | (~pte & w_pte[r3])) == 0u)
                            ok = 1;
                    }
                }
                if (!ok) {
                    mw->tag = 0;
                    keep &= ~(1ull << bit);
                } else {
                    mem_mmio_w_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
                }
            }
            mem_mmio_w_present[w] = keep;
        }
        mem_mmio_prev_we = we;
    }

    if (!mmio_r_clean || !mmio_w_clean) {
        for (uint32_t w = 0; w < 16u; w++) {
            uint64_t mm = mem_mmio_r_pidx_mask[w] | mem_mmio_w_pidx_mask[w];
            while (mm) {
                const uint32_t bit  = (uint32_t) __builtin_ctzll(mm);
                const uint32_t pidx = (w << 6) | bit;

                mm &= mm - 1u;
                if (mem_cr3_fl[pidx] & 0x02u) {
                    const uint32_t pde      = mem_cr3_prev_pd[pidx];
                    mem_mmio_prev_pde[pidx] = pde;
                    if (!(mem_cr3_fl[pidx] & 0x80u) && (arm_cnt < 2048u))
                        arm_pfns[arm_cnt++] = pde >> 12;
                } else {
                    mem_mmio_prev_pde[pidx] = 0xffffffffu;
                }
            }
        }
    }

    if (UNLIKELY(arm_cnt > 0u))
        mem_pt_watch_arm_batch(arm_pfns, arm_cnt);
    mem_cr3_shadow_epoch_bump();

    if (cr3_read_inval)
        codegen_ras_flush();

    if (LIKELY(all_write_unchanged) && (writelookup_tracked_num > 0u)) {
        if (!held_locked) {
            mem_held_lock_take();
            held_locked = 1;
        }
        for (uint32_t i = 0; i < writelookup_tracked_num; i++) {
            const uint32_t c = writelookup_tracked[i];

            if ((c < (uint32_t) writel_used) && (writelookup[c] != (int) 0xffffffff)
                && (writelookup_meta[c] & MEM_META_TRACKED)) {
                const int pg = writelookup[c];

                page_lookup[pg] = NULL;
                writelookup2_clear(pg);
                writelookup[c]      = 0xffffffff;
                writelookup_meta[c] = 0u;
            }
        }
        writelookup_tracked_num = 0u;
        writelookup_has_tracked = 0;
    }

    if (UNLIKELY(readl_used[1] > 0)) {
        if (!held_locked) {
            mem_held_lock_take();
            held_locked = 1;
        }
        for (int c = MEM_LOOKUP_SIZE; c < (MEM_LOOKUP_SIZE + readl_used[1]); c++) {
            const int pg = readlookup[c];
            if (pg != (int) 0xffffffff) {
                readlookup2_clear(pg | 1048576);
                readlookup[c] = 0xffffffff;
            }
        }
        readl_used[1] = 0;
        readlnext[1]  = 0;
    }

    if (LIKELY(all_read_unchanged && all_write_unchanged)) {
        if (held_locked)
            mem_held_lock_drop();
        return xpage_dirty;
    }

    if (!held_locked)
        mem_held_lock_take();

    /* Revalidate active read TLB entries (skipped completely when all active
       read PDEs matched their exact 4 KB shadow PTs). */
    if (!all_read_unchanged) {
        int end = readl_used[0];

        readlookup_ring0_num = 0;
        for (uint32_t w = 0; w < 16u; w++)
            mem_read_pidx_mask[w] &= unchanged_pidx[w];
        for (int c = 0; c < end;) {
#if defined(__GNUC__) || defined(__clang__)
            if (c + 16 < end) {
                const int npg = readlookup[c + 16];
                if (LIKELY(npg != (int) 0xffffffff)) {
                    const uint32_t npidx = (uint32_t) npg >> 10;
                    if (!((unchanged_pidx[npidx >> 6] >> (npidx & 63)) & 1u))
                        __builtin_prefetch(&mem_cr3_pt[npidx][(uint32_t) npg & 0x3ffu], 0, 1);
                }
            }
#endif
            const int pg = readlookup[c];
            if (UNLIKELY(pg == (int) 0xffffffff)) {
                end--;
                readlookup[c]       = readlookup[end];
                readlookup_meta[c]  = readlookup_meta[end];
                readlookup_ring3[c] = readlookup_ring3[end];
                readlookup[end]     = 0xffffffff;
                if (readlookup[c] != (int) 0xffffffff)
                    readlookup_slot[readlookup[c]] = (uint16_t) c;
                continue;
            }
            const uint32_t meta = readlookup_meta[c];
            const uint32_t r3   = meta & 1u;
            const uint32_t pidx = (uint32_t) pg >> 10;

            if (LIKELY(((unchanged_pidx[pidx >> 6] >> (pidx & 63)) & 1u))) {
                if (UNLIKELY(!r3) && (readlookup_ring0_num < MEM_READLOOKUP_SIZE))
                    readlookup_ring0[readlookup_ring0_num++] = (uint32_t) c;
                c++;
                continue;
            }
            if (LIKELY(mem_cr3_fl[pidx] & (2u << r3))) {
                int r_ok = 0;

                if (UNLIKELY(mem_cr3_fl[pidx] & 0x80u)) {
                    const uint32_t pse_pa = (mem_cr3_prev_pd[pidx] & ~0x3fffffu) | (((uint32_t) pg & 0x3ffu) << 12);
                    r_ok                  = (((pse_pa ^ meta) & ~0xfffu) == 0u);
                } else {
                    const uint32_t pte  = mem_cr3_pt[pidx][(uint32_t) pg & 0x3ffu];
                    const uint32_t need = 0x21u | (r3 << 2);
                    r_ok                = ((((pte ^ meta) & ~0xfffu) | (~pte & need)) == 0u);
                }
                if (LIKELY(r_ok)) {
                    mem_read_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
                    if (UNLIKELY(!r3) && (readlookup_ring0_num < MEM_READLOOKUP_SIZE))
                        readlookup_ring0[readlookup_ring0_num++] = (uint32_t) c;
                    c++;
                    continue;
                }
            }
            readlookup2_clear(pg);
            readlookup_flags[pg] = 0;
            end--;
            readlookup[c]       = readlookup[end];
            readlookup_meta[c]  = readlookup_meta[end];
            readlookup_ring3[c] = readlookup_ring3[end];
            readlookup[end]     = 0xffffffff;
            if (readlookup[c] != (int) 0xffffffff)
                readlookup_slot[readlookup[c]] = (uint16_t) c;
        }
        readl_used[0] = end;
        readlnext[0]  = (end < MEM_LOOKUP_SIZE) ? end : 0;
    }

    /* Revalidate active plain untracked RAM write TLB entries (skipped
       completely when all active write PDEs matched their exact 4 KB shadow
       PTs and no tracked write entries exist). */
    if (!all_write_unchanged) {
        const uint8_t  w_fl[2]  = { (uint8_t) (wp_on ? 0x08u : 0x02u), 0x0cu };
        const uint32_t w_pte[2] = { wp_on ? 0x63u : 0x61u, 0x67u };
        int            end      = writel_used;

        writelookup_ring0_num   = 0;
        writelookup_has_tracked = 0;
        writelookup_tracked_num = 0u;
        for (uint32_t w = 0; w < 16u; w++)
            mem_write_pidx_mask[w] &= unchanged_pidx[w];
        for (int c = 0; c < end;) {
#if defined(__GNUC__) || defined(__clang__)
            if (c + 16 < end) {
                const int npg = writelookup[c + 16];
                if (LIKELY(npg != (int) 0xffffffff)) {
                    const uint32_t npidx = (uint32_t) npg >> 10;
                    if (!((unchanged_pidx[npidx >> 6] >> (npidx & 63)) & 1u))
                        __builtin_prefetch(&mem_cr3_pt[npidx][(uint32_t) npg & 0x3ffu], 0, 1);
                }
            }
#endif
            const int pg = writelookup[c];
            if (UNLIKELY(pg == (int) 0xffffffff)) {
                end--;
                writelookup[c]       = writelookup[end];
                writelookup_meta[c]  = writelookup_meta[end];
                writelookup_ring3[c] = writelookup_ring3[end];
                writelookup[end]     = 0xffffffff;
                if (writelookup[c] != (int) 0xffffffff)
                    writelookup_slot[writelookup[c]] = (uint16_t) c;
                continue;
            }
            const uint32_t meta = writelookup_meta[c];
            if (UNLIKELY(meta & MEM_META_TRACKED)) {
                page_lookup[pg] = NULL;
                writelookup2_clear(pg);
                end--;
                writelookup[c]       = writelookup[end];
                writelookup_meta[c]  = writelookup_meta[end];
                writelookup_ring3[c] = writelookup_ring3[end];
                writelookup[end]     = 0xffffffff;
                if (writelookup[c] != (int) 0xffffffff)
                    writelookup_slot[writelookup[c]] = (uint16_t) c;
                continue;
            }
            const uint32_t r3   = meta & 1u;
            const uint32_t pidx = (uint32_t) pg >> 10;

            if (LIKELY(((unchanged_pidx[pidx >> 6] >> (pidx & 63)) & 1u))) {
                if (UNLIKELY(!r3) && (writelookup_ring0_num < MEM_LOOKUP_SIZE))
                    writelookup_ring0[writelookup_ring0_num++] = (uint32_t) c;
                c++;
                continue;
            }
            if (LIKELY((mem_cr3_fl[pidx] & w_fl[r3]) == w_fl[r3])) {
                int w_ok = 0;

                if (UNLIKELY(mem_cr3_fl[pidx] & 0x80u)) {
                    const uint32_t pse_pa = (mem_cr3_prev_pd[pidx] & ~0x3fffffu) | (((uint32_t) pg & 0x3ffu) << 12);
                    w_ok                  = ((mem_cr3_fl[pidx] & 0x40u) && (((pse_pa ^ meta) & ~0xfffu) == 0u));
                } else {
                    const uint32_t pte = mem_cr3_pt[pidx][(uint32_t) pg & 0x3ffu];
                    w_ok               = ((((pte ^ meta) & ~0xfffu) | (~pte & w_pte[r3])) == 0u);
                }
                if (LIKELY(w_ok)) {
                    mem_write_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
                    if (UNLIKELY(!r3) && (writelookup_ring0_num < MEM_LOOKUP_SIZE))
                        writelookup_ring0[writelookup_ring0_num++] = (uint32_t) c;
                    c++;
                    continue;
                }
            }
            writelookup2_clear(pg);
            end--;
            writelookup[c]       = writelookup[end];
            writelookup_meta[c]  = writelookup_meta[end];
            writelookup_ring3[c] = writelookup_ring3[end];
            writelookup[end]     = 0xffffffff;
            if (writelookup[c] != (int) 0xffffffff)
                writelookup_slot[writelookup[c]] = (uint16_t) c;
        }
        writel_used = end;
        writelnext  = (end < MEM_LOOKUP_SIZE) ? end : 0;
    }

    mem_held_lock_drop();
    return xpage_dirty;
}
#endif

void
flushmmucache_cr3(void)
{
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    int       pde_changed     = 1;
    int       any_pde_changed = 1;
    const int can_reval       = ((cr0 >> 31) && !(cr4 & CR4_PAE) && !mem_held_num);
    const int pde_ok          = can_reval ? mem_cr3_pde_prepare(&pde_changed, &any_pde_changed) : 0;
    int       xpage_dirty     = 1;

    if (LIKELY(pde_ok && !cpu_dr_armed && !cpl_override && !mem_a20_reset_line_fetch)) {
        xpage_dirty = flushmmucache_cr3_revalidate();
        mem_fastmem_on_cr3(any_pde_changed);
    } else {
        memset(mem_cr3_np_pidx_mask, 0, sizeof(mem_cr3_np_pidx_mask));
        flush_read_lookup_body(!can_reval);
        flush_write_lookup();
    }
    mmuflush++;

    pccache  = (uint32_t) 0xffffffff;
    pccache2 = (uint8_t *) 0xffffffff;

    codegen_flush();
    if (can_reval) {
        if (LIKELY(pde_ok)) {
            if (UNLIKELY(pde_changed || xpage_dirty || codegen_xpage_new_since_cr3)) {
                codegen_direct_revalidate_xpage(mem_cr3_pt, mem_cr3_fl, mem_cr3_prev_pd);
                codegen_xpage_new_since_cr3 = 0;
            }
        } else {
            codegen_direct_unlink_xpage();
        }
    }
#else
    flushmmucache();
#endif
}

/* The PAE page-directory-pointer table entries, loaded with CR3 and kept
   until CR3 is loaded again (Pentium Pro vol. 3, 3.8). */
uint64_t pae_pdpte[4];

/* A CR3 load with PAE on: #GP(0) for a present entry with reserved bits
   set (answers 1), otherwise the four entries are loaded. */
int
pae_check_load(uint32_t cr3_val)
{
    uint64_t entries[4];

    for (int i = 0; i < 4; i++) {
        entries[i] = rammap64((cr3_val & ~0x1f) + (i << 3));
        if ((entries[i] & 1) && (entries[i] & 0xfffffff0000001e6ULL))
            return 1;
    }
    for (int i = 0; i < 4; i++)
        pae_pdpte[i] = entries[i];
    return 0;
}

void
pae_load_pdptes(void)
{
    for (int i = 0; i < 4; i++)
        pae_pdpte[i] = rammap64((cr3 & ~0x1f) + (i << 3));
}

/* Whether ring 3 may use a lookup entry for virt, needing the bits in need.
   Without paging there is nothing to check. With paging, only a walk of
   this very page tells; any other entry is treated as supervisor only. */
static __inline uint8_t
mmu_ring3_may_use(uint32_t virt, uint32_t need)
{
    return !(cr0 & 0x80000000) || ((mmu_walk_page == (virt >> 12)) && ((mmu_walk_flags & need) == need));
}

/* Raise the page fault for a walk. `present` is the P bit of the entry that
   stopped the walk, as the error code reports a protection fault apart from
   a missing page. The faulting walk is rare, so it stays out of line. */
static __attribute__((noinline, cold)) uint64_t
mmu_walk_fault(uint32_t addr, int rw, uint32_t present)
{
    uint32_t error = present & 1;

    cr2 = addr;
    if (CPL == 3)
        error |= 4;
    if (rw)
        error |= 2;
    cpu_state.abrt = ABRT_PF;
    abrt_error     = error;
    return 0xffffffffffffffffULL;
}

/* Set the accessed/dirty bits of a table entry; an entry that already has
   them is left alone so the walk does not dirty its cache line again. */
static __inline void
mmu_walk_mark32(uint32_t *entry, uint32_t bits)
{
    if ((*entry & bits) != bits)
        *entry |= bits;
}

static __inline void
mmu_walk_mark64(uint64_t *entry, uint64_t bits)
{
    if ((*entry & bits) != bits)
        *entry |= bits;
}

/* Whether the entry flags `f` refuse the access. `user` is a ring 3 access
   without an override, `wp` whether supervisor writes honour read only. */
static __inline int
mmu_walk_denied(uint64_t f, int rw, int user, int wp)
{
    if (user && !(f & 4))
        return 1;
    return rw && !(f & 2) && !(cpl_override & cpl_override_wp_exempt) && (user || wp);
}

static __inline uint64_t
mmutranslatereal_normal(uint32_t addr, int rw)
{
    uint32_t  temp;
    uint32_t  temp2;
    uint32_t  temp3;
    const int user = (CPL == 3) && !cpl_override;
    const int wp   = (is486 || isibm486) && (cr0 & WP_FLAG);

    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    CPUPROF_COUNT(mmu_walks, 1);
    {
        const uint32_t pd_phys = cr3 & ~0xfffu;

        if (UNLIKELY((pd_phys != mem_cr3_pd_phys) || (mem_exec_gen != mem_cr3_pd_gen))) {
            mem_cr3_pd_phys = pd_phys;
            mem_cr3_pd_gen  = mem_exec_gen;
            mem_cr3_pd_ptr  = (uint32_t *) (rammap_backing(pd_phys) + (pd_phys & MEM_GRANULARITY_MASK));
        }
    }
    uint32_t *pde_p = &mem_cr3_pd_ptr[addr >> 22];
    temp = temp2    = *pde_p;
    if (!(temp & 1))
        return mmu_walk_fault(addr, rw, 0);

    if ((temp & 0x80) && (cr4 & CR4_PSE)) {
        /*4MB page*/
        if (mmu_walk_denied(temp, rw, user, wp))
            return mmu_walk_fault(addr, rw, 1);

        mmu_walk_mark32(pde_p, rw ? 0x60u : 0x20u);
        {
            const uint32_t pse_pidx = addr >> 22;
            mem_pse_pidx_mask[pse_pidx >> 6] |= (1ull << (pse_pidx & 63));
        }
        mmu_walk_prev_page  = mmu_walk_page;
        mmu_walk_prev_flags = mmu_walk_flags;
        mmu_walk_prev_frame = mmu_walk_frame;
        mmu_walk_page  = addr >> 12;
        mmu_walk_flags = (temp & 6) | mmu_walk_wp_exempt(rw, temp);

        uint64_t page = temp & ~0x3fffff;
        if (cpu_features & CPU_FEATURE_PSE36)
            page |= (uint64_t) (temp & 0x1e000) << 19;
        mmu_walk_frame = page + (addr & 0x3ff000);
        return page + (addr & 0x3fffff);
    }

    uint32_t *pte_p = &rammap((temp & ~0xfff) + ((addr >> 10) & 0xffc));
    temp            = *pte_p;
    temp3           = temp & temp2;
    if (!(temp & 1))
        return mmu_walk_fault(addr, rw, 0);
    if (mmu_walk_denied(temp3, rw, user, wp))
        return mmu_walk_fault(addr, rw, 1);

    if (!(temp2 & 0x20u)) {
        *pde_p = temp2 | 0x20u;
        mem_pt_mark_dirty_only(cr3 >> 12);
    }
    {
        const uint32_t ad = rw ? 0x60u : 0x20u;
        if ((temp & ad) != ad) {
            *pte_p = temp | ad;
            mem_pt_mark_dirty_only(temp2 >> 12);
        }
    }
    mmu_walk_prev_page  = mmu_walk_page;
    mmu_walk_prev_flags = mmu_walk_flags;
    mmu_walk_prev_frame = mmu_walk_frame;
    mmu_walk_page  = addr >> 12;
    mmu_walk_flags = (temp3 & 6) | mmu_walk_wp_exempt(rw, temp3);
    mmu_walk_frame = temp & ~0xfff;

    return (uint64_t) ((temp & ~0xfff) + (addr & 0xfff));
}

/* Keep the PAE walk out of the common non-PAE translation hot path. */
static __attribute__((noinline)) uint64_t
mmutranslatereal_pae(uint32_t addr, int rw)
{
    uint64_t  temp;
    uint64_t  temp2;
    uint64_t  temp3;
    uint64_t  temp4;
    uint64_t  addr3;
    uint64_t  addr4;
    uint64_t *pde;
    uint64_t *pte;
    const int user = (CPL == 3) && !cpl_override;
    const int wp   = !!(cr0 & WP_FLAG);

    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    temp = temp2 = pae_pdpte[(addr >> 30) & 3] & 0x000000ffffffffffULL;
    if (!(temp & 1))
        return mmu_walk_fault(addr, rw, 0);

    addr3 = (temp & ~0xfffULL) + ((addr >> 18) & 0xff8);
    pde   = &rammap64(addr3);
    temp = temp4 = *pde & 0x000000ffffffffffULL;
    temp3        = temp & temp2;
    if (!(temp & 1))
        return mmu_walk_fault(addr, rw, 0);

    if (temp & 0x80) {
        /*2MB page*/
        if (mmu_walk_denied(temp, rw, user, wp))
            return mmu_walk_fault(addr, rw, 1);

        mmu_walk_mark64(pde, rw ? 0x60 : 0x20);
        mmu_walk_prev_page  = mmu_walk_page;
        mmu_walk_prev_flags = mmu_walk_flags;
        mmu_walk_prev_frame = mmu_walk_frame;
        mmu_walk_page  = addr >> 12;
        mmu_walk_flags = (uint32_t) (temp & 6) | mmu_walk_wp_exempt(rw, temp);
        mmu_walk_frame = ((temp & ~0x1fffffULL) + (addr & 0x1ff000ULL)) & 0x000000ffffffffffULL;

        return ((temp & ~0x1fffffULL) + (addr & 0x1fffffULL)) & 0x000000ffffffffffULL;
    }

    addr4 = (temp & ~0xfffULL) + ((addr >> 9) & 0xff8);
    pte   = &rammap64(addr4);
    temp  = *pte & 0x000000ffffffffffULL;
    temp3 = temp & temp4;
    if (!(temp & 1))
        return mmu_walk_fault(addr, rw, 0);
    if (mmu_walk_denied(temp3, rw, user, wp))
        return mmu_walk_fault(addr, rw, 1);

    mmu_walk_mark64(pde, 0x20);
    mmu_walk_mark64(pte, rw ? 0x60 : 0x20);
    mmu_walk_prev_page  = mmu_walk_page;
    mmu_walk_prev_flags = mmu_walk_flags;
    mmu_walk_prev_frame = mmu_walk_frame;
    mmu_walk_page  = addr >> 12;
    mmu_walk_flags = (uint32_t) (temp3 & 6) | mmu_walk_wp_exempt(rw, temp3);
    mmu_walk_frame = temp & ~0xfffULL;

    return ((temp & ~0xfffULL) + ((uint64_t) (addr & 0xfff))) & 0x000000ffffffffffULL;
}

uint64_t
mmutranslatereal(uint32_t addr, int rw)
{
    /* Fast path to return invalid without any call if an exception has occurred beforehand. */
    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    if (cr4 & CR4_PAE)
        return mmutranslatereal_pae(addr, rw);
    else
        return mmutranslatereal_normal(addr, rw);
}

/* This is needed because the old recompiler calls this to check for page fault. */
uint32_t
mmutranslatereal32(uint32_t addr, int rw)
{
    /* Fast path to return invalid without any call if an exception has occurred beforehand. */
    if (cpu_state.abrt)
        return (uint32_t) 0xffffffffffffffffULL;

    return (uint32_t) mmutranslatereal(addr, rw);
}

static __inline uint64_t
mmutranslate_noabrt_normal(uint32_t addr, int rw)
{
    uint32_t temp;
    uint32_t temp2;
    uint32_t temp3;

    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    CPUPROF_COUNT(mmu_walks, 1);
    const uint32_t addr2 = ((cr3 & ~0xfff) + ((addr >> 20) & 0xffc));
    temp = temp2 = rammap(addr2);

    if (!(temp & 1))
        return 0xffffffffffffffffULL;

    if ((temp & 0x80) && (cr4 & CR4_PSE)) {
        /*4MB page*/
        if (((CPL == 3) && !(temp & 4) && !cpl_override) || (rw && !cpl_override && !(temp & 2) && ((CPL == 3) || (cr0 & WP_FLAG))))
            return 0xffffffffffffffffULL;

        uint64_t page = temp & ~0x3fffff;
        if (cpu_features & CPU_FEATURE_PSE36)
            page |= (uint64_t) (temp & 0x1e000) << 19;
        return page + (addr & 0x3fffff);
    }

    temp  = rammap((temp & ~0xfff) + ((addr >> 10) & 0xffc));
    temp3 = temp & temp2;

    if (!(temp & 1) || ((CPL == 3) && !(temp3 & 4) && !cpl_override) || (rw && !cpl_override && !(temp3 & 2) && ((CPL == 3) || (cr0 & WP_FLAG))))
        return 0xffffffffffffffffULL;

    return (uint64_t) ((temp & ~0xfff) + (addr & 0xfff));
}

static __inline uint64_t
mmutranslate_noabrt_pae(uint32_t addr, int rw)
{
    uint64_t temp;
    uint64_t temp2;
    uint64_t temp3;
    uint64_t temp4;
    uint64_t addr3;
    uint64_t addr4;

    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    temp = temp2 = pae_pdpte[(addr >> 30) & 3] & 0x000000ffffffffffULL;

    if (!(temp & 1))
        return 0xffffffffffffffffULL;

    addr3 = (temp & ~0xfffULL) + ((addr >> 18) & 0xff8);
    temp = temp4 = rammap64(addr3) & 0x000000ffffffffffULL;
    temp3        = temp & temp2;

    if (!(temp & 1))
        return 0xffffffffffffffffULL;

    if (temp & 0x80) {
        /*2MB page*/
        if (((CPL == 3) && !(temp & 4) && !cpl_override) || (rw && !cpl_override && !(temp & 2) && ((CPL == 3) || (cr0 & WP_FLAG))))
            return 0xffffffffffffffffULL;

        return ((temp & ~0x1fffffULL) + (addr & 0x1fffff)) & 0x000000ffffffffffULL;
    }

    addr4 = (temp & ~0xfffULL) + ((addr >> 9) & 0xff8);
    temp  = rammap64(addr4) & 0x000000ffffffffffULL;

    temp3 = temp & temp4;

    if (!(temp & 1) || ((CPL == 3) && !(temp3 & 4) && !cpl_override) || (rw && !cpl_override && !(temp3 & 2) && ((CPL == 3) || (cr0 & WP_FLAG))))
        return 0xffffffffffffffffULL;

    return ((temp & ~0xfffULL) + ((uint64_t) (addr & 0xfff))) & 0x000000ffffffffffULL;
}

uint64_t
mmutranslate_noabrt(uint32_t addr, int rw)
{
    mmu_walk_forget();

    /* Fast path to return invalid without any call if an exception has occurred beforehand. */
    if (cpu_state.abrt)
        return 0xffffffffffffffffULL;

    if (cr4 & CR4_PAE)
        return mmutranslate_noabrt_pae(addr, rw);
    else
        return mmutranslate_noabrt_normal(addr, rw);
}

uint8_t
mem_addr_range_match(uint32_t addr, uint32_t start, uint32_t len)
{
    if (addr < start)
        return 0;
    else if (addr >= (start + len))
        return 0;
    else
        return 1;
}

uint32_t
mem_addr_translate(uint32_t addr, uint32_t chunk_start, uint32_t len)
{
    uint32_t mask = len - 1;

    return chunk_start + (addr & mask);
}

/* For RAM the processor sees at bus address phys but which is stored at
   ram[ram_addr], as addwritelookup_remapped(). */
void
addreadlookup_remapped(uint32_t virt, uint32_t phys, uint32_t ram_addr)
{
    uint32_t large_offset = is_compare ? 1048576 : 0;
    uint32_t small_offset = is_compare ? MEM_LOOKUP_SIZE : 0;
    uint32_t index        = large_offset | (virt >> 12);
    int *    rln          = &(readlnext[is_compare]);
    int      cur_rln      = *rln | (int) small_offset;
    int      held         = -1;
    uintptr_t ptr;

    /* Nothing goes in while a debug register breakpoint is armed, so that
       every access is checked (cpu_dr7_update()). Nothing goes in from a
       device thread either: its physical reads have no linear address,
       mem_logical_addr then holds the CPU thread's current one, and the
       table is the CPU thread's alone. */
    if (!is_cpu_thread || (virt == 0xffffffff) || cpu_dr_armed)
        return;

    if (GDBSTUB_WATCHED(virt))
        return;

    if (readlookup2[index] != (uintptr_t) LOOKUP_INV)
        return;

    /* Held: the page is in already. An access that is not one of those the
       entry is held for has passed its own walk and lets it into the table. */
    if (mem_held_num)
        held = readlookup_held_at(index);
    if (held >= 0) {
        if (!cpl_override || (CPL != 3))
            mem_held_promote_read(held);
        return;
    }

    if (readlookup[cur_rln] != (int) 0xffffffff) {
        /* An entry a string instruction saved for this page goes with it
           (386_common.h). */
        const int old_pg = readlookup[cur_rln];
        if (large_offset || (readlookup_slot[old_pg] == (uint16_t) cur_rln)) {
            if (is_cpu_thread && ((uint32_t) old_pg == (is_compare ? mmut_hit_r2_page : mmut_hit_r_page)))
                *(is_compare ? &mmut_hit_r2 : &mmut_hit_r) = (uintptr_t) LOOKUP_INV;
            readlookup2_clear(large_offset | old_pg);
            codegen_link_epoch_move_cpu();
            if (!large_offset)
                readlookup_flags[old_pg] = 0;
            if (mem_held_num)
                readlookup_held[large_offset | old_pg] = 0;
        }
    }

    /* Held when the page's own walk says ring 3 may not read it; the bit
       below, from the last walk alone, stays what it was. */
    ptr = (uintptr_t) &ram[(uintptr_t) (ram_addr & ~0xFFF) - (uintptr_t) (virt & ~0xfff)];
    if (!large_offset) {
        if ((phys ^ ram_addr) & ~0xfff)
            readlookup_flags[index] = READLOOKUP_MOVED;
        else if ((cr0 >> 31) && (mmu_walk_frame_of(virt) == (uint64_t) ((ptr + (virt & ~0xfff)) - (uintptr_t) ram)))
            readlookup_flags[index] = READLOOKUP_FETCH;
        else
            readlookup_flags[index] = 0;
    }
    if (cpl_override && (CPL == 3) && mmu_walk_denies(virt, 4)) {
        readlookup_held_ptr[cur_rln]  = ptr;
        readlookup_held[index]        = cur_rln + 1;
        readlookup_held_slot[cur_rln] = 1;
        if (mem_held_num < INT_MAX)
            mem_held_num++;
        mem_held_listed(cur_rln);
    } else {
        readlookup2_set(index, ptr);
        if (mem_held_num)
            readlookup_held_slot[cur_rln] = 0;
    }

    readlookup[cur_rln]       = virt >> 12;
    readlookup_ring3[cur_rln] = mmu_ring3_may_use(virt, 4);
    if (!large_offset) {
        const uint32_t pg   = virt >> 12;
        const uint32_t pidx = pg >> 10;

        readlookup_slot[pg]      = (uint16_t) cur_rln;
        readlookup_meta[cur_rln] = (phys & ~0xfffu) | (uint32_t) readlookup_ring3[cur_rln];
        mem_read_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        mem_cr3_shadow_note_insert(pg, phys, 0x21u | ((uint32_t) readlookup_ring3[cur_rln] << 2));
#endif
    }
    if (!readlookup_ring3[cur_rln] && (readlookup_ring0_num <= MEM_READLOOKUP_SIZE)) {
        if (readlookup_ring0_num < MEM_READLOOKUP_SIZE)
            readlookup_ring0[readlookup_ring0_num] = cur_rln;
        readlookup_ring0_num++;
    }
    *rln                = (*rln + 1) & (cachesize - 1);
    if (readl_used[is_compare] < cachesize)
        readl_used[is_compare]++;

    cycles -= 9;
}

/* Inlined fast path for addreadlookup() so readmem*l can overlap the guest
   RAM load (often an L3/DRAM miss on first touch) with TLB insertion. */
static __inline void
addreadlookup_fast(uint32_t virt, uint32_t phys)
{
    if (LIKELY(!is_compare && !cpu_dr_armed && !mem_held_num && !cpl_override && (virt != 0xffffffffu))) {
#ifdef USE_GDBSTUB
        if (UNLIKELY(GDBSTUB_WATCHED(virt)))
            return;
#endif
        const uint32_t index = virt >> 12;
        if (UNLIKELY(readlookup2[index] != (uintptr_t) LOOKUP_INV))
            return;
        const uint32_t prev_s = readlookup_slot[index];
        int            cur_rln;
        int            reused = 0;
        if ((prev_s < (uint32_t) readl_used[0]) && (readlookup[prev_s] == (int) index)) {
            cur_rln = (int) prev_s;
            reused  = 1;
        } else {
            cur_rln          = readlnext[0];
            const int old_pg = readlookup[cur_rln];
            if (UNLIKELY(old_pg != (int) 0xffffffff) && (readlookup_slot[old_pg] == (uint16_t) cur_rln)) {
                if (is_cpu_thread && ((uint32_t) old_pg == mmut_hit_r_page))
                    mmut_hit_r = (uintptr_t) LOOKUP_INV;
                readlookup2_clear(old_pg);
                codegen_link_epoch_move_cpu();
                readlookup_flags[old_pg] = 0;
            }
            readlookup_slot[index] = (uint16_t) cur_rln;
        }
        const uintptr_t ptr = (uintptr_t) &ram[(uintptr_t) (phys & ~0xFFF) - (uintptr_t) (virt & ~0xfff)];
        readlookup_flags[index]   = ((cr0 >> 31) && (mmu_walk_frame_of(virt) == (uint64_t) (phys & ~0xfffu))) ? READLOOKUP_FETCH : 0;
        readlookup2_set(index, ptr);
        readlookup[cur_rln]       = (int) index;
        const int r3              = mmu_ring3_may_use(virt, 4);
        readlookup_ring3[cur_rln] = r3;
        readlookup_meta[cur_rln]  = (phys & ~0xfffu) | (uint32_t) r3;
        mem_read_pidx_mask[index >> 16] |= (1ull << ((index >> 10) & 63));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        mem_cr3_shadow_note_insert(index, phys, 0x21u | ((uint32_t) r3 << 2));
#endif
        if (UNLIKELY(!r3) && (readlookup_ring0_num <= MEM_READLOOKUP_SIZE)) {
            if (readlookup_ring0_num < MEM_READLOOKUP_SIZE)
                readlookup_ring0[readlookup_ring0_num] = cur_rln;
            readlookup_ring0_num++;
        }
        if (LIKELY(!reused)) {
            readlnext[0] = (cur_rln + 1) & (MEM_LOOKUP_SIZE - 1);
            if (UNLIKELY(readl_used[0] < MEM_LOOKUP_SIZE))
                readl_used[0]++;
        }
        cycles -= 9;
        return;
    }
    addreadlookup(virt, phys);
}

/* Inlined fast path for addwritelookup() on normal untracked RAM pages:
   skips the out-of-line addwritelookup_remapped() call and duplicate tracked
   checks, allowing writemem*l to overlap the RAM store with TLB insertion. */
static __inline void
addwritelookup_fast_untracked(uint32_t virt, uint32_t phys)
{
    if (LIKELY(!cpu_dr_armed && !mem_held_num && !cpl_override && (virt != 0xffffffffu))) {
#ifdef USE_GDBSTUB
        if (UNLIKELY(GDBSTUB_WATCHED(virt)))
            return;
#endif
        const uint32_t index = virt >> 12;
        if (UNLIKELY(page_lookup[index] != NULL))
            return;
        const uint32_t prev_s = writelookup_slot[index];
        int            cur_wln;
        int            reused = 0;
        if ((prev_s < (uint32_t) writel_used) && (writelookup[prev_s] == (int) index)) {
            cur_wln = (int) prev_s;
            reused  = 1;
        } else {
            cur_wln          = writelnext;
            const int old_pg = writelookup[cur_wln];
            if (UNLIKELY(old_pg != -1) && (writelookup_slot[old_pg] == (uint16_t) cur_wln)) {
                if (is_cpu_thread && ((uint32_t) old_pg == mmut_hit_w_page))
                    mmut_hit_w = (uintptr_t) LOOKUP_INV;
                page_lookup[old_pg] = NULL;
                writelookup2_clear(old_pg);
            }
            writelookup_slot[index] = (uint16_t) cur_wln;
        }
        writelookup2_set(index, (uintptr_t) &ram[(uintptr_t) (phys & ~0xFFF) - (uintptr_t) (virt & ~0xfff)]);
        const int r3               = mmu_ring3_may_use(virt, 6);
        writelookup_ring3[cur_wln] = r3;
        writelookup_meta[cur_wln]  = (phys & ~0xfffu) | (uint32_t) r3;
        mem_write_pidx_mask[index >> 16] |= (1ull << ((index >> 10) & 63));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        {
            const uint32_t wneed = r3 ? 0x67u : (((is486 || isibm486) && (cr0 & WP_FLAG)) ? 0x63u : 0x61u);
            mem_cr3_shadow_note_insert(index, phys, wneed);
        }
#endif
        if (UNLIKELY(!r3) && (writelookup_ring0_num <= MEM_LOOKUP_SIZE)) {
            if (writelookup_ring0_num < MEM_LOOKUP_SIZE)
                writelookup_ring0[writelookup_ring0_num] = cur_wln;
            writelookup_ring0_num++;
        }
        writelookup[cur_wln] = (int) index;
        if (LIKELY(!reused)) {
            writelnext = (cur_wln + 1) & (MEM_LOOKUP_SIZE - 1);
            if (UNLIKELY(writel_used < MEM_LOOKUP_SIZE))
                writel_used++;
        }
        cycles -= 9;
        return;
    }
    addwritelookup_remapped(virt, phys, phys);
}

void
addreadlookup(uint32_t virt, uint32_t phys)
{
    addreadlookup_remapped(virt, phys, phys);
}

void
addwritelookup(uint32_t virt, uint32_t phys)
{
    addwritelookup_remapped(virt, phys, phys);
}

/* For RAM the processor sees at bus address phys but which is stored at
   ram[ram_addr]: code is tracked by bus address, so phys picks the page the
   check for code is made on, and ram_addr where the writes go. */
void
addwritelookup_remapped(uint32_t virt, uint32_t phys, uint32_t ram_addr)
{
    page_t   *pl    = NULL;
    uintptr_t ptr   = (uintptr_t) LOOKUP_INV;
    uintptr_t carry = (uintptr_t) LOOKUP_INV;
    int       held  = -1;

    /* As in addreadlookup(), device threads included: a device-thread
       physical write has no linear address, mem_logical_addr then holds the
       CPU thread's current one, and the table is the CPU thread's alone.
       The RAM write handlers mark code pages dirty themselves, so
       page_lookup is not needed for that meanwhile. */
    if (!is_cpu_thread || (virt == 0xffffffff) || cpu_dr_armed)
        return;

    if (GDBSTUB_WATCHED(virt))
        return;

    if (UNLIKELY(read_mapping[phys >> MEM_GRANULARITY_BITS] != write_mapping[phys >> MEM_GRANULARITY_BITS]))
        return;

    if (page_lookup[virt >> 12])
        return;

    /* No entry for a write that its walk let through only because its kind
       is exempt from CR0.WP, on a processor where descriptor and stack
       writes are not: the entry would let those through without a walk. */
    if (!(cpl_override_wp_exempt & CPL_OVERRIDE_ON) && mmu_walk_wp_exempted(virt))
        return;

    /* Held, as in addreadlookup(). Only page_lookup ends the call above, so
       a page held for writelookup2 alone gets a new entry as one in that
       table does; what it holds for writelookup2 stays with it. */
    if (mem_held_num)
        held = writelookup_held_at(virt >> 12);
    if (held >= 0) {
        if (!cpl_override || (CPL != 3)) {
            mem_held_promote_write(held);
            if (page_lookup[virt >> 12])
                return;
        } else if (writelookup_held_page[held])
            return;
        else
            carry = writelookup_held_ptr[held];
    }

    if (writelookup[writelnext] != -1) {
        /* An entry a string instruction saved for this page goes with it
           (386_common.h). */
        const int old_pg = writelookup[writelnext];
        if (writelookup_slot[old_pg] == (uint16_t) writelnext) {
            if (is_cpu_thread && ((uint32_t) old_pg == mmut_hit_w_page))
                mmut_hit_w = (uintptr_t) LOOKUP_INV;
            page_lookup[old_pg] = NULL;
            writelookup2_clear(old_pg);
            if (mem_held_num)
                writelookup_held[old_pg] = 0;
        }
    }
    if ((carry != (uintptr_t) LOOKUP_INV) && (writelookup_held_at(virt >> 12) < 0))
        carry = (uintptr_t) LOOKUP_INV;

    /* A page holds code not only when a block starts in it (block) but also
       when a block crossing a page boundary ends in it (block_2). Writes to
       such a page must take the tracked page_lookup path, or self-modifying
       code in the second page never invalidates the spanning block. */
    {
        const uint32_t pfn = phys >> 12;
#ifdef USE_DYNAREC
        if (UNLIKELY(mem_page_is_tracked(pfn) || ((phys & ~0xfffu) == recomp_page))) {
            if (pages[pfn].block || pages[pfn].block_2 || ((phys & ~0xfffu) == recomp_page) || mem_pt_is_watched(pfn) || mem_gart_is_watched(pfn)) {
                if (UNLIKELY((pfn >= 256u) && (pages[pfn].block || pages[pfn].block_2)
                             && !mem_pt_is_watched(pfn) && !mem_gart_is_watched(pfn) && pages[pfn].byte_masks_own
                             && ((phys & ~0xfffu) != recomp_page) && !codegen_in_recompile
                             && (pages[pfn].untrack_probe_state == 0u)
                             && (__builtin_popcountll(pages[pfn].store_full_mask) >= 2)))
                    codegen_untrack_queue_add(pfn);
                pl = &pages[pfn];
            } else
                ptr = (uintptr_t) &ram[(uintptr_t) (ram_addr & ~0xFFF) - (uintptr_t) (virt & ~0xfff)];
        } else
            ptr = (uintptr_t) &ram[(uintptr_t) (ram_addr & ~0xFFF) - (uintptr_t) (virt & ~0xfff)];
#else
        if (UNLIKELY(mem_page_is_tracked(pfn)) && (pages[pfn].block || pages[pfn].block_2))
            pl = &pages[pfn];
        else
            ptr = (uintptr_t) &ram[(uintptr_t) (ram_addr & ~0xFFF) - (uintptr_t) (virt & ~0xfff)];
#endif
    }

    /* Held when the page's own walk says ring 3 may not write it. */
    if (cpl_override && (CPL == 3) && mmu_walk_denies(virt, 6)) {
        writelookup_held_page[writelnext] = pl;
        writelookup_held_ptr[writelnext]  = pl ? carry : ptr;
        writelookup_held[virt >> 12]      = writelnext + 1;
        writelookup_held_slot[writelnext] = 1;
        if (mem_held_num < INT_MAX)
            mem_held_num++;
        mem_held_listed(MEM_READLOOKUP_SIZE + writelnext);
    } else {
        if (pl) {
            page_lookup[virt >> 12] = pl;
            if (carry != (uintptr_t) LOOKUP_INV)
                writelookup2_set(virt >> 12, carry);
        } else
            writelookup2_set(virt >> 12, ptr);
        if (mem_held_num) {
            writelookup_held_slot[writelnext] = 0;
            writelookup_held[virt >> 12]      = 0;
        }
    }

    writelookup_ring3[writelnext] = mmu_ring3_may_use(virt, 6);
    {
        const uint32_t tracked = ((pl != NULL) || ((ram_addr & ~0xfffu) != (phys & ~0xfffu))) ? MEM_META_TRACKED : 0u;
        const uint32_t pg      = virt >> 12;
        const uint32_t pidx    = pg >> 10;

        writelookup_slot[pg]         = (uint16_t) writelnext;
        writelookup_meta[writelnext] = (phys & ~0xfffu) | (uint32_t) writelookup_ring3[writelnext] | tracked;
        mem_write_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
        if (tracked)
            mem_writelookup_note_tracked(writelnext);
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        else {
            const uint32_t wneed = writelookup_ring3[writelnext]
                ? 0x67u
                : (((is486 || isibm486) && (cr0 & WP_FLAG)) ? 0x63u : 0x61u);
            mem_cr3_shadow_note_insert(pg, phys, wneed);
        }
#endif
    }
    if (!writelookup_ring3[writelnext] && (writelookup_ring0_num <= MEM_LOOKUP_SIZE)) {
        if (writelookup_ring0_num < MEM_LOOKUP_SIZE)
            writelookup_ring0[writelookup_ring0_num] = writelnext;
        writelookup_ring0_num++;
    }
    writelookup[writelnext++] = virt >> 12;
    writelnext &= (cachesize - 1);
    if (writel_used < cachesize)
        writel_used++;

    cycles -= 9;
}

/* The first code fetch after RESET on the Intel486 and the Am486DX/DX2:
   A20M# is inactive at the falling edge of RESET, masks A20 no sooner than
   4 clocks after it is asserted, and does not mask a prefetch already under
   way (Intel486 data book 241731-002, p172 and p179-180; Am486DX/DX2
   hardware reference manual 1993, p120 and p125). The first prefetch, the
   line at FFFFFFF0h that holds the reset jump, therefore reaches the ROM
   whatever the A20 gate says, opcodes and immediates alike.

   The window is open from RESET until the first code fetch outside that
   line. While it is open:
   - no fetch of the line is cached (getpccache returns NULL), so every
     fetch comes back to the closing test, and the caller's read goes
     through the read handlers inside a fetch bracket (readmembl_fetch and
     the others, 386_common.h: mem_a20_reset_line_fetch set for that one
     call), which leaves the line unmasked (mem_read_rammask); an immediate
     the interpreter reads through the data path is bracketed the same way
     (readmemb_fetch);
   - a data read of the line is masked: "If A20M# is asserted after the
     ADS# of a data cycle, the A20 address signal is not masked during this
     cycle but is masked in the next cycle" (p172), and the first bus cycle
     is the code fetch (p180). Writes stay masked;
   - the CPU loop interprets (CPU_OVERRIDE_RESET_LINE in
     cpu_override_dynarec), so no block is compiled or looked up under the
     masked physical address, even if the code clears CR0.CD. */
int mem_a20_reset_line       = 0;
int mem_a20_reset_line_fetch = 0;

static void
mem_a20_reset_line_close(void)
{
    mem_a20_reset_line = 0;
    cpu_override_dynarec &= ~CPU_OVERRIDE_RESET_LINE;
    pccache = (uint32_t) 0xffffffff;
}

void
mem_a20_reset_line_arm(int open)
{
    if (open) {
        mem_a20_reset_line = 1;
        cpu_override_dynarec |= CPU_OVERRIDE_RESET_LINE;
        /* No translation made before may serve the line. */
        flush_read_lookup();
        pccache = (uint32_t) 0xffffffff;
    } else if (mem_a20_reset_line)
        mem_a20_reset_line_close();
}

/* rammask for a read of linear address addr. */
static __inline uint32_t
mem_read_rammask(uint32_t addr)
{
    if (mem_a20_reset_line_fetch && mem_a20_reset_line && !(cr0 >> 31) && ((addr & 0xfffffff0U) == 0xfffffff0U))
        return 0xffffffff;

    return rammask;
}

/* The charge for a misaligned read of linear address addr. A fetch of the
   line in the window comes here although getpccache would otherwise serve it
   from the page, where a fetch is charged no misaligned access. */
static __inline int
mem_read_misaligned_cycles(uint32_t addr)
{
    if (mem_a20_reset_line_fetch && mem_a20_reset_line && !(cr0 >> 31) && ((addr & 0xfffffff0U) == 0xfffffff0U) &&
        _mem_exec[addr >> MEM_GRANULARITY_BITS])
        return 0;

    return timing_misaligned;
}

/* addreadlookup_remapped() for an entry the processor did not make. */
void
addreadlookup_quiet(uint32_t virt, uint32_t phys, uint32_t ram_addr)
{
    const int fresh = (readlookup2[virt >> 12] == (uintptr_t) LOOKUP_INV) && !is_compare;

    addreadlookup_remapped(virt, phys, ram_addr);
    if (fresh)
        readlookup_flags[virt >> 12] &= ~READLOOKUP_FETCH;
}

/* A code fetch has walked linear addr to bus address phys: the page's entry
   may serve fetches from now on if its RAM page is that bus page. */
void
mem_fetch_walked(uint32_t addr, uint64_t phys)
{
    uintptr_t e = readlookup2[addr >> 12];

    if ((e != (uintptr_t) LOOKUP_INV) && !(phys >> 32) && !(readlookup_flags[addr >> 12] & READLOOKUP_MOVED) &&
        !((((uint32_t) ((e + addr) - (uintptr_t) ram)) ^ (uint32_t) phys) & ~0xfff))
        readlookup_flags[addr >> 12] |= READLOOKUP_FETCH;
}

/* The physical address a code fetch at linear addr takes from the lookup
   tables, or from an entry held, as get_phys() does before it walks; -1 when
   neither has an entry READLOOKUP_FETCH allows, which walks as before. */
uint64_t
mem_fetch_lookup(uint32_t addr)
{
    uintptr_t e = readlookup2[addr >> 12];

    if (!(readlookup_flags[addr >> 12] & READLOOKUP_FETCH))
        return 0xffffffffffffffffULL;
    if ((e == (uintptr_t) LOOKUP_INV) && mem_held_num)
        e = mem_held_read(addr);
    if (e == (uintptr_t) LOOKUP_INV)
        return 0xffffffffffffffffULL;
    return (uint32_t) ((e + addr) - (uintptr_t) ram);
}

uint8_t *
getpccache(uint32_t a)
{
    uint64_t a64 = (uint64_t) a;
    uint8_t *p;
    uint32_t a2;

    a2 = a;

    if (mem_a20_reset_line) {
        if (!(cr0 >> 31) && ((a & 0xfffffff0U) == 0xfffffff0U)) {
            /* The prefetch timing the code below selects, for the mapping
               the line is read from, and as often: once per load of the
               page, which the fetch helpers ask for again only after pccache
               is dropped (0xffffffff). Meanwhile pccache holds a value no
               page has, so every fetch of the line still comes here. */
            if (_mem_exec[a >> MEM_GRANULARITY_BITS] && (pccache != 0xfffffffeU)) {
                if (is286) {
                    if (read_mapping[a >> MEM_GRANULARITY_BITS] && (read_mapping[a >> MEM_GRANULARITY_BITS]->flags & MEM_MAPPING_ROM_WS))
                        cpu_prefetch_cycles = cpu_rom_prefetch_cycles;
                    else
                        cpu_prefetch_cycles = cpu_mem_prefetch_cycles;
                }
                pccache = 0xfffffffeU;
            }
            cpu_fetch_device = 1;
            return NULL;
        }
        mem_a20_reset_line_close();
    }

    if (cr0 >> 31) {
        /* A page in the lookup tables is the TLB's hit: no walk. */
        a64 = mem_fetch_lookup(a);
        if (a64 == 0xffffffffffffffffULL) {
            a64 = mmutranslate_read(a);
            if (a64 != 0xffffffffffffffffULL)
                mem_fetch_walked(a, a64);
        }

        if (a64 == 0xffffffffffffffffULL)
            return ram;
    }
    if (mem_a20_reset_vector_bypass &&
        ((a & 0xfffff000U) == 0xfffff000U))
        mem_a20_reset_vector_bypass = 0;
    else
        a64 &= rammask;

    if (_mem_exec[a64 >> MEM_GRANULARITY_BITS]) {
        if (is286) {
            int pc98_cycles = cpu_pc98_prefetch_cycles((uint32_t) a64);
            if (pc98_cycles)
                cpu_prefetch_cycles = pc98_cycles;
            else if (read_mapping[a64 >> MEM_GRANULARITY_BITS] && (read_mapping[a64 >> MEM_GRANULARITY_BITS]->flags & MEM_MAPPING_ROM_WS))
                cpu_prefetch_cycles = cpu_rom_prefetch_cycles;
            else
                cpu_prefetch_cycles = cpu_mem_prefetch_cycles;
        }

        p = &_mem_exec[a64 >> MEM_GRANULARITY_BITS][(uintptr_t) (a64 & MEM_GRANULARITY_PAGE) - (uintptr_t) (a2 & ~0xfff)];
        return (uint8_t *) (((uintptr_t) p & 0x00000000ffffffffULL) | ((uintptr_t) &_mem_exec[a64 >> MEM_GRANULARITY_BITS][0] & 0xffffffff00000000ULL));
    }

    /* No RAM or ROM behind the page (video memory, a device's buffer): the
       fetch is an ordinary bus read, which the caller does through the read
       handlers. The recompiler must not keep a block built from it, since
       nothing tracks writes to device memory. */
    cpu_fetch_device = 1;

    return NULL;
}

uint8_t
read_mem_b(uint32_t addr)
{
    mem_mapping_t *map;
    uint8_t        ret        = 0xff;

    mmu_walk_forget();
    mem_logical_addr = addr;
    addr &= rammask;

    map = read_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->read_b)
        ret = map->read_b(addr, map->priv);

    return ret;
}

uint16_t
read_mem_w(uint32_t addr)
{
    mem_mapping_t *map;
    uint16_t       ret        = 0xffff;

    mmu_walk_forget();
    mem_logical_addr = addr;
    addr &= rammask;

    if (addr & 1)
        ret = read_mem_b(addr) | (read_mem_b(addr + 1) << 8);
    else {
        map = read_mapping[addr >> MEM_GRANULARITY_BITS];

        if (map && map->read_w)
            ret = map->read_w(addr, map->priv);
        else if (map && map->read_b)
            ret = map->read_b(addr, map->priv) | (map->read_b(addr + 1, map->priv) << 8);
    }

    return ret;
}

void
write_mem_b(uint32_t addr, uint8_t val)
{
    mem_mapping_t *map;

    mem_logical_addr = addr;
    addr &= rammask;

    map = write_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->write_b)
        map->write_b(addr, val, map->priv);
}

void
write_mem_w(uint32_t addr, uint16_t val)
{
    mem_mapping_t *map;

    mem_logical_addr = addr;
    addr &= rammask;

    if (addr & 1) {
        write_mem_b(addr, val);
        write_mem_b(addr + 1, val >> 8);
    } else {
        map = write_mapping[addr >> MEM_GRANULARITY_BITS];
        if (map) {
            if (map->write_w)
                map->write_w(addr, val, map->priv);
            else if (map->write_b) {
                map->write_b(addr, val, map->priv);
                map->write_b(addr + 1, val >> 8, map->priv);
            }
        }
    }
}

uint8_t
readmembl(uint32_t addr)
{
    mem_mapping_t *map;
    uint64_t       a;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 0) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint8_t *) (mem_held_hit + addr);

#ifndef USE_GDBSTUB
    if (LIKELY(!cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_r_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_r_entry_t *mr = &mem_mmio_r[mslot];
            if ((mr->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed)) &&
                (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mr->ring3_ok) &&
                mr->read_b) {
                high_page = 0;
                return mr->read_b(mr->phys_base | (addr & 0xfff), mr->priv);
            }
        }
    }
#endif

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_READ, 1);
    if (cpu_dr_armed)
        mem_debug_check_addr(addr, read_type);

    addr64           = (uint64_t) addr;
    mem_logical_addr = addr;

    high_page = 0;

    va = addr;
    if (cr0 >> 31) {
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(&readlookup2[addr >> 12], 1, 1);
#endif
        a      = mmutranslate_read(addr);
        addr64 = (uint32_t) a;

        if (a > 0xffffffffULL)
            return 0xff;
    }
    addr = (uint32_t) (addr64 & mem_read_rammask(addr));

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY(!is_pcjr && ((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u))) {
            const uint8_t val = ram[addr];
            if (LIKELY(cpu_use_exec))
                addreadlookup_fast(va, addr);
            return val;
        }
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->read_b) {
#ifndef USE_GDBSTUB
        uint32_t r_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && !mem_a20_reset_line_fetch && (mmu_walk_page == (va >> 12))) ? (((mmu_walk_flags & 4) == 4) ? 2 : 1) : 0;
#endif
        uint8_t ret = map->read_b(addr, map->priv);
#ifndef USE_GDBSTUB
        if (UNLIKELY(r_ok) && !agpgart_is_aperture(map))
            mem_mmio_r_fill(va, addr, map, r_ok == 2);
#endif
        return ret;
    }

    return 0xff;
}

void
writemembl(uint32_t addr, uint8_t val)
{
    mem_mapping_t *map;
    uint64_t       a;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 0) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint8_t *) (mem_held_hit + addr) = val;
        return;
    }

#ifndef USE_GDBSTUB
    if (LIKELY(!cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_w_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_w_entry_t *mw = &mem_mmio_w[mslot];
            if ((mw->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed)) &&
                (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mw->ring3_ok) &&
                mw->write_b) {
                high_page = 0;
                mw->write_b(mw->phys_base | (addr & 0xfff), val, mw->priv);
                return;
            }
        }
    }
#endif

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_WRITE, 1);
    if (cpu_dr_armed)
        mem_debug_check_addr(addr, 2);

    addr64           = (uint64_t) addr;
    mem_logical_addr = addr;

    high_page = 0;

    if (mem_page_lookup(addr >> 12) && mem_page_lookup(addr >> 12)->write_b) {
        mem_page_lookup(addr >> 12)->write_b(addr, val, mem_page_lookup(addr >> 12));
        return;
    }

    va = addr;
    if (cr0 >> 31) {
        a      = mmutranslate_write(addr);
        addr64 = (uint32_t) a;

        if (a > 0xffffffffULL)
            return;
    }
    addr = (uint32_t) (addr64 & rammask);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY(!is_pcjr && ((mem_ram_write_bitmap[g >> 6] >> (g & 63)) & 1u))) {
            if (LIKELY(cpu_use_exec)) {
#ifdef USE_DYNAREC
                if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile)) {
                    ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_ramb_page(addr, val, &pages[addr >> 12]);
                }
#else
                if (LIKELY(!mem_page_is_tracked(addr >> 12))) {
                    ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_ramb_page(addr, val, &pages[addr >> 12]);
                }
#endif
            } else
                ram[addr] = val;
            return;
        }
    }
#endif
    map = write_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->write_b) {
#ifndef USE_GDBSTUB
        uint32_t w_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && (mmu_walk_page == (va >> 12)) && (mmu_walk_flags & 2) && !mmu_walk_wp_exempted(va)) ? (((mmu_walk_flags & 6) == 6) ? 2 : 1) : 0;
#endif
        map->write_b(addr, val, map->priv);
#ifndef USE_GDBSTUB
        if (UNLIKELY(w_ok) && !agpgart_is_aperture(map))
            mem_mmio_w_fill(va, addr, map, w_ok == 2);
#endif
    }
}

/* The physical address of an aligned access whose translate step walked
   nothing (MMUT_UNWALKED) and whose entry is gone: a flush or an eviction on
   the CPU thread came between the two, such as an I/O read handler's that
   remaps memory. No such handler changes the page tables, so the walk finds
   what the translate step's entry stood for; the access then goes through
   the memory map as it is now. A fault leaves cpu_state.abrt set: the access
   is not made, and the instruction stops there as it would at a fault of
   its translate step. */
static uint32_t
mem_no_mmut_walk(uint32_t addr, int write)
{
    const uint64_t a = mmutranslatereal(addr, write);

    if (cpu_state.abrt)
        return MMUT_UNWALKED;
    high_page = high_page || (a > 0xffffffffULL);
    return (uint32_t) a;
}

/* Non-zero if the walk faulted. */
static __inline int
mem_no_mmut_walk_n(uint32_t addr, uint32_t *a64, int num, int write)
{
    if ((cr0 >> 31) && (a64[0] == MMUT_UNWALKED) && !(addr & (num - 1))) {
        const uint32_t a = mem_no_mmut_walk(addr, write);

        if (cpu_state.abrt)
            return 1;
        for (int i = 0; i < num; i++)
            a64[i] = a + i;
    }
    return 0;
}

/* The physical addresses of a write's bytes, resolved at the start of the
   write, before any part of it is written: the translate step left
   MMUT_UNWALKED for a page whose lookup entry it used, and that entry can be
   gone by now (a flush from an I/O read, or the write ring). Each such page
   takes its frame from its page_lookup entry if it still has one, as
   writemembl() writes through it, else from a walk made now. Every part is
   then written with these frames: the first part of a page-crossing store
   can recycle the second page's entry or rewrite its page table entry, and
   writememll() too takes both frames before it writes. Non-zero if a walk
   faulted. */
static __inline int
mem_no_mmut_resolve_w(uint32_t addr, uint32_t *a64, int num)
{
    if (!(cr0 >> 31))
        return 0;
    for (int i = 0; i < num; i++) {
        const uint32_t va = addr + i;
        const page_t  *pl;
        uint32_t       a;

        if (a64[i] != MMUT_UNWALKED)
            continue;
        pl = mem_page_lookup(va >> 12);
        if (pl && pl->write_b)
            a = ((uint32_t) (pl - pages) << 12) | (va & 0xfff);
        else if ((va >> 12) == (addr >> 12)) {
            a = mem_no_mmut_walk(va, 1);
            if (cpu_state.abrt)
                return 1;
        } else {
            /* The second page is walked at the store's last byte, as
               writememll() and do_mmutranslate() walk it: a fault reports
               that address. */
            a = mem_no_mmut_walk(addr + num - 1, 1);
            if (cpu_state.abrt)
                return 1;
            a = (a & ~0xfff) | (va & 0xfff);
        }
        a64[i] = a;
        while (((i + 1) < num) && ((va >> 12) == ((addr + i + 1) >> 12))) {
            i++;
            a64[i] = a + (uint32_t) (addr + i - va);
        }
    }
    return 0;
}

/* Read a byte from memory without MMU translation - result of previous MMU translation passed as value. */
static uint8_t
readmembl_no_mmut_body(uint32_t addr, uint32_t a64)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_READ, 1);

    mem_logical_addr = addr;

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return 0xff;

        addr = a64 & rammask;
    } else
        addr &= mem_read_rammask(addr);

    map = read_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->read_b)
        return map->read_b(addr, map->priv);

    return 0xff;
}

uint8_t
readmembl_no_mmut(uint32_t addr, uint32_t a64)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 0) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint8_t *) (mem_held_hit + addr);

    if ((cr0 >> 31) && (a64 == MMUT_UNWALKED)) {
        a64 = mem_no_mmut_walk(addr, 0);
        if (cpu_state.abrt)
            return 0xff;
    }

    return readmembl_no_mmut_body(addr, a64);
}

/* Write a byte to memory without MMU translation - result of previous MMU translation passed as value. */
static void
writemembl_no_mmut_body(uint32_t addr, uint32_t a64, uint8_t val)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_WRITE, 1);

    mem_logical_addr = addr;

    if (mem_page_lookup(addr >> 12) && mem_page_lookup(addr >> 12)->write_b) {
        mem_page_lookup(addr >> 12)->write_b(addr, val, mem_page_lookup(addr >> 12));
        return;
    }

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return;

        addr = a64 & rammask;
    } else
        addr &= rammask;

    map = write_mapping[addr >> MEM_GRANULARITY_BITS];
    if (map && map->write_b)
        map->write_b(addr, val, map->priv);
}

void
writemembl_no_mmut(uint32_t addr, uint32_t a64, uint8_t val)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 0) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint8_t *) (mem_held_hit + addr) = val;
        return;
    }

    if (mem_no_mmut_resolve_w(addr, &a64, 1))
        return;

    writemembl_no_mmut_body(addr, a64, val);
}

uint16_t
readmemwl(uint32_t addr)
{
    mem_mapping_t *map;
    uint64_t       a;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 1) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint16_t *) (mem_held_hit + addr);

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 1) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_r_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_r_entry_t *mr = &mem_mmio_r[mslot];
            if ((mr->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed)) &&
                (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mr->ring3_ok) &&
                mr->read_w) {
                high_page = 0;
                return mr->read_w(mr->phys_base | (addr & 0xfff), mr->priv);
            }
        }
    }
#endif

    addr64a[0] = addr;
    addr64a[1] = addr + 1;
    if (cpu_dr_armed) {
        mem_debug_check_addr(addr, read_type);
        mem_debug_check_addr(addr + 1, read_type);
    }
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_READ, 2);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 1) {
        uint32_t       large_offset = is_compare ? 1048576 : 0;
        uintptr_t     *rl2 = &(readlookup2[large_offset | (addr >> 12)]);

        if (!cpu_cyrix_alignment || (addr & 7) == 7)
            cycles -= mem_read_misaligned_cycles(addr);
        if ((addr & 0xfff) > 0xffe) {
            if (cr0 >> 31) {
                for (uint8_t i = 0; i < 2; i++) {
                    a          = mmutranslate_read(addr + i);
                    addr64a[i] = (uint32_t) a;

                    if (a > 0xffffffffULL)
                        return 0xffff;
                }
            }

            return readmembl_no_mmut_body(addr, addr64a[0]) | (((uint16_t) readmembl_no_mmut_body(addr + 1, addr64a[1])) << 8);
        } else if (*rl2 != (uintptr_t) LOOKUP_INV)
            return *(uint16_t *) (*rl2 + addr);
        else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
            return *(uint16_t *) (mem_held_hit + addr);
    }

    va = addr;
    if (cr0 >> 31) {
        const mem_ap_entry_t *ap = (!(addr & 1) && cpu_use_exec && !(cr4 & CR4_PAE) && !GDBSTUB_WATCHED(addr)) ? mem_ap_lookup(addr) : NULL;

        if (ap && ap->read_ok) {
            mem_ap_walked(ap, addr);
            /* The aperture read uses mem_readw_phys(), which forgets both
               recorded walk frames and clears the logical address. */
            mmu_walk_forget();
            mem_ap_install_tlb(ap, addr);
            return *(const uint16_t *) (ap->host + addr);
        }
        a          = mmutranslate_read(addr);
        addr64a[0] = (uint32_t) a;

        if (a > 0xffffffffULL)
            return 0xffff;
    } else
        addr64a[0] = (uint64_t) addr;

    va   = addr;
    addr = addr64a[0] & mem_read_rammask(addr);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            const uint16_t val = *(uint16_t *) &ram[addr];
            if (LIKELY(cpu_use_exec))
                addreadlookup_fast(va, addr);
            return val;
        }
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->read_w) {
#ifndef USE_GDBSTUB
        uint32_t r_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && !mem_a20_reset_line_fetch && (mmu_walk_page == (va >> 12))) ? (((mmu_walk_flags & 4) == 4) ? 2 : 1) : 0;
#endif
        const uint16_t ret = map->read_w(addr, map->priv);
        if ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31)) {
            if (!(va & 1) && agpgart_is_aperture(map))
                mem_ap_fill(va, 1);
#ifndef USE_GDBSTUB
            else if (UNLIKELY(r_ok) && !agpgart_is_aperture(map))
                mem_mmio_r_fill(va, addr, map, r_ok == 2);
#endif
        }
        return ret;
    }

    if (map && map->read_b) {
        return map->read_b(addr, map->priv) | ((uint16_t) (map->read_b(addr + 1, map->priv)) << 8);
    }

    return 0xffff;
}

void
writememwl(uint32_t addr, uint16_t val)
{
    mem_mapping_t *map;
    uint64_t       a;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 1) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint16_t *) (mem_held_hit + addr) = val;
        return;
    }

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 1) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_w_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_w_entry_t *mw = &mem_mmio_w[mslot];
            if ((mw->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed)) &&
                (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mw->ring3_ok) &&
                mw->write_w) {
                high_page = 0;
                mw->write_w(mw->phys_base | (addr & 0xfff), val, mw->priv);
                return;
            }
        }
    }
#endif

    addr64a[0] = addr;
    addr64a[1] = addr + 1;
    if (cpu_dr_armed) {
        mem_debug_check_addr(addr, 2);
        mem_debug_check_addr(addr + 1, 2);
    }
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_WRITE, 2);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 1) {
        if (!cpu_cyrix_alignment || (addr & 7) == 7)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffe) {
            if (cr0 >> 31) {
                for (uint8_t i = 0; i < 2; i++) {
                    /* A page with a valid lookup is already translated: take its physical
                       address from the lookup, since writing the first half can recycle
                       the entry and the second half then falls back to addr64a[]. */
                    if (mem_page_lookup((addr + i) >> 12) && mem_page_lookup((addr + i) >> 12)->write_b) {
                        a          = ((uint64_t) (mem_page_lookup((addr + i) >> 12) - pages) << 12) | ((addr + i) & 0xfff);
                        addr64a[i] = (uint32_t) a;
                    } else {
                        a          = mmutranslate_write(addr + i);
                        addr64a[i] = (uint32_t) a;

                        if (a > 0xffffffffULL)
                            return;
                    }
                }
            }

            /* No need to waste precious CPU host cycles on mmutranslate's that were already done, just pass
               their result as a parameter to be used if needed. */
            writemembl_no_mmut_body(addr, addr64a[0], val);
            writemembl_no_mmut_body(addr + 1, addr64a[1], val >> 8);
            return;
        } else if (writelookup2[addr >> 12] != (uintptr_t) LOOKUP_INV) {
            *(uint16_t *) (writelookup2[addr >> 12] + addr) = val;
            return;
        } else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
            *(uint16_t *) (mem_held_hit + addr) = val;
            return;
        }
    }

    if (mem_page_lookup(addr >> 12) && mem_page_lookup(addr >> 12)->write_w) {
        mem_page_lookup(addr >> 12)->write_w(addr, val, mem_page_lookup(addr >> 12));
        return;
    }

    if (cr0 >> 31) {
        const mem_ap_entry_t *ap = mem_ap_lookup(addr);

        if (ap) {
            mem_ap_walked(ap, addr);
            *(uint16_t *) (ap->host + addr) = val;
            mem_phys_written(ap->ra | (addr & 0xfff), 2);
            mem_ap_install_tlb(ap, addr);
            return;
        }

        a          = mmutranslate_write(addr);
        addr64a[0] = (uint32_t) a;

        if (a > 0xffffffffULL)
            return;
    }

    va   = addr;
    addr = addr64a[0] & rammask;

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_write_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            if (LIKELY(cpu_use_exec)) {
#ifdef USE_DYNAREC
                if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile)) {
                    *(uint16_t *) &ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_ramw_page(addr, val, &pages[addr >> 12]);
                }
#else
                if (LIKELY(!mem_page_is_tracked(addr >> 12))) {
                    *(uint16_t *) &ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_ramw_page(addr, val, &pages[addr >> 12]);
                }
#endif
            } else
                *(uint16_t *) &ram[addr] = val;
            return;
        }
    }
#endif
    map = write_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->write_w) {
#ifndef USE_GDBSTUB
        uint32_t w_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && (mmu_walk_page == (va >> 12)) && (mmu_walk_flags & 2) && !mmu_walk_wp_exempted(va)) ? (((mmu_walk_flags & 6) == 6) ? 2 : 1) : 0;
#endif
        map->write_w(addr, val, map->priv);
        if ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31)) {
            if (agpgart_is_aperture(map))
                mem_ap_fill(va, 0);
#ifndef USE_GDBSTUB
            else if (UNLIKELY(w_ok))
                mem_mmio_w_fill(va, addr, map, w_ok == 2);
#endif
        }
        return;
    }

    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        map->write_b(addr + 1, val >> 8, map->priv);
        return;
    }
}

/* Read a word from memory without MMU translation - results of previous MMU translation passed as array. */
static uint16_t
readmemwl_no_mmut_body(uint32_t addr, uint32_t *a64)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_READ, 2);

    mem_logical_addr = addr;

    if (addr & 1) {
        uint32_t       large_offset = is_compare ? 1048576 : 0;
        uintptr_t     *rl2 = &(readlookup2[large_offset | (addr >> 12)]);

        if (!cpu_cyrix_alignment || (addr & 7) == 7)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffe) {
            if (cr0 >> 31) {
                if (cpu_state.abrt || high_page)
                    return 0xffff;
            }

            return readmembl_no_mmut_body(addr, a64[0]) | (((uint16_t) readmembl_no_mmut_body(addr + 1, a64[1])) << 8);
        } else if (*rl2 != (uintptr_t) LOOKUP_INV)
            return *(uint16_t *) (*rl2 + addr);
        else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
            return *(uint16_t *) (mem_held_hit + addr);
    }

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return 0xffff;

        addr = (uint32_t) (a64[0] & rammask);
    } else
        addr &= mem_read_rammask(addr);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u))
            return *(uint16_t *) &ram[addr];
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->read_w)
        return map->read_w(addr, map->priv);

    if (map && map->read_b) {
        return map->read_b(addr, map->priv) | ((uint16_t) (map->read_b(addr + 1, map->priv)) << 8);
    }

    return 0xffff;
}

uint16_t
readmemwl_no_mmut(uint32_t addr, uint32_t *a64)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 1) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint16_t *) (mem_held_hit + addr);

    if (mem_no_mmut_walk_n(addr, a64, 2, 0))
        return 0xffff;

    return readmemwl_no_mmut_body(addr, a64);
}

/* Write a word to memory without MMU translation - results of previous MMU translation passed as array. */
static void
writememwl_no_mmut_body(uint32_t addr, uint32_t *a64, uint16_t val)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_WRITE, 2);

    mem_logical_addr = addr;

    if (addr & 1) {
        if (!cpu_cyrix_alignment || (addr & 7) == 7)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffe) {
            if (cr0 >> 31) {
                if (cpu_state.abrt || high_page)
                    return;
            }

            writemembl_no_mmut_body(addr, a64[0], val);
            writemembl_no_mmut_body(addr + 1, a64[1], val >> 8);
            return;
        } else if (writelookup2[addr >> 12] != (uintptr_t) LOOKUP_INV) {
            *(uint16_t *) (writelookup2[addr >> 12] + addr) = val;
            return;
        } else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
            *(uint16_t *) (mem_held_hit + addr) = val;
            return;
        }
    }

    if (mem_page_lookup(addr >> 12) && mem_page_lookup(addr >> 12)->write_w) {
        mem_page_lookup(addr >> 12)->write_w(addr, val, mem_page_lookup(addr >> 12));
        return;
    }

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return;

        addr = (uint32_t) (a64[0] & rammask);
    } else
        addr &= rammask;

    map = write_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->write_w) {
        map->write_w(addr, val, map->priv);
        return;
    }

    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        map->write_b(addr + 1, val >> 8, map->priv);
        return;
    }
}

void
writememwl_no_mmut(uint32_t addr, uint32_t *a64, uint16_t val)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 1) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint16_t *) (mem_held_hit + addr) = val;
        return;
    }

    if (mem_no_mmut_resolve_w(addr, a64, 2))
        return;

    writememwl_no_mmut_body(addr, a64, val);
}

uint32_t
readmemll(uint32_t addr)
{
    mem_mapping_t *map;
    int            i;
    uint64_t       a = 0x0000000000000000ULL;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 3) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint32_t *) (mem_held_hit + addr);

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 3) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_r_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_r_entry_t *mr = &mem_mmio_r[mslot];
            if ((mr->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed)) &&
                (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mr->ring3_ok) &&
                mr->read_l) {
                high_page = 0;
                return mr->read_l(mr->phys_base | (addr & 0xfff), mr->priv);
            }
        }
    }
#endif

#ifdef USE_GDBSTUB
    for (i = 0; i < 4; i++)
        addr64a[i] = (uint64_t) (addr + i);
#else
    addr64a[0] = (uint64_t) addr;
    if (UNLIKELY((addr & 3) || cpu_dr_armed)) {
        addr64a[1] = (uint64_t) (addr + 1);
        addr64a[2] = (uint64_t) (addr + 2);
        addr64a[3] = (uint64_t) (addr + 3);
    }
#endif
    if (UNLIKELY(cpu_dr_armed))
        for (i = 0; i < 4; i++)
            mem_debug_check_addr(addr + i, read_type);
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_READ, 4);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 3) {
        uint32_t       large_offset = is_compare ? 1048576 : 0;
        uintptr_t     *rl2 = &(readlookup2[large_offset | (addr >> 12)]);

        if (!cpu_cyrix_alignment || (addr & 7) > 4)
            cycles -= mem_read_misaligned_cycles(addr);
        if ((addr & 0xfff) > 0xffc) {
            if (cr0 >> 31) {
                for (i = 0; i < 4; i++) {
                    if (i == 0) {
                        a          = mmutranslate_read(addr + i);
                        addr64a[i] = (uint32_t) a;
                    } else if (!((addr + i) & 0xfff)) {
                        a          = mmutranslate_read(addr + 3);
                        addr64a[i] = (uint32_t) a;
                        if (!cpu_state.abrt) {
                            a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                            addr64a[i] = (uint32_t) a;
                        }
                    } else {
                        a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                        addr64a[i] = (uint32_t) a;
                    }

                    if (a > 0xffffffffULL)
                        return 0xffff;
                }
            }

            /* No need to waste precious CPU host cycles on mmutranslate's that were already done, just pass
               their result as a parameter to be used if needed. */
            return readmemwl_no_mmut_body(addr, addr64a) | (((uint32_t) readmemwl_no_mmut_body(addr + 2, &(addr64a[2]))) << 16);
        } else if (*rl2 != (uintptr_t) LOOKUP_INV)
            return *(uint32_t *) (*rl2 + addr);
        else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
            return *(uint32_t *) (mem_held_hit + addr);
    }

    va = addr;
    if (cr0 >> 31) {
        const mem_ap_entry_t *ap = (!(addr & 3) && cpu_use_exec && !(cr4 & CR4_PAE) && !GDBSTUB_WATCHED(addr)) ? mem_ap_lookup(addr) : NULL;

        if (ap && ap->read_ok) {
            mem_ap_walked(ap, addr);
            mmu_walk_forget();
            mem_ap_install_tlb(ap, addr);
            return *(const uint32_t *) (ap->host + addr);
        }
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(&readlookup2[addr >> 12], 1, 1);
#endif
        a          = mmutranslate_read(addr);
        addr64a[0] = (uint32_t) a;

        if (a > 0xffffffffULL)
            return 0xffffffff;
    }

    addr = addr64a[0] & mem_read_rammask(addr);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            const uint32_t val = *(uint32_t *) &ram[addr];
            if (LIKELY(cpu_use_exec))
                addreadlookup_fast(va, addr);
            return val;
        }
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->read_l) {
#ifndef ENABLE_MEM_LOG
        if (LIKELY(map->read_l == mem_read_raml)) {
            if (cpu_use_exec)
                addreadlookup(va, addr);
            return *(uint32_t *) &ram[addr];
        }
#endif
#ifndef USE_GDBSTUB
        uint32_t r_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && !mem_a20_reset_line_fetch && (mmu_walk_page == (va >> 12))) ? (((mmu_walk_flags & 4) == 4) ? 2 : 1) : 0;
#endif
        uint32_t ret = map->read_l(addr, map->priv);
        if ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31)) {
            if (!(va & 3) && agpgart_is_aperture(map))
                mem_ap_fill(va, 1);
#ifndef USE_GDBSTUB
            else if (UNLIKELY(r_ok) && !agpgart_is_aperture(map))
                mem_mmio_r_fill(va, addr, map, r_ok == 2);
#endif
        }
        return ret;
    }

    if (map && map->read_w)
        return map->read_w(addr, map->priv) | ((uint32_t) (map->read_w(addr + 2, map->priv)) << 16);

    if (map && map->read_b)
        return map->read_b(addr, map->priv) | ((uint32_t) (map->read_b(addr + 1, map->priv)) << 8) | ((uint32_t) (map->read_b(addr + 2, map->priv)) << 16) | ((uint32_t) (map->read_b(addr + 3, map->priv)) << 24);

    return 0xffffffff;
}

void
writememll(uint32_t addr, uint32_t val)
{
    mem_mapping_t *map;
    int            i;
    uint64_t       a = 0x0000000000000000ULL;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 3) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint32_t *) (mem_held_hit + addr) = val;
        return;
    }

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 3) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_w_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_w_entry_t *mw = &mem_mmio_w[mslot];
            if ((mw->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed)) &&
                (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mw->ring3_ok) &&
                mw->write_l) {
                high_page = 0;
                mw->write_l(mw->phys_base | (addr & 0xfff), val, mw->priv);
                return;
            }
        }
    }
#endif

#ifdef USE_GDBSTUB
    for (i = 0; i < 4; i++)
        addr64a[i] = (uint64_t) (addr + i);
#else
    addr64a[0] = (uint64_t) addr;
    if (UNLIKELY((addr & 3) || cpu_dr_armed)) {
        addr64a[1] = (uint64_t) (addr + 1);
        addr64a[2] = (uint64_t) (addr + 2);
        addr64a[3] = (uint64_t) (addr + 3);
    }
#endif
    if (UNLIKELY(cpu_dr_armed))
        for (i = 0; i < 4; i++)
            mem_debug_check_addr(addr + i, 2);
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_WRITE, 4);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 3) {
        if (!cpu_cyrix_alignment || (addr & 7) > 4)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffc) {
            if (cr0 >> 31) {
                for (i = 0; i < 4; i++) {
                    /* A page with a valid lookup is already translated: take its physical
                       address from the lookup, since writing the first part can recycle
                       the entry and the rest then falls back to addr64a[]. */
                    if (mem_page_lookup((addr + i) >> 12) && mem_page_lookup((addr + i) >> 12)->write_b) {
                        a          = ((uint64_t) (mem_page_lookup((addr + i) >> 12) - pages) << 12) | ((addr + i) & 0xfff);
                        addr64a[i] = (uint32_t) a;
                    } else {
                        if (i == 0) {
                            a          = mmutranslate_write(addr + i);
                            addr64a[i] = (uint32_t) a;
                        } else if (!((addr + i) & 0xfff)) {
                            a          = mmutranslate_write(addr + 3);
                            addr64a[i] = (uint32_t) a;
                            if (!cpu_state.abrt) {
                                a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                                addr64a[i] = (uint32_t) a;
                            }
                        } else {
                            a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                            addr64a[i] = (uint32_t) a;
                        }

                        if (a > 0xffffffffULL)
                            return;
                    }
                }
            }

            /* No need to waste precious CPU host cycles on mmutranslate's that were already done, just pass
               their result as a parameter to be used if needed. */
            writememwl_no_mmut_body(addr, &(addr64a[0]), val);
            writememwl_no_mmut_body(addr + 2, &(addr64a[2]), val >> 16);
            return;
        } else if (writelookup2[addr >> 12] != (uintptr_t) LOOKUP_INV) {
            *(uint32_t *) (writelookup2[addr >> 12] + addr) = val;
            return;
        } else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
            *(uint32_t *) (mem_held_hit + addr) = val;
            return;
        }
    }

    {
        page_t *pl = mem_page_lookup(addr >> 12);

        if (pl && pl->write_l) {
#ifdef USE_DYNAREC
            if (LIKELY(pl->write_l == mem_write_raml_page)) {
                mem_write_raml_page(addr, val, pl);
                return;
            }
#endif
            pl->write_l(addr, val, pl);
            return;
        }
    }

    if (cr0 >> 31) {
        const mem_ap_entry_t *ap = mem_ap_lookup(addr);

        if (ap) {
            mem_ap_walked(ap, addr);
            *(uint32_t *) (ap->host + addr) = val;
            mem_phys_written(ap->ra | (addr & 0xfff), 4);
            mem_ap_install_tlb(ap, addr);
            return;
        }

#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(&writelookup2[addr >> 12], 1, 1);
#endif
        a          = mmutranslate_write(addr);
        addr64a[0] = (uint32_t) a;

        if (a > 0xffffffffULL)
            return;
    }

    va   = addr;
    addr = addr64a[0] & rammask;

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_write_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            if (LIKELY(cpu_use_exec)) {
#ifdef USE_DYNAREC
                if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile)) {
                    *(uint32_t *) &ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_raml_page(addr, val, &pages[addr >> 12]);
                }
#else
                if (LIKELY(!mem_page_is_tracked(addr >> 12))) {
                    *(uint32_t *) &ram[addr] = val;
                    addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_raml_page(addr, val, &pages[addr >> 12]);
                }
#endif
            } else
                *(uint32_t *) &ram[addr] = val;
            return;
        }
    }
#endif
    map = write_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->write_l) {
#ifndef ENABLE_MEM_LOG
        if (LIKELY(map->write_l == mem_write_raml)) {
            if (cpu_use_exec) {
                addwritelookup(va, addr);
#ifdef USE_DYNAREC
                if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile))
                    *(uint32_t *) &ram[addr] = val;
                else
#endif
                    mem_write_raml_page(addr, val, &pages[addr >> 12]);
            } else
                *(uint32_t *) &ram[addr] = val;
            return;
        }
#endif
#ifndef USE_GDBSTUB
        uint32_t w_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override && (mmu_walk_page == (va >> 12)) && (mmu_walk_flags & 2) && !mmu_walk_wp_exempted(va)) ? (((mmu_walk_flags & 6) == 6) ? 2 : 1) : 0;
#endif
        map->write_l(addr, val, map->priv);
        if ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31)) {
            if (agpgart_is_aperture(map))
                mem_ap_fill(va, 0);
#ifndef USE_GDBSTUB
            else if (UNLIKELY(w_ok))
                mem_mmio_w_fill(va, addr, map, w_ok == 2);
#endif
        }
        return;
    }
    if (map && map->write_w) {
        map->write_w(addr, val, map->priv);
        map->write_w(addr + 2, val >> 16, map->priv);
        return;
    }
    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        map->write_b(addr + 1, val >> 8, map->priv);
        map->write_b(addr + 2, val >> 16, map->priv);
        map->write_b(addr + 3, val >> 24, map->priv);
        return;
    }
}

/* Read a long from memory without MMU translation - results of previous MMU translation passed as array. */
static uint32_t
readmemll_no_mmut_body(uint32_t addr, uint32_t *a64)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_READ, 4);

    mem_logical_addr = addr;

    if (addr & 3) {
        uint32_t       large_offset = is_compare ? 1048576 : 0;
        uintptr_t     *rl2 = &(readlookup2[large_offset | (addr >> 12)]);

        if (!cpu_cyrix_alignment || (addr & 7) > 4)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffc) {
            if (cr0 >> 31) {
                if (cpu_state.abrt || high_page)
                    return 0xffffffff;
            }

            return readmemwl_no_mmut_body(addr, a64) | ((uint32_t) (readmemwl_no_mmut_body(addr + 2, &(a64[2]))) << 16);
        } else if (*rl2 != (uintptr_t) LOOKUP_INV)
            return *(uint32_t *) (*rl2 + addr);
        else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
            return *(uint32_t *) (mem_held_hit + addr);
    }

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return 0xffffffff;

        addr = (uint32_t) (a64[0] & rammask);
    } else
        addr &= mem_read_rammask(addr);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if ((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u)
            return *(uint32_t *) &ram[addr];
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->read_l)
        return map->read_l(addr, map->priv);

    if (map && map->read_w)
        return map->read_w(addr, map->priv) | ((uint32_t) (map->read_w(addr + 2, map->priv)) << 16);

    if (map && map->read_b)
        return map->read_b(addr, map->priv) | ((uint32_t) (map->read_b(addr + 1, map->priv)) << 8) | ((uint32_t) (map->read_b(addr + 2, map->priv)) << 16) | ((uint32_t) (map->read_b(addr + 3, map->priv)) << 24);

    return 0xffffffff;
}

uint32_t
readmemll_no_mmut(uint32_t addr, uint32_t *a64)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 3) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint32_t *) (mem_held_hit + addr);

    if (mem_no_mmut_walk_n(addr, a64, 4, 0))
        return 0xffffffff;

    return readmemll_no_mmut_body(addr, a64);
}

/* Write a long to memory without MMU translation - results of previous MMU translation passed as array. */
static void
writememll_no_mmut_body(uint32_t addr, uint32_t *a64, uint32_t val)
{
    mem_mapping_t *map;

    GDBSTUB_MEM_ACCESS(addr, GDBSTUB_MEM_WRITE, 4);

    mem_logical_addr = addr;

    if (addr & 3) {
        if (!cpu_cyrix_alignment || (addr & 7) > 4)
            cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xffc) {
            if (cr0 >> 31) {
                if (cpu_state.abrt || high_page)
                    return;
            }

            writememwl_no_mmut_body(addr, &(a64[0]), val);
            writememwl_no_mmut_body(addr + 2, &(a64[2]), val >> 16);
            return;
        } else if (writelookup2[addr >> 12] != (uintptr_t) LOOKUP_INV) {
            *(uint32_t *) (writelookup2[addr >> 12] + addr) = val;
            return;
        } else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
            *(uint32_t *) (mem_held_hit + addr) = val;
            return;
        }
    }

    {
        page_t *pl = mem_page_lookup(addr >> 12);

        if (pl && pl->write_l) {
#ifdef USE_DYNAREC
            if (LIKELY(pl->write_l == mem_write_raml_page)) {
                mem_write_raml_page(addr, val, pl);
                return;
            }
#endif
            pl->write_l(addr, val, pl);
            return;
        }
    }

    if (cr0 >> 31) {
        if (cpu_state.abrt || high_page)
            return;

        addr = (uint32_t) (a64[0] & rammask);
    } else
        addr &= rammask;

    map = write_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->write_l) {
        map->write_l(addr, val, map->priv);
        return;
    }
    if (map && map->write_w) {
        map->write_w(addr, val, map->priv);
        map->write_w(addr + 2, val >> 16, map->priv);
        return;
    }
    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        map->write_b(addr + 1, val >> 8, map->priv);
        map->write_b(addr + 2, val >> 16, map->priv);
        map->write_b(addr + 3, val >> 24, map->priv);
        return;
    }
}

void
writememll_no_mmut(uint32_t addr, uint32_t *a64, uint32_t val)
{
    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 3) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint32_t *) (mem_held_hit + addr) = val;
        return;
    }

    if (mem_no_mmut_resolve_w(addr, a64, 4))
        return;

    writememll_no_mmut_body(addr, a64, val);
}

uint64_t
readmemql(uint32_t addr)
{
    mem_mapping_t *map;
    int            i;
    uint64_t       a = 0x0000000000000000ULL;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 7) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
        return *(uint64_t *) (mem_held_hit + addr);

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 3) && ((addr & 0xfff) <= 0xff8) && !is_compare && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_r_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_r_entry_t *mr = &mem_mmio_r[mslot];
            if ((mr->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed)) &&
                (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mr->ring3_ok) &&
                mr->read_l) {
                if (addr & 7)
                    cycles -= timing_misaligned;
                high_page = 0;
                const uint32_t pa = mr->phys_base | (addr & 0xfff);
                return (uint64_t) mr->read_l(pa, mr->priv) | ((uint64_t) mr->read_l(pa + 4, mr->priv) << 32);
            }
        }
    }
#endif

#ifdef USE_GDBSTUB
    for (i = 0; i < 8; i++)
        addr64a[i] = (uint64_t) (addr + i);
#else
    addr64a[0] = (uint64_t) addr;
    if (UNLIKELY((addr & 7) || cpu_dr_armed)) {
        for (i = 1; i < 8; i++)
            addr64a[i] = (uint64_t) (addr + i);
    }
#endif
    if (UNLIKELY(cpu_dr_armed))
        for (i = 0; i < 8; i++)
            mem_debug_check_addr(addr + i, read_type);
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_READ, 8);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 7) {
        uint32_t       large_offset = is_compare ? 1048576 : 0;
        uintptr_t     *rl2 = &(readlookup2[large_offset | (addr >> 12)]);

        cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xff8) {
            if (cr0 >> 31) {
                for (i = 0; i < 8; i++) {
                    if (i == 0) {
                        a          = mmutranslate_read(addr + i);
                        addr64a[i] = (uint32_t) a;
                    } else if (!((addr + i) & 0xfff)) {
                        a          = mmutranslate_read(addr + 7);
                        addr64a[i] = (uint32_t) a;
                        if (!cpu_state.abrt) {
                            a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                            addr64a[i] = (uint32_t) a;
                        }
                    } else {
                        a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                        addr64a[i] = (uint32_t) a;
                    }

                    if (a > 0xffffffffULL)
                        return 0xffff;
                }
            }

            /* No need to waste precious CPU host cycles on mmutranslate's that were already done, just pass
               their result as a parameter to be used if needed. */
            return readmemll_no_mmut_body(addr, addr64a) | (((uint64_t) readmemll_no_mmut_body(addr + 4, &(addr64a[4]))) << 32);
        } else if (*rl2 != (uintptr_t) LOOKUP_INV)
            return *(uint64_t *) (*rl2 + addr);
        else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_r(addr)) != (uintptr_t) LOOKUP_INV))
            return *(uint64_t *) (mem_held_hit + addr);
    }

    va = addr;
    if (cr0 >> 31) {
        a          = mmutranslate_read(addr);
        addr64a[0] = (uint32_t) a;

        if (a > 0xffffffffULL)
            return 0xffffffffffffffffULL;
    }

    addr = addr64a[0] & mem_read_rammask(addr);

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            uint64_t val;
            memcpy(&val, &ram[addr], sizeof(val));
            if (LIKELY(cpu_use_exec))
                addreadlookup_fast(va, addr);
            return val;
        }
    }
#endif
    map = read_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->read_l) {
#ifndef USE_GDBSTUB
        uint32_t r_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override
                         && !mem_a20_reset_line_fetch && (mmu_walk_page == (va >> 12)))
            ? (((mmu_walk_flags & 4) == 4) ? 2 : 1)
            : 0;
#endif
        uint64_t ret = map->read_l(addr, map->priv) | ((uint64_t) map->read_l(addr + 4, map->priv) << 32);
#ifndef USE_GDBSTUB
        if (UNLIKELY(r_ok) && !agpgart_is_aperture(map))
            mem_mmio_r_fill(va, addr, map, r_ok == 2);
#endif
        return ret;
    }

    if (map && map->read_w)
        return map->read_w(addr, map->priv) |
               ((uint64_t) map->read_w(addr + 2, map->priv) << 16) |
               ((uint64_t) map->read_w(addr + 4, map->priv) << 32) |
               ((uint64_t) map->read_w(addr + 6, map->priv) << 48);

    if (map && map->read_b)
        return map->read_b(addr, map->priv) |
               ((uint64_t) map->read_b(addr + 1, map->priv) << 8) |
               ((uint64_t) map->read_b(addr + 2, map->priv) << 16) |
               ((uint64_t) map->read_b(addr + 3, map->priv) << 24) |
               ((uint64_t) map->read_b(addr + 4, map->priv) << 32) |
               ((uint64_t) map->read_b(addr + 5, map->priv) << 40) |
               ((uint64_t) map->read_b(addr + 6, map->priv) << 48) |
               ((uint64_t) map->read_b(addr + 7, map->priv) << 56);

    return 0xffffffffffffffffULL;
}

void
writememql(uint32_t addr, uint64_t val)
{
    mem_mapping_t *map;
    int            i;
    uint64_t       a = 0x0000000000000000ULL;
    uint32_t       va;

    /* A held entry, as the table's hit before the call. */
    if (UNLIKELY(mem_held_num) && mem_held_before_call(addr, 7) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
        *(uint64_t *) (mem_held_hit + addr) = val;
        return;
    }

#ifndef USE_GDBSTUB
    if (LIKELY(!(addr & 3) && ((addr & 0xfff) <= 0xff8) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override && (cr0 >> 31))) {
        const uint32_t mslot = (addr >> 12) & (MEM_MMIO_ENTRIES - 1);
        if (UNLIKELY((mem_mmio_w_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
            const mem_mmio_w_entry_t *mw = &mem_mmio_w[mslot];
            if ((mw->tag == ((addr >> 12) | MEM_MMIO_VALID)) &&
                (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed)) &&
                (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                ((CPL != 3) || mw->ring3_ok) &&
                mw->write_l) {
                if (addr & 7)
                    cycles -= timing_misaligned;
                high_page = 0;
                const uint32_t pa = mw->phys_base | (addr & 0xfff);
                if (mw->map && mw->map->write_l_run) {
                    const uint32_t dws[2] = { (uint32_t) val, (uint32_t) (val >> 32) };
                    if (mw->map->write_l_run(pa, dws, 2u, mw->priv) == 2u)
                        return;
                }
                mw->write_l(pa, (uint32_t) val, mw->priv);
                mw->write_l(pa + 4, (uint32_t) (val >> 32), mw->priv);
                return;
            }
        }
    }
#endif

#ifdef USE_GDBSTUB
    for (i = 0; i < 8; i++)
        addr64a[i] = (uint64_t) (addr + i);
#else
    addr64a[0] = (uint64_t) addr;
    if (UNLIKELY((addr & 7) || cpu_dr_armed)) {
        for (i = 1; i < 8; i++)
            addr64a[i] = (uint64_t) (addr + i);
    }
#endif
    if (UNLIKELY(cpu_dr_armed))
        for (i = 0; i < 8; i++)
            mem_debug_check_addr(addr + i, 2);
    GDBSTUB_MEM_ACCESS_FAST(addr64a, GDBSTUB_MEM_WRITE, 8);

    mem_logical_addr = addr;

    high_page = 0;

    if (addr & 7) {
        cycles -= timing_misaligned;
        if ((addr & 0xfff) > 0xff8) {
            if (cr0 >> 31) {
                for (i = 0; i < 8; i++) {
                    /* A page with a valid lookup is already translated: take its physical
                       address from the lookup, since writing the first part can recycle
                       the entry and the rest then falls back to addr64a[]. */
                    if (mem_page_lookup((addr + i) >> 12) && mem_page_lookup((addr + i) >> 12)->write_b) {
                        a          = ((uint64_t) (mem_page_lookup((addr + i) >> 12) - pages) << 12) | ((addr + i) & 0xfff);
                        addr64a[i] = (uint32_t) a;
                    } else {
                        if (i == 0) {
                            a          = mmutranslate_write(addr + i);
                            addr64a[i] = (uint32_t) a;
                        } else if (!((addr + i) & 0xfff)) {
                            a          = mmutranslate_write(addr + 7);
                            addr64a[i] = (uint32_t) a;
                            if (!cpu_state.abrt) {
                                a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                                addr64a[i] = (uint32_t) a;
                            }
                        } else {
                            a          = (a & ~0xfffLL) | ((uint64_t) ((addr + i) & 0xfff));
                            addr64a[i] = (uint32_t) a;
                        }

                        if (a > 0xffffffffULL)
                            return;
                    }
                }
            }

            /* No need to waste precious CPU host cycles on mmutranslate's that were already done, just pass
               their result as a parameter to be used if needed. */
            writememll_no_mmut_body(addr, addr64a, val);
            writememll_no_mmut_body(addr + 4, &(addr64a[4]), val >> 32);
            return;
        } else if (writelookup2[addr >> 12] != (uintptr_t) LOOKUP_INV) {
            *(uint64_t *) (writelookup2[addr >> 12] + addr) = val;
            return;
        } else if (UNLIKELY(mem_held_num) && ((mem_held_hit = mem_held_w(addr)) != (uintptr_t) LOOKUP_INV)) {
            *(uint64_t *) (mem_held_hit + addr) = val;
            return;
        }
    }

    if (mem_page_lookup(addr >> 12) && mem_page_lookup(addr >> 12)->write_l) {
        mem_page_lookup(addr >> 12)->write_l(addr, val, mem_page_lookup(addr >> 12));
        mem_page_lookup(addr >> 12)->write_l(addr + 4, val >> 32, mem_page_lookup(addr >> 12));
        return;
    }

    if (cr0 >> 31) {
        /* An aligned QWORD stays in one page. Use the same aperture cache
           as word/DWORD stores, preserving the two DWORD dirty marks.
           If the first store would rewrite its own GART entry, leave both
           stores to the handlers so the second is translated again. */
        const mem_ap_entry_t *ap = (addr & 7) ? NULL : mem_ap_lookup(addr);

        if (ap && ((uintptr_t) ap->gart_ptr != (ap->host + addr))) {
            uint32_t ra = ap->ra | (addr & 0xfff);

            mem_ap_walked(ap, addr);
            *(uint32_t *) (ap->host + addr) = (uint32_t) val;
            mem_phys_written(ra, 4);
            *(uint32_t *) (ap->host + addr + 4) = (uint32_t) (val >> 32);
            mem_phys_written(ra + 4, 4);
            mem_ap_install_tlb(ap, addr);
            return;
        }

        a = mmutranslate_write(addr);
        if (a > 0xffffffffULL)
            return;
        addr64a[0] = (uint32_t) a;
    }

    va   = addr;
    addr = addr64a[0] & rammask;

#ifndef ENABLE_MEM_LOG
    {
        const uint32_t g = addr >> MEM_GRANULARITY_BITS;
        if (LIKELY((mem_ram_write_bitmap[g >> 6] >> (g & 63)) & 1u)) {
            if (LIKELY(cpu_use_exec)) {
#    ifdef USE_DYNAREC
                if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile)) {
                    memcpy(&ram[addr], &val, sizeof(val));
                    if (LIKELY(writelookup2[va >> 12] == (uintptr_t) LOOKUP_INV))
                        addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_raml_page(addr, (uint32_t) val, &pages[addr >> 12]);
                    mem_write_raml_page(addr + 4, (uint32_t) (val >> 32), &pages[addr >> 12]);
                }
#    else
                if (LIKELY(!mem_page_is_tracked(addr >> 12))) {
                    memcpy(&ram[addr], &val, sizeof(val));
                    if (LIKELY(writelookup2[va >> 12] == (uintptr_t) LOOKUP_INV))
                        addwritelookup_fast_untracked(va, addr);
                } else {
                    addwritelookup(va, addr);
                    mem_write_raml_page(addr, (uint32_t) val, &pages[addr >> 12]);
                    mem_write_raml_page(addr + 4, (uint32_t) (val >> 32), &pages[addr >> 12]);
                }
#    endif
            } else {
                memcpy(&ram[addr], &val, sizeof(val));
            }
            return;
        }
    }
#endif
    map = write_mapping[addr >> MEM_GRANULARITY_BITS];

    if (map && map->write_l) {
#ifndef USE_GDBSTUB
        uint32_t w_ok = ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31) && !cpu_dr_armed && !cpl_override
                         && !mem_a20_reset_line_fetch && (mmu_walk_page == (va >> 12))
                         && (mmu_walk_flags & 2) && !mmu_walk_wp_exempted(va))
            ? (((mmu_walk_flags & 6) == 6) ? 2 : 1)
            : 0;
#endif
        if (map->write_l_run) {
            const uint32_t dws[2] = { (uint32_t) val, (uint32_t) (val >> 32) };
            if (map->write_l_run(addr, dws, 2u, map->priv) != 2u) {
                map->write_l(addr, (uint32_t) val, map->priv);
                map->write_l(addr + 4, (uint32_t) (val >> 32), map->priv);
            }
        } else {
            map->write_l(addr, (uint32_t) val, map->priv);
            map->write_l(addr + 4, (uint32_t) (val >> 32), map->priv);
        }
        if ((map->flags & MEM_MAPPING_EXTERNAL) && (cr0 >> 31)) {
            if (!(va & 7) && agpgart_is_aperture(map))
                mem_ap_fill(va, 0);
#ifndef USE_GDBSTUB
            else if (UNLIKELY(w_ok) && !agpgart_is_aperture(map))
                mem_mmio_w_fill(va, addr, map, w_ok == 2);
#endif
        }
        return;
    }
    if (map && map->write_w) {
        map->write_w(addr, val, map->priv);
        map->write_w(addr + 2, val >> 16, map->priv);
        map->write_w(addr + 4, val >> 32, map->priv);
        map->write_w(addr + 6, val >> 48, map->priv);
        return;
    }
    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        map->write_b(addr + 1, val >> 8, map->priv);
        map->write_b(addr + 2, val >> 16, map->priv);
        map->write_b(addr + 3, val >> 24, map->priv);
        map->write_b(addr + 4, val >> 32, map->priv);
        map->write_b(addr + 5, val >> 40, map->priv);
        map->write_b(addr + 6, val >> 48, map->priv);
        map->write_b(addr + 7, val >> 56, map->priv);
        return;
    }
}

void
do_mmutranslate(uint32_t addr, uint32_t *a64, int num, int write)
{
    int      i;
    int      cond = 1;
    uint32_t last_addr = addr + (num - 1);
    uint64_t a         = 0x0000000000000000ULL;

    /* A held entry, as the table's hit that keeps an aligned access from
       coming here. */
    if (UNLIKELY(mem_held_num) && (mem_held_mode != MEM_HELD_CALLED) && ((num == 1) || !(addr & (num - 1))) &&
        ((write ? mem_held_w(addr) : mem_held_r(addr)) != (uintptr_t) LOOKUP_INV)) {
        a64[0] = MMUT_UNWALKED;
        return;
    }

    /* Fast-path MMIO/LFB TLB lookup (e.g., REP MOVS/STOS on framebuffer pages):
       avoids walking the guest page tables on every iteration within the same 4 KB page. */
#ifndef USE_GDBSTUB
    if (LIKELY((cr0 >> 31) && !cpu_dr_armed && !cpu_state.abrt && !cpl_override
               && !mem_a20_reset_line_fetch && (((addr & 0xfffu) + (uint32_t) num) <= 0x1000u))) {
        const uint32_t va_pg = addr >> 12;
        const uint32_t mslot = va_pg & (MEM_MMIO_ENTRIES - 1);
        if (!write) {
            if (UNLIKELY((mem_mmio_r_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
                const mem_mmio_r_entry_t *mr = &mem_mmio_r[mslot];
                if ((mr->tag == (va_pg | MEM_MMIO_VALID)) &&
                    (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed)) &&
                    (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                    ((CPL != 3) || mr->ring3_ok)) {
                    const uint32_t pa = mr->phys_base | (addr & 0xfffu);
                    for (i = 0; i < num; i++)
                        a64[i] = pa + (uint32_t) i;
                    return;
                }
            }
        } else {
            if (UNLIKELY((mem_mmio_w_present[mslot >> 6] >> (mslot & 63)) & 1u)) {
                const mem_mmio_w_entry_t *mw = &mem_mmio_w[mslot];
                if ((mw->tag == (va_pg | MEM_MMIO_VALID)) &&
                    (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed)) &&
                    (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed)) &&
                    ((CPL != 3) || mw->ring3_ok)) {
                    const uint32_t pa = mw->phys_base | (addr & 0xfffu);
                    for (i = 0; i < num; i++)
                        a64[i] = pa + (uint32_t) i;
                    return;
                }
            }
        }
    }
#endif

    for (i = 0; i < num; i++)
        a64[i] = (uint64_t) (addr + i);
    if (cpu_dr_armed)
        for (i = 0; i < num; i++)
            mem_debug_check_addr(addr + i, write ? 2 : read_type);

    if (cr0 >> 31)  for (i = 0; i < num; i++) {
        if (write && ((i == 0) || !(addr & 0xfff)))
            cond = (!mem_page_lookup(addr >> 12) || !mem_page_lookup(addr >> 12)->write_b);

        if (cond) {
            /* If we have encountered at least one page fault, mark all subsequent addresses as
               having page faulted, prevents false negatives in readmem*l_no_mmut. */
            if ((i > 0) && cpu_state.abrt && !high_page)
                a64[i] = a64[i - 1];
            /* If we are on the same page, there is no need to translate again, as we can just
               reuse the previous result. */
            else if (i == 0) {
                a      = mmutranslatereal(addr, write);
                a64[i] = (uint32_t) a;

                high_page = high_page || (!cpu_state.abrt && (a > 0xffffffffULL));
#ifndef USE_GDBSTUB
                if (LIKELY(!cpu_state.abrt && (a <= 0xffffffffULL) && !cpu_dr_armed && !cpl_override
                           && !mem_a20_reset_line_fetch && (mmu_walk_page == (addr >> 12)))) {
                    const uint32_t pa = (uint32_t) a & (write ? rammask : mem_read_rammask(addr));
                    const uint32_t g  = pa >> MEM_GRANULARITY_BITS;
                    if (!write) {
#    ifndef ENABLE_MEM_LOG
                        if (LIKELY(((mem_ram_read_bitmap[g >> 6] >> (g & 63)) & 1u) && cpu_use_exec
                                   && (mem_held_mode != MEM_HELD_CALLED))) {
                            addreadlookup_fast(addr, pa);
                        } else
#    endif
                        {
                            const mem_mapping_t *rmap = read_mapping[g];
                            if (rmap && (rmap->flags & MEM_MAPPING_EXTERNAL) && !agpgart_is_aperture(rmap))
                                mem_mmio_r_fill(addr, (uint32_t) a, rmap, (mmu_walk_flags & 4) == 4);
                        }
                    } else {
#    ifndef ENABLE_MEM_LOG
                        if (LIKELY(((mem_ram_write_bitmap[g >> 6] >> (g & 63)) & 1u) && cpu_use_exec
                                   && (mem_held_mode != MEM_HELD_CALLED)
                                   && (writelookup2[addr >> 12] == (uintptr_t) LOOKUP_INV)
#        ifdef USE_DYNAREC
                                   && !mem_page_is_tracked(pa >> 12) && ((pa & ~0xfffu) != recomp_page) && !codegen_in_recompile
#        else
                                   && !mem_page_is_tracked(pa >> 12)
#        endif
                                   )) {
                            addwritelookup_fast_untracked(addr, pa);
                        } else
#    endif
                        {
                            const mem_mapping_t *wmap = write_mapping[g];
                            if (wmap && (wmap->flags & MEM_MAPPING_EXTERNAL)) {
                                if (agpgart_is_aperture(wmap))
                                    mem_ap_fill(addr, 0);
                                else if ((mmu_walk_flags & 2) && !mmu_walk_wp_exempted(addr))
                                    mem_mmio_w_fill(addr, (uint32_t) a, wmap, (mmu_walk_flags & 6) == 6);
                            }
                        }
                    }
                }
#endif
            } else if (!(addr & 0xfff)) {
                a      = mmutranslatereal(last_addr, write);
                a64[i] = (uint32_t) a;

                high_page = high_page || (!cpu_state.abrt && (a > 0xffffffffULL));

                if (!cpu_state.abrt) {
                    a      = (a & 0xfffffffffffff000ULL) | ((uint64_t) (addr & 0xfff));
                    a64[i] = (uint32_t) a;
                }
            } else {
                a      = (a & 0xfffffffffffff000ULL) | ((uint64_t) (addr & 0xfff));
                a64[i] = (uint32_t) a;
            }
        } else
            a64[i] = MMUT_UNWALKED;

        addr++;
    }
}

/* Keeps in w the page table entries that translate addr, if a walk for a read
   or a write at any CPL would pass and set no bit in them; 0 if not, and for
   the large pages and PAE, whose walks are not kept. */
int
mem_walk_keep(mem_walk_t *w, uint32_t addr, int write)
{
    const uint32_t bits = write ? 0x67 : 0x27;
    uint32_t       entry_addr;

    if (!(cr0 >> 31) || (cr4 & CR4_PAE))
        return 0;

    w->gen     = mem_mapping_gen;
    entry_addr = (cr3 & ~0xfff) + ((addr >> 20) & 0xffc);
    if (_mem_exec[entry_addr >> MEM_GRANULARITY_BITS] == NULL)
        return 0;
    w->pde_ptr = &rammap(entry_addr);
    w->pde     = *w->pde_ptr;
    if ((w->pde & 0xa7) != 0x27)
        return 0;

    entry_addr = (w->pde & ~0xfff) + ((addr >> 10) & 0xffc);
    if (_mem_exec[entry_addr >> MEM_GRANULARITY_BITS] == NULL)
        return 0;
    w->pte_ptr = &rammap(entry_addr);
    w->pte     = *w->pte_ptr;
    return (w->pte & bits) == bits;
}

/* Whether a walk would still find what w keeps, and set no bit: the entries,
   and the memory they are in, are as they were. */
int
mem_walk_holds(const mem_walk_t *w)
{
    return (*w->pde_ptr == w->pde) && (*w->pte_ptr == w->pte) && (mem_mapping_gen == w->gen);
}

/* do_mmutranslate() of a dword that lies in the page of w, while that holds:
   what the walk leaves behind. */
void
mem_walk_again(const mem_walk_t *w, uint32_t addr, uint32_t *a64)
{
    const uint32_t frame = w->pte & ~0xfff;

    mmu_walk_prev_page  = mmu_walk_page;
    mmu_walk_prev_flags = mmu_walk_flags;
    mmu_walk_prev_frame = mmu_walk_frame;
    mmu_walk_page       = addr >> 12;
    mmu_walk_flags      = 6;
    mmu_walk_frame      = frame;
    for (int i = 0; i < 4; i++)
        a64[i] = frame + (addr & 0xfff) + i;
}

/* The same accesses for the memory macros when the segment base is
   FFFFFFFFh: they call these whatever the tables hold. */
#define MEM_HELD_NH_R(type, name, params, args) \
    type name##_nh params                       \
    {                                           \
        type ret;                               \
                                                \
        mem_held_mode = MEM_HELD_CALLED;        \
        ret           = name args;              \
        mem_held_mode = MEM_HELD_MACRO;         \
        return ret;                             \
    }
#define MEM_HELD_NH_W(name, params, args) \
    void name##_nh params                 \
    {                                     \
        mem_held_mode = MEM_HELD_CALLED;  \
        name args;                        \
        mem_held_mode = MEM_HELD_MACRO;   \
    }
MEM_HELD_NH_R(uint8_t, readmembl, (uint32_t addr), (addr))
MEM_HELD_NH_R(uint16_t, readmemwl, (uint32_t addr), (addr))
MEM_HELD_NH_R(uint32_t, readmemll, (uint32_t addr), (addr))
MEM_HELD_NH_R(uint64_t, readmemql, (uint32_t addr), (addr))
MEM_HELD_NH_R(uint8_t, readmembl_no_mmut, (uint32_t addr, uint32_t a64), (addr, a64))
MEM_HELD_NH_R(uint16_t, readmemwl_no_mmut, (uint32_t addr, uint32_t *a64), (addr, a64))
MEM_HELD_NH_R(uint32_t, readmemll_no_mmut, (uint32_t addr, uint32_t *a64), (addr, a64))
MEM_HELD_NH_W(writemembl, (uint32_t addr, uint8_t val), (addr, val))
MEM_HELD_NH_W(writememwl, (uint32_t addr, uint16_t val), (addr, val))
MEM_HELD_NH_W(writememll, (uint32_t addr, uint32_t val), (addr, val))
MEM_HELD_NH_W(writememql, (uint32_t addr, uint64_t val), (addr, val))
MEM_HELD_NH_W(writemembl_no_mmut, (uint32_t addr, uint32_t a64, uint8_t val), (addr, a64, val))
MEM_HELD_NH_W(writememwl_no_mmut, (uint32_t addr, uint32_t *a64, uint16_t val), (addr, a64, val))
MEM_HELD_NH_W(writememll_no_mmut, (uint32_t addr, uint32_t *a64, uint32_t val), (addr, a64, val))
MEM_HELD_NH_W(do_mmutranslate, (uint32_t addr, uint32_t *a64, int num, int write), (addr, a64, num, write))

/* For the memory macros that test the second read set (the compare
   operand of CMPS): the caller sets is_compare only for the read itself. */
void
do_mmutranslate_set2(uint32_t addr, uint32_t *a64, int num, int write)
{
    const int compare = is_compare;

    is_compare = 1;
    do_mmutranslate(addr, a64, num, write);
    is_compare = compare;
}

/* For the callers with the operand pointer rule. */
#define MEM_HELD_PTR_R(type, name, suffix, mode) \
    type name##suffix(uint32_t addr)             \
    {                                            \
        type ret;                                \
                                                 \
        mem_held_mode = mode;                    \
        ret           = name(addr);              \
        mem_held_mode = MEM_HELD_MACRO;          \
        return ret;                              \
    }
#define MEM_HELD_PTR_W(type, name)               \
    void name##_eam(uint32_t addr, type val)     \
    {                                            \
        mem_held_mode = MEM_HELD_PTR_MACRO;      \
        name(addr, val);                         \
        mem_held_mode = MEM_HELD_MACRO;          \
    }
MEM_HELD_PTR_R(uint8_t, readmembl, _eam, MEM_HELD_PTR_MACRO)
MEM_HELD_PTR_R(uint16_t, readmemwl, _eam, MEM_HELD_PTR_MACRO)
MEM_HELD_PTR_R(uint32_t, readmemll, _eam, MEM_HELD_PTR_MACRO)
MEM_HELD_PTR_W(uint8_t, writemembl)
MEM_HELD_PTR_W(uint16_t, writememwl)
MEM_HELD_PTR_W(uint32_t, writememll)

/* The len bytes at addr in a mapping's exec memory, for the physical
   paths, or NULL where they would fall past the RAM allocated: a mapping
   added with no size has a full mask, and one in RAM can describe more of
   it than is installed (SCAMP's for a RAMMAP larger than the RAM). The
   mapping's handlers, which check, are used then. */
static __inline uint8_t *
mem_phys_exec(const mem_mapping_t *map, uint32_t addr, uint32_t len)
{
    uint8_t *p;

    if (!cpu_use_exec || (map == NULL) || (map->exec == NULL))
        return NULL;
    p = &map->exec[(addr - map->base) & map->mask];
    if (((uintptr_t) map->exec >= (uintptr_t) ram) && ((uintptr_t) map->exec < ((uintptr_t) ram + ram_size)) &&
        (((uintptr_t) p + len) > ((uintptr_t) ram + ram_size)))
        return NULL;
    return p;
}

/* After an access at linear addr took the walk and a mapping's handler: when
   the page goes through an AGP aperture to RAM, record it for the next
   write. Everything is read again here under the map lock and tested as
   the walk and the aperture handler test it, so the entry holds what the
   next walk and handler would find while its values stay the same. Only
   pages the walk lets any CPL write, with the accessed and dirty bits
   already set, so its stores to the paging entries change nothing. The
   callers make it only for an access that went through an aperture's
   mapping. Reads must additionally resolve to the same host page.
   A write to any other mapping, such as a framebuffer store,
   skips this fill, its lock and its second page-table read, and makes
   no new entry, even where that store itself rewrote its page tables to
   point into an aperture. */
static __attribute__((noinline)) void
mem_ap_fill(uint32_t addr, int read)
{
    mem_ap_entry_t      *e = &mem_ap[(addr >> 12) & (MEM_AP_ENTRIES - 1)];
    const mem_mapping_t *map;
    const uint32_t      *gart_ptr;
    _Atomic uint32_t    *gart_gen;
    uint32_t            *pde_ptr;
    uint32_t            *pte_ptr;
    uint32_t             pde_addr;
    uint32_t             pte_addr;
    uint32_t             pde;
    uint32_t             pte;
    uint32_t             gart;
    uint32_t             ra;
    uint8_t             *host;
    int                  read_ok;

    uint32_t             gbase   = 0u;
    uint32_t             glen    = 0u;
    uint32_t             ap_base = 0u;
    uint32_t             ap_mask = 0u;
    int                  filled  = 0;

    if (cpu_state.abrt || !(cr0 >> 31) || (cr4 & CR4_PAE) || cpu_dr_armed || !cpu_use_exec || GDBSTUB_WATCHED(addr))
        return;

    mem_mapping_lock();

    pde_addr = (cr3 & ~0xfff) + ((addr >> 20) & 0xffc);
    if (_mem_exec[pde_addr >> MEM_GRANULARITY_BITS] == NULL)
        goto done;
    pde_ptr = &rammap(pde_addr);
    pde     = *pde_ptr;
    /* Present and accessed, and a page table whatever CR4.PSE says. */
    if ((pde & 0xa1) != 0x21)
        goto done;

    pte_addr = (pde & ~0xfff) + ((addr >> 10) & 0xffc);
    if (_mem_exec[pte_addr >> MEM_GRANULARITY_BITS] == NULL)
        goto done;
    pte_ptr = &rammap(pte_addr);
    pte     = *pte_ptr;
    if (((pte & 0x61) != 0x61) || ((pde & pte & 6) != 6))
        goto done;

    map      = write_mapping[((pte & ~0xfff) & rammask) >> MEM_GRANULARITY_BITS];
    gart_ptr = agpgart_cpu_entry(map, (pte & ~0xfff) & rammask, &gart_gen, &gart, &ra);
    if (gart_ptr == NULL)
        goto done;

    /* The physical write path's test, for the whole page. */
    ra &= ~0xfff;
    host = mem_phys_exec(write_mapping_bus[ra >> MEM_GRANULARITY_BITS], ra, 1);
    if ((host == NULL) || (mem_phys_exec(write_mapping_bus[ra >> MEM_GRANULARITY_BITS], ra | 0xffc, 4) != (host + 0xffc)))
        goto done;

    /* Only share the entry with reads when the CPU aperture mapping and
       the bus target are identical in both directions. The existing PTE
       test requires a writable, user-accessible page with A/D already set,
       so a read cannot populate an entry that would skip a first dirty-bit
       update or a write permission check. */
    read_ok = (read_mapping[((pte & ~0xfff) & rammask) >> MEM_GRANULARITY_BITS] == map) &&
              (mem_phys_exec(read_mapping_bus[ra >> MEM_GRANULARITY_BITS], ra, 2) == host) &&
              (mem_phys_exec(read_mapping_bus[ra >> MEM_GRANULARITY_BITS], ra | 0xffe, 2) == host + 0xffe);
    if (read && !read_ok)
        goto done;

    e->epoch    = mem_ap_epoch;
    e->read_ok  = read_ok;
    e->tag      = (addr >> 12) | MEM_AP_VALID;
    e->gen      = mem_mapping_gen;
    e->host     = (uintptr_t) host - (addr & ~0xfff);
    e->pde_ptr  = pde_ptr;
    e->pte_ptr  = pte_ptr;
    e->gart_ptr = gart_ptr;
    e->gart_gen = gart_gen;
    e->pde      = pde;
    e->pte      = pte;
    e->gart     = gart;
    e->ra       = ra;
    {
        const uint32_t vpg = addr >> 12;
        if (vpg < mem_ap_min_pg)
            mem_ap_min_pg = vpg;
        if (vpg > mem_ap_max_pg)
            mem_ap_max_pg = vpg;
    }
    mem_ap_used = 1;
    filled      = 1;
    if (!mem_agp_gart_watch_ok)
        agpgart_get_gart_range(map, &gbase, &glen, &ap_base, &ap_mask);

done:
    mem_mapping_unlock();
    if (filled) {
        if (!mem_agp_gart_watch_ok && (glen > 0u))
            mem_agp_gart_watch(gbase, glen, ap_base, ap_mask);
        mem_ap_install_tlb(e, addr);
    }
}

static void
mem_ap_install_tlb(const mem_ap_entry_t *e, uint32_t addr)
{
    if (!mem_agp_gart_watch_ok || !is_cpu_thread || cpu_state.abrt || cpu_dr_armed
        || mem_held_num || cpl_override || !cpu_use_exec || (cr4 & CR4_PAE))
        return;
#ifdef USE_GDBSTUB
    if (GDBSTUB_WATCHED(addr))
        return;
#endif
    const uint32_t index = addr >> 12;
    const uint32_t ra_pfn = e->ra >> 12;
    if (UNLIKELY((ra_pfn >= pages_sz) || (e->host != ((uintptr_t) &ram[e->ra] - (uintptr_t) (addr & ~0xfffu)))))
        return;
#ifdef USE_DYNAREC
    if (UNLIKELY(mem_page_is_tracked(ra_pfn) || (e->ra == recomp_page) || codegen_in_recompile))
        return;
#else
    if (UNLIKELY(mem_page_is_tracked(ra_pfn)))
        return;
#endif
    if (UNLIKELY(page_lookup[index] != NULL))
        return;

    const uint32_t ap_pa     = e->pte & ~0xfffu;
    if (!mem_agp_gart_watch_ap_pa(ap_pa))
        return;
    int            installed = 0;

    if (writelookup2[index] == (uintptr_t) LOOKUP_INV) {
        if (UNLIKELY(mem_agp_tlb_cnt >= MEM_AGP_TLB_MAX))
            mem_agp_tlb_flush_sw();
        const uint32_t prev_s = writelookup_slot[index];
        int            cur_wln;
        int            reused = 0;
        if ((prev_s < (uint32_t) writel_used) && (writelookup[prev_s] == (int) index)) {
            cur_wln = (int) prev_s;
            reused  = 1;
        } else {
            cur_wln          = writelnext;
            const int old_pg = writelookup[cur_wln];
            if (UNLIKELY(old_pg != -1) && (writelookup_slot[old_pg] == (uint16_t) cur_wln)) {
                if ((uint32_t) old_pg == mmut_hit_w_page)
                    mmut_hit_w = (uintptr_t) LOOKUP_INV;
                page_lookup[old_pg] = NULL;
                writelookup2_clear(old_pg);
            }
            writelookup_slot[index] = (uint16_t) cur_wln;
        }
        writelookup2_set(index, e->host);
        writelookup_ring3[cur_wln] = 1;
        writelookup_meta[cur_wln]  = ap_pa | 1u;
        mem_write_pidx_mask[index >> 16] |= (1ull << ((index >> 10) & 63));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        mem_cr3_shadow_note_insert(index, ap_pa, 0x67u);
#endif
        writelookup[cur_wln] = (int) index;
        if (LIKELY(!reused)) {
            writelnext = (cur_wln + 1) & (MEM_LOOKUP_SIZE - 1);
            if (UNLIKELY(writel_used < MEM_LOOKUP_SIZE))
                writel_used++;
        }
        installed = 1;
    }

    if (e->read_ok && !is_compare && (readlookup2[index] == (uintptr_t) LOOKUP_INV)) {
        if (!installed && UNLIKELY(mem_agp_tlb_cnt >= MEM_AGP_TLB_MAX))
            mem_agp_tlb_flush_sw();
        const uint32_t prev_s = readlookup_slot[index];
        int            cur_rln;
        int            reused = 0;
        if ((prev_s < (uint32_t) readl_used[0]) && (readlookup[prev_s] == (int) index)) {
            cur_rln = (int) prev_s;
            reused  = 1;
        } else {
            cur_rln          = readlnext[0];
            const int old_pg = readlookup[cur_rln];
            if (UNLIKELY(old_pg != (int) 0xffffffff) && (readlookup_slot[old_pg] == (uint16_t) cur_rln)) {
                if ((uint32_t) old_pg == mmut_hit_r_page)
                    mmut_hit_r = (uintptr_t) LOOKUP_INV;
                readlookup2_clear(old_pg);
                codegen_link_epoch_move_cpu();
                readlookup_flags[old_pg] = 0;
            }
            readlookup_slot[index] = (uint16_t) cur_rln;
        }
        readlookup_flags[index] = 0;
        readlookup2_set(index, e->host);
        readlookup[cur_rln]       = (int) index;
        readlookup_ring3[cur_rln] = 1;
        readlookup_meta[cur_rln]  = ap_pa | 1u;
        mem_read_pidx_mask[index >> 16] |= (1ull << ((index >> 10) & 63));
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
        mem_cr3_shadow_note_insert(index, ap_pa, 0x25u);
#endif
        if (LIKELY(!reused)) {
            readlnext[0] = (cur_rln + 1) & (MEM_LOOKUP_SIZE - 1);
            if (UNLIKELY(readl_used[0] < MEM_LOOKUP_SIZE))
                readl_used[0]++;
        }
        installed = 1;
    }

    if (installed) {
        const uint32_t ap_pfn = ap_pa >> 12;
        mem_agp_tlb_vpg[mem_agp_tlb_cnt]    = index;
        mem_agp_tlb_ra[mem_agp_tlb_cnt]     = e->ra;
        mem_agp_tlb_ap_pfn[mem_agp_tlb_cnt] = ap_pfn;
        mem_agp_tlb_pfn_cnt[ap_pfn & MEM_AGP_TLB_HASH_MASK]++;
        mem_agp_tlb_cnt++;
    }
}

static __attribute__((noinline)) void
mem_mmio_w_fill(uint32_t va, uint32_t pa, const mem_mapping_t *map, uint32_t ring3_ok)
{
    if (cpu_state.abrt || !(cr0 >> 31) || cpu_dr_armed || cpl_override)
        return;

    mem_mapping_lock();
    if (write_mapping[pa >> MEM_GRANULARITY_BITS] == map) {
        const uint32_t      slot = (va >> 12) & (MEM_MMIO_ENTRIES - 1);
        mem_mmio_w_entry_t *e    = &mem_mmio_w[slot];
        e->tag       = (va >> 12) | MEM_MMIO_VALID;
        e->epoch     = atomic_load_explicit(&mem_mmio_w_epoch, memory_order_acquire);
        e->gen       = atomic_load_explicit(&mem_mapping_gen, memory_order_acquire);
        e->phys_base = pa & ~0xfffu;
        e->ring3_ok  = ring3_ok;
        e->write_l   = map->write_l;
        e->write_w   = map->write_w;
        e->write_b   = map->write_b;
        e->priv      = map->priv;
        e->map       = map;
        mem_mmio_w_present[slot >> 6] |= (1ull << (slot & 63));
        {
            const uint32_t pidx = va >> 22;
            mem_mmio_w_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
        }
    }
    mem_mapping_unlock();
}

static __attribute__((noinline)) void
mem_mmio_r_fill(uint32_t va, uint32_t pa, const mem_mapping_t *map, uint32_t ring3_ok)
{
    if (cpu_state.abrt || !(cr0 >> 31) || cpu_dr_armed || cpl_override || mem_a20_reset_line_fetch)
        return;

    mem_mapping_lock();
    if (read_mapping[pa >> MEM_GRANULARITY_BITS] == map) {
        const uint32_t      slot = (va >> 12) & (MEM_MMIO_ENTRIES - 1);
        mem_mmio_r_entry_t *e    = &mem_mmio_r[slot];
        e->tag       = (va >> 12) | MEM_MMIO_VALID;
        e->epoch     = atomic_load_explicit(&mem_mmio_r_epoch, memory_order_acquire);
        e->gen       = atomic_load_explicit(&mem_mapping_gen, memory_order_acquire);
        e->phys_base = pa & ~0xfffu;
        e->ring3_ok  = ring3_ok;
        e->read_l    = map->read_l;
        e->read_w    = map->read_w;
        e->read_b    = map->read_b;
        e->priv      = map->priv;
        e->map       = map;
        mem_mmio_r_present[slot >> 6] |= (1ull << (slot & 63));
        {
            const uint32_t pidx = va >> 22;
            mem_mmio_r_pidx_mask[pidx >> 6] |= (1ull << (pidx & 63));
        }
    }
    mem_mapping_unlock();
}

/* Zero-element-0 bulk REP MOVSD fast path for external MMIO/LFB pages already
   cached in mem_mmio_r[] / mem_mmio_w[]. Caller guarantees all n dwords stay
   within one source page and one destination page with passing segment checks. */
uint32_t
mem_rep_movsl_mmio(uint32_t src_lin, uint32_t dst_lin, uint32_t n)
{
#ifndef USE_GDBSTUB
    if (UNLIKELY(!(cr0 >> 31) || (cr4 & CR4_PAE) || cpu_dr_armed || cpu_state.abrt
                 || cpl_override || mem_a20_reset_line_fetch || mem_held_num || (n == 0u)))
        return 0u;

    const uint32_t  src_pg = src_lin >> 12;
    const uint32_t  dst_pg = dst_lin >> 12;
    const uintptr_t r_ram  = *(volatile uintptr_t *) &readlookup2[src_pg];
    const uintptr_t w_ram  = *(volatile uintptr_t *) &writelookup2[dst_pg];

    if ((r_ram != (uintptr_t) LOOKUP_INV) && (w_ram == (uintptr_t) LOOKUP_INV)) {
        if ((dst_lin & 3u) || (cpu_cyrix_alignment && (src_lin & 3u)))
            return 0u;
        const mem_mmio_w_entry_t *mw = &mem_mmio_w[dst_pg & (MEM_MMIO_ENTRIES - 1)];
        if (LIKELY((mw->tag == (dst_pg | MEM_MMIO_VALID))
                   && (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed))
                   && (mw->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed))
                   && ((CPL != 3) || mw->ring3_ok)
                   && mw->map && mw->map->write_l && mw->map->write_l_run)) {
            const uint32_t dpa = (mw->phys_base | (dst_lin & 0xfffu)) & rammask;
            return mw->map->write_l_run(dpa, (const uint32_t *) (r_ram + (uintptr_t) src_lin), n, mw->priv);
        }
        const mem_ap_entry_t *ap = mem_ap_lookup(dst_lin);
        if (ap) {
            const uint32_t len = n << 2;
            memcpy((void *) (ap->host + (uintptr_t) dst_lin), (const void *) (r_ram + (uintptr_t) src_lin), len);
            mem_phys_written_range(ap->ra | (dst_lin & 0xfffu), len);
            return n;
        }
        return 0u;
    }

    if ((r_ram == (uintptr_t) LOOKUP_INV) && (w_ram != (uintptr_t) LOOKUP_INV)) {
        if ((src_lin & 3u) || (cpu_cyrix_alignment && (dst_lin & 3u)))
            return 0u;
        const mem_mmio_r_entry_t *mr = &mem_mmio_r[src_pg & (MEM_MMIO_ENTRIES - 1)];
        if (LIKELY((mr->tag == (src_pg | MEM_MMIO_VALID))
                   && (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed))
                   && (mr->gen == atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed))
                   && ((CPL != 3) || mr->ring3_ok)
                   && mr->map && mr->map->read_l && mr->map->read_l_run)) {
            const uint32_t spa = (mr->phys_base | (src_lin & 0xfffu)) & rammask;
            return mr->map->read_l_run(spa, (uint32_t *) (w_ram + (uintptr_t) dst_lin), n, mr->priv);
        }
        return 0u;
    }

    if ((r_ram == (uintptr_t) LOOKUP_INV) && (w_ram == (uintptr_t) LOOKUP_INV) && !((src_lin | dst_lin) & 3u)) {
        const uint32_t rslot = src_pg & (MEM_MMIO_ENTRIES - 1);
        const uint32_t wslot = dst_pg & (MEM_MMIO_ENTRIES - 1);
        if (((mem_mmio_r_present[rslot >> 6] >> (rslot & 63)) & 1u)
            && ((mem_mmio_w_present[wslot >> 6] >> (wslot & 63)) & 1u)) {
            const mem_mmio_r_entry_t *mr  = &mem_mmio_r[rslot];
            const mem_mmio_w_entry_t *mw  = &mem_mmio_w[wslot];
            const uint32_t            gen = atomic_load_explicit(&mem_mapping_gen, memory_order_relaxed);
            if ((mr->tag == (src_pg | MEM_MMIO_VALID))
                && (mw->tag == (dst_pg | MEM_MMIO_VALID))
                && (mr->epoch == atomic_load_explicit(&mem_mmio_r_epoch, memory_order_relaxed))
                && (mw->epoch == atomic_load_explicit(&mem_mmio_w_epoch, memory_order_relaxed))
                && (mr->gen == gen) && (mw->gen == gen)
                && ((CPL != 3) || (mr->ring3_ok && mw->ring3_ok))
                && mr->map && (mr->map == mw->map) && mr->map->copy_l_run) {
                const uint32_t spa = (mr->phys_base | (src_lin & 0xfffu)) & rammask;
                const uint32_t dpa = (mw->phys_base | (dst_lin & 0xfffu)) & rammask;
                return mr->map->copy_l_run(dpa, spa, n, mr->priv);
            }
        }
    }
#else
    (void) src_lin;
    (void) dst_lin;
    (void) n;
#endif
    return 0u;
}

/* Where the len bytes at addr are, as the processor would read them, when
   they lie in one granule of plain memory (RAM or ROM behind no handler);
   NULL otherwise, for the caller to read them one at a time. */
const uint8_t *
mem_phys_ptr(uint32_t addr, uint32_t len)
{
    const mem_mapping_t *map = read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint32_t             off;

    if (!len || (len > MEM_GRANULARITY_SIZE) || !cpu_use_exec || (map == NULL) || (map->exec == NULL) ||
        (((addr & MEM_GRANULARITY_MASK) + len) > MEM_GRANULARITY_SIZE))
        return NULL;
    off = (addr - map->base) & map->mask;
    if ((((addr + len - 1) - map->base) & map->mask) != (off + len - 1))
        return NULL; /* a small mirrored mapping wraps inside the granule */
    return mem_phys_exec(map, addr, len);
}

/* The mapping a bus-master read of addr reaches, or NULL. Lets a device
   that masters through another device's aperture (the AGP GART) ask that
   device for a host pointer instead of reading through its handlers. */
const mem_mapping_t *
mem_read_mapping_at(uint32_t addr)
{
    return read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
}

/* A physical read has no linear address and no walk of its own, so on the
   CPU thread it clears both, and a read handler it reaches adds no lookup
   entry from an older walk or access. Device threads (a bus master that
   runs on its own thread) read through here as well. The walk and the
   linear address belong to the CPU thread, which may be in the middle of
   an access when such a read comes, so a device thread leaves them as they
   are, and addreadlookup() adds nothing for it. */
static __inline void
mem_phys_read_start(void)
{
    if (is_cpu_thread) {
        mmu_walk_forget();
        mem_logical_addr = 0xffffffff;
    }
}

uint8_t
mem_readb_phys(uint32_t addr)
{
    mem_mapping_t *map = read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint8_t        ret = 0xff;

    mem_phys_read_start();

    if (map) {
        const uint8_t *p = mem_phys_exec(map, addr, 1);

        if (p)
            ret = *p;
        else if (map->read_b)
            ret = map->read_b(addr, map->priv);
    }

    return ret;
}

uint16_t
mem_readw_phys(uint32_t addr)
{
    mem_mapping_t  *map = read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint16_t        ret;
    const uint16_t *p;

    mem_phys_read_start();

    if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_HBOUND) && (p = (uint16_t *) mem_phys_exec(map, addr, 2))) {
        ret = *p;
    } else if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_HBOUND) && (map && map->read_w))
        ret = map->read_w(addr, map->priv);
    else {
        ret = mem_readb_phys(addr + 1) << 8;
        ret |= mem_readb_phys(addr);
    }

    return ret;
}

uint32_t
mem_readl_phys(uint32_t addr)
{
    mem_mapping_t  *map = read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint32_t        ret;
    const uint32_t *p;

    mem_phys_read_start();

    if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_QBOUND) && (p = (uint32_t *) mem_phys_exec(map, addr, 4))) {
        ret = *p;
    } else if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_QBOUND) && (map && map->read_l))
        ret = map->read_l(addr, map->priv);
    else {
        ret = mem_readw_phys(addr + 2) << 16;
        ret |= mem_readw_phys(addr);
    }

    return ret;
}

void
mem_read_phys(void *dest, uint32_t addr, int transfer_size)
{
    uint8_t  *pb;
    uint16_t *pw;
    uint32_t *pl;

    if (transfer_size == 4) {
        pl  = (uint32_t *) dest;
        *pl = mem_readl_phys(addr);
    } else if (transfer_size == 2) {
        pw  = (uint16_t *) dest;
        *pw = mem_readw_phys(addr);
    } else if (transfer_size == 1) {
        pb  = (uint8_t *) dest;
        *pb = mem_readb_phys(addr);
    }
}

/* Copy straight from memory, stopping at the first page that cannot be read
   directly. Returns the number of bytes copied. */
uint32_t
mem_read_phys_block(void *dest, uint32_t addr, uint32_t len)
{
    uint8_t *p    = (uint8_t *) dest;
    uint32_t done = 0;

    mem_phys_read_start();

    if (!cpu_use_exec)
        return 0;

    while (done < len) {
        const mem_mapping_t *map   = read_mapping_bus[addr >> MEM_GRANULARITY_BITS];
        uint32_t             chunk = MEM_GRANULARITY_SIZE - (addr & MEM_GRANULARITY_MASK);
        uint32_t             off;

        if (chunk > (len - done))
            chunk = len - done;
        if (!map || !map->exec)
            break;
        off = (addr - map->base) & map->mask;
        if (((map->mask - off) < (chunk - 1)) || !mem_phys_exec(map, addr, chunk))
            break;

        memcpy(p + done, &(map->exec[off]), chunk);
        addr += chunk;
        done += chunk;
    }

    return done;
}

static void mem_phys_written_range(uint32_t addr, uint32_t len);

/* Sets bits in a page's dirty_mask or in a word of its byte_dirty_mask. */
static __inline void
mem_mark_dirty(uint64_t *word, uint64_t bits)
{
    if (bits & ~*word) {
        *word |= bits;
        codegen_link_epoch_move();
    }
}

/* A write of 1 to 4 bytes inside one 64-byte chunk, the device writes that
   come one at a time, marked without the loop: the same dirty bits and the
   same evict list test as mem_phys_written_range(). */
inline void
mem_phys_written(uint32_t addr, uint32_t len)
{
    uint32_t lo = addr & PAGE_BYTE_MASK_MASK;

    if ((len == 0) || (len > 4) || ((lo + len) > (PAGE_BYTE_MASK_MASK + 1))) {
        mem_phys_written_range(addr, len);
        return;
    }
    if ((addr >> 12) < pages_sz) {
        const uint32_t pfn = addr >> 12;
#ifdef USE_DYNAREC
        if (LIKELY(!mem_page_is_tracked(pfn) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile))
            return;
#else
        if (LIKELY(!mem_page_is_tracked(pfn)))
            return;
#endif
        page_t *page = &pages[pfn];
        mem_pt_on_write(pfn);
        mem_gart_on_write_range(addr, len);

        if ((page->mem != NULL) && (page->mem != page_ff) && (page->byte_dirty_mask != NULL)) {
            uint32_t c     = (addr >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;
            uint64_t mask  = (uint64_t) 1 << c;
            uint64_t bytes = (((uint64_t) 1 << len) - 1) << lo;

            mem_mark_dirty(&page->dirty_mask, mask);
            mem_page_dirty_set(page->dirty_bit);
            mem_mark_dirty(&page->byte_dirty_mask[c], bytes);
            if ((page->code_present_mask & mask) || (page->byte_code_present_mask[c] & bytes))
                page_on_code_write(page);
        } else if (page->mem == page_ff) {
            uint64_t mask = (uint64_t) 1 << ((addr >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK);

            mem_mark_dirty(&page->dirty_mask, mask);
            if (page->code_present_mask & mask)
                page_on_code_write(page);
        }
    }
}

/* A physical write has no linear address, so on the CPU thread it drops
   the current one, and a write handler it reaches adds no lookup entry
   from an older access. The linear address belongs to the CPU thread,
   which may be in the middle of an access, so a write made from any
   other thread leaves it as it is, and addwritelookup() adds nothing for
   it. That is the only part of a physical write that is safe off the
   CPU thread: the dirty marking and code invalidation that follow are
   not synchronized, so device writes to guest memory belong on the CPU
   thread. */
static __inline void
mem_phys_write_start(void)
{
    if (is_cpu_thread)
        mem_logical_addr = 0xffffffff;
}

void
mem_writeb_phys(uint32_t addr, uint8_t val)
{
    mem_mapping_t *map = write_mapping_bus[addr >> MEM_GRANULARITY_BITS];

    mem_phys_write_start();

    if (map) {
        uint8_t *p = mem_phys_exec(map, addr, 1);

        if (p)
            *p = val;
        else if (map->write_b)
            map->write_b(addr, val, map->priv);
        mem_phys_written(addr, 1);
    }
}

void
mem_writew_phys(uint32_t addr, uint16_t val)
{
    mem_mapping_t *map = write_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint16_t      *p;

    mem_phys_write_start();

    if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_HBOUND) && (p = (uint16_t *) mem_phys_exec(map, addr, 2))) {
        *p = val;
        mem_phys_written(addr, 2);
    } else if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_HBOUND) && (map && map->write_w)) {
        map->write_w(addr, val, map->priv);
        mem_phys_written(addr, 2);
    } else {
        mem_writeb_phys(addr, val & 0xff);
        mem_writeb_phys(addr + 1, (val >> 8) & 0xff);
    }
}

void
mem_writel_phys(uint32_t addr, uint32_t val)
{
    mem_mapping_t *map = write_mapping_bus[addr >> MEM_GRANULARITY_BITS];
    uint32_t      *p;

    mem_phys_write_start();

    if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_QBOUND) && (p = (uint32_t *) mem_phys_exec(map, addr, 4))) {
        *p = val;
        mem_phys_written(addr, 4);
    } else if (((addr & MEM_GRANULARITY_MASK) <= MEM_GRANULARITY_QBOUND) && (map && map->write_l)) {
        map->write_l(addr, val, map->priv);
        mem_phys_written(addr, 4);
    } else {
        mem_writew_phys(addr, val & 0xffff);
        mem_writew_phys(addr + 2, (val >> 16) & 0xffff);
    }
}

static __inline int mem_mapping_access_allowed(uint32_t flags, uint16_t access);

/* The mapping the processor reaches at addr with SMM on or off, worked out
   from the mapping list as mem_mapping_recalc() would, for the state the
   tables are not in now. */
static mem_mapping_t *
mem_mapping_find_cpu(uint32_t addr, int smm, int write)
{
    uint32_t       mask  = cpu_16bitbus ? (is6117 ? 0x03ffffff : 0x00ffffff) : 0xffffffff;
    uint32_t       g     = addr >> MEM_GRANULARITY_BITS;
    uint16_t       access;
    mem_mapping_t *found = NULL;

    if (write && _mem_wp[g])
        return NULL;
    access = write ? _mem_state[g].states[smm].w : _mem_state[g].states[smm].r;

    for (mem_mapping_t *map = base_mapping; map != NULL; map = map->next) {
        uint64_t a  = (uint64_t) ((addr & ~(map->base_ignore & mask)) & ~MEM_GRANULARITY_MASK);
        uint64_t lo = (uint64_t) map->base & ~MEM_GRANULARITY_MASK;
        int      has;

        if (!map->enable || (a < lo) || (a >= ((uint64_t) map->base + map->size)))
            continue;
        has = write ? (map->write_b || map->write_w || map->write_l) : (map->read_b || map->read_w || map->read_l);
        if (has && mem_mapping_access_allowed(map->flags, access))
            found = map;
    }

    return found;
}

static mem_mapping_t *
mem_view_mapping(int view, uint32_t addr, int write)
{
    uint32_t g = addr >> MEM_GRANULARITY_BITS;
    int      smm_now = !!in_smm;

    switch (view) {
        case MEM_VIEW_BUS:
            return write ? write_mapping_bus[g] : read_mapping_bus[g];
        case MEM_VIEW_CPU_NORMAL:
        case MEM_VIEW_CPU_SMM:
            if ((view == MEM_VIEW_CPU_SMM) != smm_now)
                return mem_mapping_find_cpu(addr, view == MEM_VIEW_CPU_SMM, write);
            fallthrough;
        default:
            return write ? write_mapping[g] : read_mapping[g];
    }
}

/* An access of 1, 2 or 4 bytes as one side of the machine sees memory: the
   bus (DMA and bus masters, what mem_readb_phys() reads), or the processor,
   as it is now or with SMM on or off. It goes through the mapping's
   handlers, as the processor's own accesses do: a mapping's exec pointer
   with its mask is not right for every address in it (SMRAM's mask is 0,
   say). A wider access the mapping cannot take whole, or one that crosses a
   granule, is split as the CPU would split it. For debuggers and the
   automation socket. */
uint32_t
mem_view_read(int view, uint32_t addr, int width)
{
    const mem_mapping_t *map = mem_view_mapping(view, addr, 0);
    uint32_t             off = addr & MEM_GRANULARITY_MASK;

    mem_logical_addr = 0xffffffff;

    if (width > 1) {
        int whole = (width == 4) ? (off <= MEM_GRANULARITY_QBOUND) : (off <= MEM_GRANULARITY_HBOUND);

        if (whole && map && (width == 4) && map->read_l)
            return map->read_l(addr, map->priv);
        if (whole && map && (width == 2) && map->read_w)
            return map->read_w(addr, map->priv);

        width >>= 1;
        return mem_view_read(view, addr, width) | (mem_view_read(view, addr + width, width) << (width << 3));
    }

    if (!map)
        return 0xff;
    if (map->read_b)
        return map->read_b(addr, map->priv);
    if (map->exec)
        return map->exec[(addr - map->base) & map->mask];
    return 0xff;
}

void
mem_view_write(int view, uint32_t addr, uint32_t val, int width)
{
    const mem_mapping_t *map = mem_view_mapping(view, addr, 1);
    uint32_t             off = addr & MEM_GRANULARITY_MASK;

    mem_logical_addr = 0xffffffff;

    if (width > 1) {
        int whole = (width == 4) ? (off <= MEM_GRANULARITY_QBOUND) : (off <= MEM_GRANULARITY_HBOUND);

        if (whole && map && (width == 4) && map->write_l) {
            map->write_l(addr, val, map->priv);
            mem_phys_written(addr, 4);
        } else if (whole && map && (width == 2) && map->write_w) {
            map->write_w(addr, val, map->priv);
            mem_phys_written(addr, 2);
        } else {
            width >>= 1;
            mem_view_write(view, addr, val & ((1u << (width << 3)) - 1), width);
            mem_view_write(view, addr + width, val >> (width << 3), width);
        }
        return;
    }

    /* A mapping with no byte handler (ROM) ignores the write, as it does
       the processor's. */
    if (map && map->write_b) {
        map->write_b(addr, val, map->priv);
        mem_phys_written(addr, 1);
    }
}

void
mem_write_phys(void *src, uint32_t addr, int transfer_size)
{
    const uint8_t  *pb;
    const uint16_t *pw;
    const uint32_t *pl;

    if (transfer_size == 4) {
        pl = (uint32_t *) src;
        mem_writel_phys(addr, *pl);
    } else if (transfer_size == 2) {
        pw = (uint16_t *) src;
        mem_writew_phys(addr, *pw);
    } else if (transfer_size == 1) {
        pb = (uint8_t *) src;
        mem_writeb_phys(addr, *pb);
    }
}

/* Copy straight to memory, stopping at the first page that cannot be written
   directly. Returns the number of bytes copied. */
uint32_t
mem_write_phys_block(const void *src, uint32_t addr, uint32_t len)
{
    const uint8_t *p    = (const uint8_t *) src;
    uint32_t       done = 0;

    mem_phys_write_start();

    if (!cpu_use_exec)
        return 0;

    while (done < len) {
        const mem_mapping_t *map   = write_mapping_bus[addr >> MEM_GRANULARITY_BITS];
        uint32_t             chunk = MEM_GRANULARITY_SIZE - (addr & MEM_GRANULARITY_MASK);
        uint32_t             off;

        if (chunk > (len - done))
            chunk = len - done;
        if (!map || !map->exec)
            break;
        off = (addr - map->base) & map->mask;
        if (((map->mask - off) < (chunk - 1)) || !mem_phys_exec(map, addr, chunk))
            break;

        memcpy(&(map->exec[off]), p + done, chunk);
        mem_phys_written_range(addr, chunk);
        addr += chunk;
        done += chunk;
    }

    return done;
}

uint8_t
mem_read_ram(uint32_t addr, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Read  B       %02X from %08X\n", ram[addr], addr);
#endif

    if (is_pcjr)
        pcjr_waitstates(NULL);

    if (cpu_use_exec)
        addreadlookup(mem_logical_addr, addr);

    return ram[addr];
}

uint16_t
mem_read_ramw(uint32_t addr, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Read  W     %04X from %08X\n", *(uint16_t *) &ram[addr], addr);
#endif

    if (cpu_use_exec)
        addreadlookup(mem_logical_addr, addr);

    return *(uint16_t *) &ram[addr];
}

uint32_t
mem_read_raml(uint32_t addr, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Read  L %08X from %08X\n", *(uint32_t *) &ram[addr], addr);
#endif

    if (cpu_use_exec)
        addreadlookup(mem_logical_addr, addr);

    return *(uint32_t *) &ram[addr];
}

static inline int
page_index(page_t *page)
{
    return ((uintptr_t) page - (uintptr_t) pages) / sizeof(page_t);
}

void
page_add_to_evict_list(page_t *page)
{
    pages[purgable_page_list_head].evict_prev = page_index(page);
    page->evict_next                          = purgable_page_list_head;
    page->evict_prev                          = 0;
    purgable_page_list_head                   = pages[purgable_page_list_head].evict_prev;
    purgeable_page_count++;
}

void
page_remove_from_evict_list(page_t *page)
{
    if (!page_in_evict_list(page))
        fatal("page_remove_from_evict_list: not in evict list!\n");
    if (page->evict_prev)
        pages[page->evict_prev].evict_next = page->evict_next;
    else
        purgable_page_list_head = page->evict_next;
    if (page->evict_next)
        pages[page->evict_next].evict_prev = page->evict_prev;
    page->evict_prev = EVICT_NOT_IN_LIST;
    purgeable_page_count--;
}

void
page_on_code_write(page_t *page)
{
    if (!page_in_evict_list(page))
        page_add_to_evict_list(page);
#ifdef USE_DYNAREC
    cpu_state.chain_stop = INT32_MAX;
    if (!page->smc_queued)
        codegen_smc_queue_add((uint32_t) (page - pages));
#endif
}

void
mem_write_ramb_page(uint32_t addr, uint8_t val, page_t *page)
{
    if (page == NULL)
        return;

#    ifdef USE_DYNAREC
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != page->mem[addr & 0xfff]) || codegen_in_recompile) {
#    else
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != page->mem[addr & 0xfff])) {
#    endif
        uint64_t mask        = (uint64_t) 1 << ((addr >> PAGE_MASK_SHIFT) & PAGE_MASK_MASK);
        int      byte_offset = (addr >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;
        uint64_t byte_mask   = (uint64_t) 1 << (addr & PAGE_BYTE_MASK_MASK);

        const uint32_t pfn = (uint32_t) (page - pages);
        page->mem[addr & 0xfff] = val;
        mem_pt_on_write(pfn);
        mem_gart_on_write_range((pfn << 12) | (addr & 0xfffu), 1u);
        mem_mark_dirty(&page->dirty_mask, mask);
        mem_page_dirty_set(page->dirty_bit);
        mem_mark_dirty(&page->byte_dirty_mask[byte_offset], byte_mask);
        if ((page->code_present_mask & mask) || (page->byte_code_present_mask[byte_offset] & byte_mask))
            page_on_code_write(page);
    }
}

void
mem_write_ramw_page(uint32_t addr, uint16_t val, page_t *page)
{
    if (page == NULL)
        return;

#    ifdef USE_DYNAREC
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != *(uint16_t *) &page->mem[addr & 0xfff]) || codegen_in_recompile) {
#    else
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != *(uint16_t *) &page->mem[addr & 0xfff])) {
#    endif
        uint64_t mask        = (uint64_t) 1 << ((addr >> PAGE_MASK_SHIFT) & PAGE_MASK_MASK);
        int      byte_offset = (addr >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;
        uint64_t byte_mask   = (uint64_t) 1 << (addr & PAGE_BYTE_MASK_MASK);
        int      hit_code    = 0;

        if ((addr & PAGE_BYTE_MASK_MASK) == PAGE_BYTE_MASK_MASK)
            mask |= (mask << 1);
        const uint32_t pfn = (uint32_t) (page - pages);
        *(uint16_t *) &page->mem[addr & 0xfff] = val;
        mem_pt_on_write(pfn);
        mem_gart_on_write_range((pfn << 12) | (addr & 0xfffu), 2u);
        mem_mark_dirty(&page->dirty_mask, mask);
        mem_page_dirty_set(page->dirty_bit);
        if (page->code_present_mask & mask)
            hit_code = 1;
        if ((addr & PAGE_BYTE_MASK_MASK) == PAGE_BYTE_MASK_MASK) {
            mem_mark_dirty(&page->byte_dirty_mask[byte_offset + 1], 1);
            if (page->byte_code_present_mask[byte_offset + 1] & 1)
                hit_code = 1;
        } else
            byte_mask |= (byte_mask << 1);

        mem_mark_dirty(&page->byte_dirty_mask[byte_offset], byte_mask);

        if (page->byte_code_present_mask[byte_offset] & byte_mask)
            hit_code = 1;
        if (hit_code)
            page_on_code_write(page);
    }
}

void
mem_write_raml_page(uint32_t addr, uint32_t val, page_t *page)
{
    if (page == NULL)
        return;

#    ifdef USE_DYNAREC
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != *(uint32_t *) &page->mem[addr & 0xfff]) || codegen_in_recompile) {
#    else
    if ((page->mem == NULL) || (page->mem == page_ff) || (val != *(uint32_t *) &page->mem[addr & 0xfff])) {
#    endif
        uint64_t mask        = (uint64_t) 1 << ((addr >> PAGE_MASK_SHIFT) & PAGE_MASK_MASK);
        int      byte_offset = (addr >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;
        uint64_t byte_mask   = (uint64_t) 0xf << (addr & PAGE_BYTE_MASK_MASK);
        int      hit_code    = 0;

        if ((addr & PAGE_BYTE_MASK_MASK) > (PAGE_BYTE_MASK_MASK - 3))
            mask |= (mask << 1);
        const uint32_t pfn = (uint32_t) (page - pages);
        *(uint32_t *) &page->mem[addr & 0xfff] = val;
        mem_pt_on_write(pfn);
        mem_gart_on_write_range((pfn << 12) | (addr & 0xfffu), 4u);
        mem_mark_dirty(&page->dirty_mask, mask);
        mem_page_dirty_set(page->dirty_bit);
        mem_mark_dirty(&page->byte_dirty_mask[byte_offset], byte_mask);
        if ((page->code_present_mask & mask) || (page->byte_code_present_mask[byte_offset] & byte_mask))
            hit_code = 1;
        if ((addr & PAGE_BYTE_MASK_MASK) > (PAGE_BYTE_MASK_MASK - 3)) {
            uint32_t byte_mask_2 = 0xf >> (4 - (addr & 3));

            mem_mark_dirty(&page->byte_dirty_mask[byte_offset + 1], byte_mask_2);
            if (page->byte_code_present_mask[byte_offset + 1] & byte_mask_2)
                hit_code = 1;
        }
        if (hit_code)
            page_on_code_write(page);
    }
}

static void
mem_pt_watch_disarm_one(uint32_t pt_pfn)
{
    if (UNLIKELY((mem_pt_watch_bm == NULL) || (pt_pfn >= mem_page_tracked_sz)))
        return;

    const uint64_t bit = 1ull << (pt_pfn & 63u);
    if (mem_pt_watch_bm[pt_pfn >> 6] & bit) {
        mem_pt_watch_bm[pt_pfn >> 6] &= ~bit;
        mem_pt_dirty_bm[pt_pfn >> 6] &= ~bit;
        if (mem_pt_watched_cnt > 0u)
            mem_pt_watched_cnt--;
    }
    mem_fastmem_pt_note_write(pt_pfn);
    if (pages[pt_pfn].write_b == mem_write_pt_ramb_page)
        pages[pt_pfn].write_b = mem_write_ramb_page;
    if (pages[pt_pfn].write_w == mem_write_pt_ramw_page)
        pages[pt_pfn].write_w = mem_write_ramw_page;
    if (pages[pt_pfn].write_l == mem_write_pt_raml_page)
        pages[pt_pfn].write_l = mem_write_raml_page;
    mem_page_track_update(pt_pfn);
    mem_flush_write_page(pt_pfn << 12, 0);
}

static int
mem_pt_is_actively_shadowed(uint32_t pfn)
{
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    if (!mem_cr3_shadow_ready)
        return 0;
    for (uint32_t s = 0; s < mem_cr3_shadow_used; s++) {
        const uint32_t spde = mem_cr3_shadow_pde[s];
        if ((spde != 0u) && (spde != 0xffffffffu) && ((spde >> 12) == pfn)) {
            const uint32_t pidx = mem_cr3_slot_pidx[s];
            if ((pidx < 1024u) && mem_cr3_cache_ready && (mem_cr3_prev_pd[pidx] == spde))
                return 1;
            /* Stale shadow slot from an older CR3: drop it so revalidation resyncs if needed. */
            mem_cr3_shadow_pde[s] = 0xffffffffu;
        }
    }
    for (uint32_t w = 0; w < 16u; w++) {
        uint64_t mm = mem_mmio_r_pidx_mask[w] | mem_mmio_w_pidx_mask[w];
        while (mm) {
            const uint32_t bit  = (uint32_t) __builtin_ctzll(mm);
            const uint32_t pidx = (w << 6) | bit;
            const uint32_t mpde = mem_mmio_prev_pde[pidx];

            mm &= mm - 1u;
            if ((mpde != 0xffffffffu) && ((mpde >> 12) == pfn)) {
                if (mem_cr3_cache_ready && (mem_cr3_prev_pd[pidx] == mpde))
                    return 1;
                mem_mmio_prev_pde[pidx] = 0xffffffffu;
            }
        }
    }
#else
    (void) pfn;
#endif
    return 0;
}

#ifdef USE_FASTMEM
const uint32_t *
mem_fastmem_pt_ptr(uint32_t phys_addr)
{
    uint8_t *b = mem_exec_ptr_fast(phys_addr);
    if (b == NULL)
        return NULL;
    return (const uint32_t *) (b + (phys_addr & (MEM_GRANULARITY_SIZE - 1u)));
}

int
mem_fastmem_pt_watch_check_arm(uint32_t pt_pfn)
{
    if (UNLIKELY((mem_pt_watch_bm == NULL) || (pt_pfn < 256u) || (pt_pfn >= mem_page_tracked_sz)))
        return 0;

    const uint64_t bit = 1ull << (pt_pfn & 63u);
    if ((mem_pt_watch_bm[pt_pfn >> 6] & bit) && (pages[pt_pfn].write_l == mem_write_pt_raml_page))
        return 1;

    if (mem_pt_watch_arm_one(pt_pfn))
        mem_flush_write_page(pt_pfn << 12, 0);
    return 0;
}

int
mem_fastmem_pfn_is_writable_ram(uint32_t pfn)
{
    if (mem_page_is_tracked(pfn))
        return 0;
    const uint32_t g = pfn >> (MEM_GRANULARITY_BITS - 12);
    if (UNLIKELY((g >= MEM_MAPPINGS_NO)
                 || !((mem_exec_ram_bitmap[g >> 6] >> (g & 63u)) & 1u)
                 || (read_mapping[g] == NULL)
                 || (read_mapping[g] != write_mapping[g])
                 || _mem_wp[g]))
        return 0;
    return 1;
}

int
mem_fastmem_agp_check(uint32_t ap_pa, uint64_t ram_off)
{
    if (!mem_agp_gart_watch_ok || !is_cpu_thread)
        return 0;
    if ((ram_off & 0xfffULL) || (ram_off >= 0x100000000ULL))
        return 0;

    const uint32_t pa_masked = (ap_pa & ~0xfffu) & rammask;
    const uint32_t g         = pa_masked >> MEM_GRANULARITY_BITS;
    if (UNLIKELY(g >= MEM_MAPPINGS_NO))
        return 0;

    int ok = 0;
    mem_mapping_lock();
    const mem_mapping_t *wmap = write_mapping[g];
    if ((wmap != NULL) && agpgart_is_aperture(wmap) && (read_mapping[g] == wmap)) {
        _Atomic uint32_t *gart_gen = NULL;
        uint32_t          gart     = 0u;
        uint32_t          ra       = 0u;

        if (agpgart_cpu_entry(wmap, pa_masked, &gart_gen, &gart, &ra) != NULL) {
            ra &= ~0xfffu;
            if ((uint64_t) ra == ram_off) {
                const uint32_t rg = ra >> MEM_GRANULARITY_BITS;
                if ((rg < MEM_MAPPINGS_NO)
                    && (mem_phys_exec(write_mapping_bus[rg], ra, 1) == &ram[ra])
                    && (mem_phys_exec(write_mapping_bus[rg], ra | 0xffc, 4) == &ram[ra | 0xffc])
                    && (mem_phys_exec(read_mapping_bus[rg], ra, 2) == &ram[ra])
                    && (mem_phys_exec(read_mapping_bus[rg], ra | 0xffe, 2) == &ram[ra | 0xffe]))
                    ok = 1;
            }
        }
    }
    mem_mapping_unlock();
    if (ok && !mem_agp_gart_watch_ap_pa(pa_masked))
        ok = 0;
    return ok;
}

int
mem_fastmem_evict_stale_tlb(uint32_t vpage, int is_write)
{
    if (!is_cpu_thread || mem_held_num || is_compare || (vpage >= 1048576u))
        return 0;

    if (is_write) {
        if (writelookup2[vpage] == (uintptr_t) LOOKUP_INV)
            return 0;
        if (mmut_hit_w_page == vpage)
            mmut_hit_w = (uintptr_t) LOOKUP_INV;
        writelookup2_clear(vpage);
        return 1;
    }

    if (readlookup2[vpage] == (uintptr_t) LOOKUP_INV)
        return 0;
    if (mmut_hit_r_page == vpage)
        mmut_hit_r = (uintptr_t) LOOKUP_INV;
    if (mmut_hit_r2_page == vpage)
        mmut_hit_r2 = (uintptr_t) LOOKUP_INV;
    readlookup2_clear(vpage);
    readlookup_flags[vpage] = 0;
    codegen_link_epoch_move_cpu();
    return 1;
}
#endif

static inline int
mem_pt_is_actively_shadowed_fast(uint32_t pfn)
{
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    const uint32_t idx = pfn & 63u;
    if (LIKELY((mem_pt_active_cache[idx].pfn == pfn)
               && (mem_pt_active_cache[idx].epoch == mem_cr3_shadow_epoch)))
        return 1;
    if (mem_pt_is_actively_shadowed(pfn)) {
        mem_pt_active_cache[idx].pfn   = pfn;
        mem_pt_active_cache[idx].epoch = mem_cr3_shadow_epoch;
        return 1;
    }
    return 0;
#else
    return mem_pt_is_actively_shadowed(pfn);
#endif
}

static void
mem_write_pt_ramb_page(uint32_t addr, uint8_t val, page_t *page)
{
    const uint32_t pfn = (uint32_t) (page - pages);

    if (UNLIKELY(!mem_pt_is_actively_shadowed_fast(pfn)))
        mem_pt_watch_disarm_one(pfn);
    else
        mem_pt_on_write(pfn);
    mem_write_ramb_page(addr, val, page);
}

static void
mem_write_pt_ramw_page(uint32_t addr, uint16_t val, page_t *page)
{
    const uint32_t pfn = (uint32_t) (page - pages);

    if (UNLIKELY(!mem_pt_is_actively_shadowed_fast(pfn)))
        mem_pt_watch_disarm_one(pfn);
    else
        mem_pt_on_write(pfn);
    mem_write_ramw_page(addr, val, page);
}

static void
mem_write_pt_raml_page(uint32_t addr, uint32_t val, page_t *page)
{
    const uint32_t pfn = (uint32_t) (page - pages);

    if (UNLIKELY(!mem_pt_is_actively_shadowed_fast(pfn)))
        mem_pt_watch_disarm_one(pfn);
    else
        mem_pt_on_write(pfn);
    mem_write_raml_page(addr, val, page);
}

static __attribute__((noinline)) void
mem_write_gart_ramb_page(uint32_t addr, uint8_t val, page_t *page)
{
    mem_write_ramb_page(addr, val, page);
}

static __attribute__((noinline)) void
mem_write_gart_ramw_page(uint32_t addr, uint16_t val, page_t *page)
{
    mem_write_ramw_page(addr, val, page);
}

static __attribute__((noinline)) void
mem_write_gart_raml_page(uint32_t addr, uint32_t val, page_t *page)
{
    mem_write_raml_page(addr, val, page);
}

/* A device or the emulator wrote len bytes of RAM at physical addr straight
   to memory, or of device memory a mapping's exec lets code run from: mark
   them dirty as a processor write would, so that code compiled from them is
   not run again. A real processor snoops every write to memory, not only
   its own. */
static void
mem_phys_written_range(uint32_t addr, uint32_t len)
{
    while (len) {
        uint32_t off = addr & 0xfff;
        uint32_t n   = 0x1000 - off;

        if (n > len)
            n = len;
        if ((addr >> 12) < pages_sz) {
            const uint32_t pfn = addr >> 12;
#ifdef USE_DYNAREC
            if (LIKELY(!mem_page_is_tracked(pfn) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile)) {
                addr += n;
                len -= n;
                continue;
            }
#else
            if (LIKELY(!mem_page_is_tracked(pfn))) {
                addr += n;
                len -= n;
                continue;
            }
#endif
            page_t *page = &pages[pfn];
            mem_pt_on_write(pfn);
            mem_gart_on_write_range(addr, n);

            if ((page->mem != NULL) && (page->mem != page_ff) && (page->byte_dirty_mask != NULL)) {
                uint32_t first = off >> PAGE_BYTE_MASK_SHIFT;
                uint32_t last  = (off + n - 1) >> PAGE_BYTE_MASK_SHIFT;
                int      code  = 0;

                for (uint32_t c = first; c <= last; c++) {
                    uint32_t lo    = (c == first) ? (off & PAGE_BYTE_MASK_MASK) : 0;
                    uint32_t hi    = (c == last) ? ((off + n - 1) & PAGE_BYTE_MASK_MASK) : PAGE_BYTE_MASK_MASK;
                    uint64_t bytes = (UINT64_MAX >> (PAGE_BYTE_MASK_MASK - hi)) & (UINT64_MAX << lo);
                    uint64_t mask  = (uint64_t) 1 << c;

                    mem_mark_dirty(&page->dirty_mask, mask);
                    mem_mark_dirty(&page->byte_dirty_mask[c], bytes);
                    if ((page->code_present_mask & mask) || (page->byte_code_present_mask[c] & bytes))
                        code = 1;
                }
                mem_page_dirty_set(page->dirty_bit);
                if (code)
                    page_on_code_write(page);
            } else if (page->mem == page_ff) {
                /* Device memory code runs from (its mapping's exec), which
                   has no byte masks: its blocks go by the 64-byte chunk. */
                uint64_t mask = (UINT64_MAX >> (63 - ((off + n - 1) >> PAGE_BYTE_MASK_SHIFT))) & (UINT64_MAX << (off >> PAGE_BYTE_MASK_SHIFT));

                mem_mark_dirty(&page->dirty_mask, mask);
                if (page->code_present_mask & mask)
                    page_on_code_write(page);
            }
        }
        addr += n;
        len -= n;
    }
}

/* Whether code was compiled from any of the len bytes of RAM at physical
   addr, in blocks tracked by word or by byte. A device that writes RAM
   straight to memory checks this before mem_phys_written(). */
int
mem_phys_has_code(uint32_t addr, uint32_t len)
{
    while (len) {
        uint32_t off = addr & 0xfff;
        uint32_t n   = 0x1000 - off;

        if (n > len)
            n = len;
        if ((addr >> 12) < pages_sz) {
            const page_t *page = &pages[addr >> 12];

            if ((page->mem != NULL) && (page->mem != page_ff) && (page->byte_code_present_mask != NULL)) {
                uint32_t first = off >> PAGE_BYTE_MASK_SHIFT;
                uint32_t last  = (off + n - 1) >> PAGE_BYTE_MASK_SHIFT;

                for (uint32_t c = first; c <= last; c++) {
                    uint32_t lo    = (c == first) ? (off & PAGE_BYTE_MASK_MASK) : 0;
                    uint32_t hi    = (c == last) ? ((off + n - 1) & PAGE_BYTE_MASK_MASK) : PAGE_BYTE_MASK_MASK;
                    uint64_t bytes = (UINT64_MAX >> (PAGE_BYTE_MASK_MASK - hi)) & (UINT64_MAX << lo);

                    if ((page->code_present_mask & ((uint64_t) 1 << c)) || (page->byte_code_present_mask[c] & bytes))
                        return 1;
                }
            }
        }
        addr += n;
        len -= n;
    }

    return 0;
}

void
mem_write_ram(uint32_t addr, uint8_t val, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Write B       %02X to   %08X\n", val, addr);
#endif
    if (is_pcjr)
        pcjr_waitstates(NULL);

    if (cpu_use_exec) {
        addwritelookup(mem_logical_addr, addr);
#ifdef USE_DYNAREC
        if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile))
            ram[addr] = val;
        else
#endif
            mem_write_ramb_page(addr, val, &pages[addr >> 12]);
    } else
        ram[addr] = val;
}

void
mem_write_ramw(uint32_t addr, uint16_t val, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Write W     %04X to   %08X\n", val, addr);
#endif
    if (cpu_use_exec) {
        addwritelookup(mem_logical_addr, addr);
#ifdef USE_DYNAREC
        if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile))
            *(uint16_t *) &ram[addr] = val;
        else
#endif
            mem_write_ramw_page(addr, val, &pages[addr >> 12]);
    } else
        *(uint16_t *) &ram[addr] = val;
}

void
mem_write_raml(uint32_t addr, uint32_t val, UNUSED(void *priv))
{
#ifdef ENABLE_MEM_LOG
    if ((addr >= 0xa0000) && (addr <= 0xbffff))
        mem_log("Write L %08X to   %08X\n", val, addr);
#endif
    if (cpu_use_exec) {
        addwritelookup(mem_logical_addr, addr);
#ifdef USE_DYNAREC
        if (LIKELY(!mem_page_is_tracked(addr >> 12) && ((addr & ~0xfffu) != recomp_page) && !codegen_in_recompile))
            *(uint32_t *) &ram[addr] = val;
        else
#endif
            mem_write_raml_page(addr, val, &pages[addr >> 12]);
    } else
        *(uint32_t *) &ram[addr] = val;
}

static uint8_t
mem_read_remapped(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return ram[addr];
}

static uint16_t
mem_read_remappedw(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return *(uint16_t *) &ram[addr];
}

static uint32_t
mem_read_remappedl(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return *(uint32_t *) &ram[addr];
}

static uint8_t
mem_read_remapped2(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return ram[addr];
}

static uint16_t
mem_read_remappedw2(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return *(uint16_t *) &ram[addr];
}

static uint32_t
mem_read_remappedl2(uint32_t addr, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec)
        addreadlookup_remapped(mem_logical_addr, oldaddr, addr);
    return *(uint32_t *) &ram[addr];
}

static void
mem_write_remapped(uint32_t addr, uint8_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_ramb_page(addr, val, &pages[oldaddr >> 12]);
    } else
        ram[addr] = val;
}

static void
mem_write_remappedw(uint32_t addr, uint16_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_ramw_page(addr, val, &pages[oldaddr >> 12]);
    } else
        *(uint16_t *) &ram[addr] = val;
}

static void
mem_write_remappedl(uint32_t addr, uint32_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xA0000 + (addr - remap_start_addr);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_raml_page(addr, val, &pages[oldaddr >> 12]);
    } else
        *(uint32_t *) &ram[addr] = val;
}

static void
mem_write_remapped2(uint32_t addr, uint8_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_ramb_page(addr, val, &pages[oldaddr >> 12]);
    } else
        ram[addr] = val;
}

static void
mem_write_remappedw2(uint32_t addr, uint16_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_ramw_page(addr, val, &pages[oldaddr >> 12]);
    } else
        *(uint16_t *) &ram[addr] = val;
}

static void
mem_write_remappedl2(uint32_t addr, uint32_t val, UNUSED(void *priv))
{
    uint32_t oldaddr = addr;
    addr             = 0xD0000 + (addr - remap_start_addr2);
    if (cpu_use_exec) {
        addwritelookup_remapped(mem_logical_addr, oldaddr, addr);
        mem_write_raml_page(addr, val, &pages[oldaddr >> 12]);
    } else
        *(uint32_t *) &ram[addr] = val;
}

void
mem_set_page_byte_masks(page_t *page, uint32_t mask_page)
{
    uint64_t *dirty   = &byte_dirty_mask[mask_page * 64];
    uint64_t *present = &byte_code_present_mask[mask_page * 64];

    /* Every caller sets the page's mem and write handlers right after this:
       the recompiler's direct stores to its chunks (store_fast_mask) assume
       the RAM and handlers they were marked with, so they stop here. */
    page->store_fast_mask = 0;
    page->store_full_mask = 0;
    page->byte_masks_own  = (mask_page == (uint32_t) (page - pages));
    mem_page_track_update((uint32_t) (page - pages));
    if ((page->byte_dirty_mask == dirty) && (page->byte_code_present_mask == present))
        return;

#ifdef USE_DYNAREC
    codegen_invalidate_page_masks(page);
#endif
    page->byte_dirty_mask        = dirty;
    page->byte_code_present_mask = present;
}

/* Point the page entries of base..base+size-1 at RAM from ram_addr (set), or
   back at their own physical addresses: code a chipset runs from RAM at a
   second address is then tracked for self-modification through that page, as
   long as the mapping's writes go through mem_write_ram*_page(). */
void
mem_set_ram_alias(uint32_t base, uint32_t ram_addr, uint32_t size, int set)
{
    if (!set)
        mem_invalidate_range(base, base + size - 1);

    for (uint32_t c = base >> 12; c < ((base + size) >> 12); c++) {
        const uint32_t alias = ram_addr + ((c << 12) - base);
        uint32_t       addr  = set ? alias : (c << 12);

        if (c >= pages_sz)
            break;

        /* A page left with no RAM keeps the byte masks of the RAM it was an
           alias of, as mem_remap_top() does: its own index is past the end
           of the arrays, and code compiled through the alias can still be
           flushed from it. */
        const int backed = ((uint64_t) addr + 0x1000) <= ((uint64_t) mem_size << 10);
        if (!backed)
            addr = (((uint64_t) alias + 0x1000) <= ((uint64_t) mem_size << 10)) ? alias : 0;
        mem_set_page_byte_masks(&pages[c], addr >> 12);
        pages[c].mem     = backed ? &ram[addr] : page_ff;
        pages[c].write_b = mem_write_ramb_page;
        pages[c].write_w = mem_write_ramw_page;
        pages[c].write_l = mem_write_raml_page;
        mem_page_track_update(c);
    }

    if (set)
        mem_invalidate_range(base, base + size - 1);
}

void
mem_invalidate_range(uint32_t start_addr, uint32_t end_addr)
{
    start_addr &= 0xfffff000;
    end_addr &= 0xfffff000;

    page_t *page;

    for (; start_addr <= end_addr; start_addr += 0x1000) {
        if ((start_addr >> 12) >= pages_sz)
            break;
        mem_pt_on_write(start_addr >> 12);

        page = &pages[start_addr >> 12];
        if (page) {
            page->dirty_mask = 0xffffffffffffffffULL;
            mem_page_dirty_set(page->dirty_bit);

            if ((page->mem != page_ff) && page->byte_dirty_mask)
                memset(page->byte_dirty_mask, 0xff, 64 * sizeof(uint64_t));
            codegen_link_epoch_move();

            page_on_code_write(page);
        }
    }
}

static __inline int
mem_mapping_access_allowed(uint32_t flags, uint16_t access)
{
    int ret = 0;

    if (flags & MEM_MAPPING_CACHE_ONLY)
        return !!(access & ACCESS_CACHE);

    if (!(access & ACCESS_DISABLED)) {
        if (access & ACCESS_CACHE)
            ret = (flags & MEM_MAPPING_CACHE);
        else if (access & ACCESS_SMRAM)
            ret = (flags & MEM_MAPPING_SMRAM);
        else if (!(access & ACCESS_INTERNAL)) {
            if (flags & MEM_MAPPING_IS_ROM) {
                if (access & ACCESS_ROMCS)
                    ret = (flags & MEM_MAPPING_ROMCS);
                else
                    ret = !(flags & MEM_MAPPING_ROMCS);
            } else
                ret = 1;

            ret = ret && !(flags & MEM_MAPPING_INTERNAL) && !(flags & MEM_MAPPING_SMRAM);
        } else
            ret = !(flags & MEM_MAPPING_EXTERNAL) && !(flags & MEM_MAPPING_SMRAM);
    } else {
        /* Still allow SMRAM if access is DISABLED but also has CACHE and/or SMRAM flags set. */
        if (access & ACCESS_CACHE)
            ret = (flags & MEM_MAPPING_CACHE);
        else if (access & ACCESS_SMRAM)
            ret = (flags & MEM_MAPPING_SMRAM);
    }

    return ret;
}

/* The bus's view: a mapping that is the processor's own is not on it. */
static __inline int
mem_mapping_bus_access_allowed(uint32_t flags, uint16_t access)
{
    return !(flags & MEM_MAPPING_CPU_ONLY) && mem_mapping_access_allowed(flags, access);
}

/*
   Where a granule of a mapping starts in its exec memory. A mapping with a
   mask mirrors its memory, which a granule's pointer can only follow if the
   mask leaves every offset within a granule alone; a mask that changes them
   is left to the mapping's handlers.
 */
static __inline uint8_t *
mem_mapping_exec_granule(const mem_mapping_t *map, uint64_t c)
{
    if (map->flags & MEM_MAPPING_NO_CODEGEN)
        return NULL;
    if (map->mask == 0xffffffff)
        return map->exec + (c - map->base);
    if ((map->mask & MEM_GRANULARITY_MASK) != MEM_GRANULARITY_MASK)
        return NULL;
    return map->exec + ((uint32_t) (c - map->base) & map->mask);
}

static __inline void
mem_ram_read_bitmap_set(uint32_t g, const mem_mapping_t *map)
{
    if ((map != NULL) && (map->read_b == mem_read_ram) && (map->read_w == mem_read_ramw) && (map->read_l == mem_read_raml))
        mem_ram_read_bitmap[g >> 6] |= (1ull << (g & 63));
    else
        mem_ram_read_bitmap[g >> 6] &= ~(1ull << (g & 63));

    if ((map == &ram_low_mapping) || (map == &ram_high_mapping) || (map == &ram_mid_mapping) ||
        (map == &ram_mid_mapping2) || (map == &ram_remapped_mapping))
        mem_is_ram_bitmap[g >> 6] |= (1ull << (g & 63));
    else
        mem_is_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
}

static __inline void
mem_exec_ram_bitmap_set(uint32_t g, const uint8_t *exec_ptr)
{
    if ((exec_ptr != NULL) && (ram != NULL) && (exec_ptr == &ram[(uint64_t) g << MEM_GRANULARITY_BITS]))
        mem_exec_ram_bitmap[g >> 6] |= (1ull << (g & 63));
    else
        mem_exec_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
}

static __inline void
mem_ram_write_bitmap_update(uint32_t g)
{
    const mem_mapping_t *wm = write_mapping[g];
    const mem_mapping_t *rm = read_mapping[g];

    if ((wm != NULL) && (wm == rm)
        && (wm->write_b == mem_write_ram) && (wm->write_w == mem_write_ramw) && (wm->write_l == mem_write_raml)
        && (rm->read_b == mem_read_ram) && (rm->read_w == mem_read_ramw) && (rm->read_l == mem_read_raml))
        mem_ram_write_bitmap[g >> 6] |= (1ull << (g & 63));
    else
        mem_ram_write_bitmap[g >> 6] &= ~(1ull << (g & 63));
}

/* One granule of one mapping, put where an access of each kind will find it. */
static void
mem_mapping_apply_granule(mem_mapping_t *map, uint64_t c, int n)
{
    const uint32_t g  = (uint32_t) (c >> MEM_GRANULARITY_BITS);
    uint8_t        wp = _mem_wp[g];

    if (map->exec && mem_mapping_access_allowed(map->flags, _mem_state[g].states[n].x)) {
        uint8_t *ep  = mem_mapping_exec_granule(map, c);
        _mem_exec[g] = ep;
        mem_exec_ram_bitmap_set(g, ep);
    }
    if (!wp && (map->write_b || map->write_w || map->write_l) && mem_mapping_access_allowed(map->flags, _mem_state[g].states[n].w))
        write_mapping[g] = map;
    if ((map->read_b || map->read_w || map->read_l) && mem_mapping_access_allowed(map->flags, _mem_state[g].states[n].r)) {
        read_mapping[g] = map;
        mem_ram_read_bitmap_set(g, map);
    }
    mem_ram_write_bitmap_update(g);

    n |= STATE_BUS;
    wp = _mem_wp_bus[g];

    if (!wp && (map->write_b || map->write_w || map->write_l) && mem_mapping_bus_access_allowed(map->flags, _mem_state[g].states[n].w))
        write_mapping_bus[g] = map;
    if ((map->read_b || map->read_w || map->read_l) && mem_mapping_bus_access_allowed(map->flags, _mem_state[g].states[n].r))
        read_mapping_bus[g] = map;
}

/* The tables cover the 32-bit address space and end at 4 GB. */
#define MEM_ADDR_SPACE_END 0x100000000ULL

/* A mapping placed past 4 GB: what is known about it, then stop. */
static void
mem_mapping_past_4g(uint64_t base, uint64_t size, uint32_t aliases)
{
    const mem_mapping_t *map;

    pclog("MEM: a mapping at %08llX-%09llX (%llu KB), %s%08X, runs past 4 GB; guest at %04X:%08X, CR0 %08X\n",
          (unsigned long long) base, (unsigned long long) (base + size - 1), (unsigned long long) (size >> 10),
          aliases ? "aliased every " : "no aliases ", aliases ? ((~aliases) + 1) : 0, CS, cpu_state.pc, cr0);
    for (map = base_mapping; map != NULL; map = map->next) {
        if (((uint64_t) map->base == base) && ((uint64_t) map->size == size))
            pclog("MEM: mapping %p: priv %p, flags %08X, read_b %p, write_b %p\n",
                  (const void *) map, map->priv, map->flags, (void *) map->read_b, (void *) map->write_b);
    }
    fatal("A device mapped memory at %08llX-%09llX, past 4 GB, where no address lines reach.\n"
          "This is a bug in the device model; the log names the mapping.\n",
          (unsigned long long) base, (unsigned long long) (base + size - 1));
}

void
mem_mapping_recalc(uint64_t base, uint64_t size, uint32_t base_ignore)
{
    mem_mapping_t *map;
    int            n;
    uint64_t       c;
    uint8_t        wp;
    uint64_t       mask = (cpu_16bitbus ?
                           ((is6117 || is386ex) ? 0x03ffffffULL : 0x00ffffffULL) :
                           0xffffffffULL);

    if (!size || (base_mapping == NULL))
        return;

    /* The tables are per granule: a range is recalculated in whole granules,
       or the walk below starts a granule at an unaligned address and points
       its exec entry that far into the mapping's memory. */
    size += base & MEM_GRANULARITY_MASK;
    base &= ~((uint64_t) MEM_GRANULARITY_MASK);
    size  = (size + MEM_GRANULARITY_MASK) & ~((uint64_t) MEM_GRANULARITY_MASK);

    /* No address lines reach past 4 GB, and the tables end there: a mapping
       that runs past it, or an alias of one, is a device model's bug. It is
       stopped here, before the walk below indexes off the end of the tables
       and overwrites whatever follows them. */
    if ((base + size + (base_ignore & mask)) > MEM_ADDR_SPACE_END)
        mem_mapping_past_4g(base, size, base_ignore & (uint32_t) mask);

    /* Taken after the check above: that path ends in fatal(), whose shutdown
       closes devices that disable their mappings and so come back here. */
    thread_wait_mutex(mem_mapping_mutex);

    atomic_fetch_add_explicit(&mem_mapping_gen, 1, memory_order_relaxed);

    map = base_mapping;
    if (!++mem_exec_gen)
        mem_exec_gen = 1;
#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && !defined(USE_GDBSTUB)
    codegen_ras_flush();
#endif

    /* Clear out old mappings. */
    uint64_t o_a   = ((~base_ignore) & 0xffffffffULL) + 0x00000001ULL;
    uint64_t o_s   = 0x00000000ULL;
    uint64_t o_e   = base_ignore & mask;
    uint64_t o_c   = 0x00000000ULL;

    if (o_e == 0x00000000ULL) {
        for (c = base; c < base + size; c += MEM_GRANULARITY_SIZE) {
            const uint32_t g = (uint32_t) (c >> MEM_GRANULARITY_BITS);
            _mem_exec[g]         = NULL;
            write_mapping[g]     = NULL;
            read_mapping[g]      = NULL;
            write_mapping_bus[g] = NULL;
            read_mapping_bus[g]  = NULL;
            mem_ram_write_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_ram_read_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_is_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_exec_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
        }
    } else  for (o_c = o_s; o_c <= o_e; o_c += o_a) {
        for (c = (base + o_c); c < (base + size + o_c); c += MEM_GRANULARITY_SIZE) {
            const uint32_t g = (uint32_t) (c >> MEM_GRANULARITY_BITS);
            _mem_exec[g]         = NULL;
            write_mapping[g]     = NULL;
            read_mapping[g]      = NULL;
            write_mapping_bus[g] = NULL;
            read_mapping_bus[g]  = NULL;
            mem_ram_write_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_ram_read_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_is_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
            mem_exec_ram_bitmap[g >> 6] &= ~(1ull << (g & 63));
        }
    }

    /* Walk mapping list. */
    while (map != NULL) {
        /* In range? */
        if (map->enable && (uint64_t) map->base < ((uint64_t) base + (uint64_t) size) &&
            ((uint64_t) map->base + (uint64_t) map->size) > (uint64_t) base) {
            uint32_t b_i   = base_ignore & map->base_ignore;
            uint64_t i_a   = ((~b_i) & 0xffffffffULL) + 0x00000001ULL;
            uint64_t i_s   = 0x00000000ULL;
            uint64_t i_e   = b_i & mask;
            uint64_t i_c   = 0x00000000ULL;
            uint64_t start = (map->base > base) ? map->base : base;
            uint64_t end   = (((uint64_t) map->base + (uint64_t) map->size) < (base + size)) ?
                             ((uint64_t) map->base + (uint64_t) map->size) : (base + size);
            if (start < map->base)
                start = map->base;

            if (i_e == 0x00000000ULL) {
                for (c = start; c < end; c += MEM_GRANULARITY_SIZE) {
                    /* CPU */
                    n = !!in_smm;
                    wp = _mem_wp[c >> MEM_GRANULARITY_BITS];

                    if (map->exec && mem_mapping_access_allowed(map->flags,
                                     _mem_state[c >> MEM_GRANULARITY_BITS].states[n].x)) {
                        const uint32_t g  = (uint32_t) (c >> MEM_GRANULARITY_BITS);
                        uint8_t       *ep = mem_mapping_exec_granule(map, c);
                        _mem_exec[g]      = ep;
                        mem_exec_ram_bitmap_set(g, ep);
                    }
                    if (!wp && (map->write_b || map->write_w || map->write_l) &&
                        mem_mapping_access_allowed(map->flags,
                                                   _mem_state[c >> MEM_GRANULARITY_BITS].states[n].w)) {
                        write_mapping[c >> MEM_GRANULARITY_BITS] = map;
                    }
                    if ((map->read_b || map->read_w || map->read_l) &&
                        mem_mapping_access_allowed(map->flags,
                                                   _mem_state[c >> MEM_GRANULARITY_BITS].states[n].r)) {
                        read_mapping[c >> MEM_GRANULARITY_BITS] = map;
                        mem_ram_read_bitmap_set((uint32_t) (c >> MEM_GRANULARITY_BITS), map);
                    }
                    mem_ram_write_bitmap_update((uint32_t) (c >> MEM_GRANULARITY_BITS));

                    /* Bus */
                    n |= STATE_BUS;
                    wp = _mem_wp_bus[c >> MEM_GRANULARITY_BITS];

                    if (!wp && (map->write_b || map->write_w || map->write_l) &&
                        mem_mapping_bus_access_allowed(map->flags,
                                                       _mem_state[c >> MEM_GRANULARITY_BITS].states[n].w))
                        write_mapping_bus[c >> MEM_GRANULARITY_BITS] = map;
                    if ((map->read_b || map->read_w || map->read_l) &&
                        mem_mapping_bus_access_allowed(map->flags,
                                                       _mem_state[c >> MEM_GRANULARITY_BITS].states[n].r))
                        read_mapping_bus[c >> MEM_GRANULARITY_BITS] = map;
                }
            } else  for (i_c = i_s; i_c <= i_e; i_c += i_a) {
                for (c = (start + i_c); c < (end + i_c); c += MEM_GRANULARITY_SIZE) {
                    /* CPU */
                    n = (!!in_smm) || (is_cxsmm && (ccr1 & CCR1_SMAC));
                    wp = _mem_wp[c >> MEM_GRANULARITY_BITS];

                    if (map->exec && mem_mapping_access_allowed(map->flags,
                                                                _mem_state[c >> MEM_GRANULARITY_BITS].states[n].x)) {
                        const uint32_t g  = (uint32_t) (c >> MEM_GRANULARITY_BITS);
                        uint8_t       *ep = mem_mapping_exec_granule(map, c);
                        _mem_exec[g]      = ep;
                        mem_exec_ram_bitmap_set(g, ep);
                    }
                    if (!wp && (map->write_b || map->write_w || map->write_l) &&
                        mem_mapping_access_allowed(map->flags,
                                                   _mem_state[c >> MEM_GRANULARITY_BITS].states[n].w)) {
                        write_mapping[c >> MEM_GRANULARITY_BITS] = map;
                    }
                    if ((map->read_b || map->read_w || map->read_l) &&
                        mem_mapping_access_allowed(map->flags,
                                                   _mem_state[c >> MEM_GRANULARITY_BITS].states[n].r)) {
                        read_mapping[c >> MEM_GRANULARITY_BITS] = map;
                        mem_ram_read_bitmap_set((uint32_t) (c >> MEM_GRANULARITY_BITS), map);
                    }
                    mem_ram_write_bitmap_update((uint32_t) (c >> MEM_GRANULARITY_BITS));

                    /* Bus */
                    n |= STATE_BUS;
                    wp = _mem_wp_bus[c >> MEM_GRANULARITY_BITS];

                    if (!wp && (map->write_b || map->write_w || map->write_l) &&
                        mem_mapping_bus_access_allowed(map->flags,
                                                       _mem_state[c >> MEM_GRANULARITY_BITS].states[n].w))
                        write_mapping_bus[c >> MEM_GRANULARITY_BITS] = map;
                    if ((map->read_b || map->read_w || map->read_l) &&
                        mem_mapping_bus_access_allowed(map->flags,
                                                       _mem_state[c >> MEM_GRANULARITY_BITS].states[n].r))
                        read_mapping_bus[c >> MEM_GRANULARITY_BITS] = map;
                }
            }
        }
        map = map->next;
    }

    /* THE ALIASES OF THE RANGE WERE CLEARED ABOVE, and the walk put back only
       what aliases with it. Whatever else lives under an alias -- the
       machine's RAM sixteen megabytes above an ISA adapter's linear
       aperture, say -- was cleared and never restored, and that memory
       vanished the moment the adapter's aperture was switched on. Put back
       every mapping that does not itself alias, wherever an alias of the
       range crosses it. */
    if (o_e != 0x00000000ULL) {
        for (o_c = o_a; o_c <= o_e; o_c += o_a) {
            uint64_t a_base = base + o_c;
            uint64_t a_end  = base + size + o_c;

            for (map = base_mapping; map != NULL; map = map->next) {
                if (!map->enable || (base_ignore & map->base_ignore))
                    continue;
                uint64_t m_base = (uint64_t) map->base;
                uint64_t m_end  = (uint64_t) map->base + (uint64_t) map->size;
                uint64_t start  = (m_base > a_base) ? m_base : a_base;
                uint64_t end    = (m_end < a_end) ? m_end : a_end;

                for (c = start; c < end; c += MEM_GRANULARITY_SIZE)
                    mem_mapping_apply_granule(map, c, !!in_smm);
            }
        }
    }

    flushmmucache_nopc();

#ifdef ENABLE_MEM_LOG
    pclog("\nMemory map:\n");
    mem_mapping_t *write = (mem_mapping_t *) -1, *read = (mem_mapping_t *) -1, *write_bus = (mem_mapping_t *) -1, *read_bus = (mem_mapping_t *) -1;
    for (c = 0; c < (sizeof(write_mapping) / sizeof(write_mapping[0])); c++) {
        if ((write_mapping[c] == write) && (read_mapping[c] == read) && (write_mapping_bus[c] == write_bus) && (read_mapping_bus[c] == read_bus))
            continue;
        write = write_mapping[c];
        read = read_mapping[c];
        write_bus = write_mapping_bus[c];
        read_bus = read_mapping_bus[c];

        pclog("%08X | ", c << MEM_GRANULARITY_BITS);
        if (read) {
            pclog("R%c%c%c %08X+% 8X",
                read->read_b ? 'b' : ' ', read->read_w ? 'w' : ' ', read->read_l ? 'l' : ' ',
                read->base, read->size);
        } else {
            pclog("                      ");
        }
        if (write) {
            pclog(" | W%c%c%c %08X+% 8X",
                write->write_b ? 'b' : ' ', write->write_w ? 'w' : ' ', write->write_l ? 'l' : ' ',
                write->base, write->size);
        } else {
            pclog(" |                       ");
        }
        pclog(" | %c\n", _mem_exec[c] ? 'X' : ' ');

        if ((write != write_bus) || (read != read_bus)) {
            pclog("   ^ bus | ");
            if (read_bus) {
                pclog("R%c%c%c %08X+% 8X",
                    read_bus->read_b ? 'b' : ' ', read_bus->read_w ? 'w' : ' ', read_bus->read_l ? 'l' : ' ',
                    read_bus->base, read_bus->size);
            } else {
                pclog("                      ");
            }
            if (write_bus) {
                pclog(" | W%c%c%c %08X+% 8X",
                    write_bus->write_b ? 'b' : ' ', write_bus->write_w ? 'w' : ' ', write_bus->write_l ? 'l' : ' ',
                    write_bus->base, write_bus->size);
            } else {
                pclog(" |                       ");
            }
            pclog(" |\n");
        }
    }
    pclog("\n");
#endif

    thread_release_mutex(mem_mapping_mutex);
    mem_fastmem_unmap_all_agp();
}

/* For a reader that must see the map between rebuilds, not during one. */
void
mem_mapping_lock(void)
{
    thread_wait_mutex(mem_mapping_mutex);
}

void
mem_mapping_unlock(void)
{
    thread_release_mutex(mem_mapping_mutex);
}

void
mem_set_wp(uint64_t base, uint64_t size, uint8_t flags, uint8_t wp)
{
    uint64_t       c;
    uint64_t       end = base + size;

    for (c = base; c < end; c += MEM_GRANULARITY_SIZE) {
        if (flags & ACCESS_BUS)
            _mem_wp_bus[c >> MEM_GRANULARITY_BITS] = wp;
        if (flags & ACCESS_CPU)
            _mem_wp[c >> MEM_GRANULARITY_BITS] = wp;
    }

    mem_mapping_recalc(base, size, 0x00000000);
}

void
mem_mapping_set(mem_mapping_t *map,
                uint32_t       base,
                uint32_t       size,
                uint8_t (*read_b)(uint32_t addr, void *priv),
                uint16_t (*read_w)(uint32_t addr, void *priv),
                uint32_t (*read_l)(uint32_t addr, void *priv),
                void (*write_b)(uint32_t addr, uint8_t val, void *priv),
                void (*write_w)(uint32_t addr, uint16_t val, void *priv),
                void (*write_l)(uint32_t addr, uint32_t val, void *priv),
                uint8_t *exec,
                uint32_t fl,
                void    *priv)
{
    if (size != 0x00000000)
        map->enable = 1;
    else
        map->enable = 0;
    map->base    = base;
    map->size    = size;
    map->mask    = (map->size ? 0xffffffff : 0x00000000);
    map->read_b  = read_b;
    map->read_w  = read_w;
    map->read_l  = read_l;
    map->write_b = write_b;
    map->write_w = write_w;
    map->write_l = write_l;
    map->exec    = exec;
    map->flags   = fl;
    map->priv    = priv;
    map->next    = NULL;

    map->write_l_run = NULL;
    map->read_l_run  = NULL;
    map->copy_l_run  = NULL;

    /*
       The ALi M6117 puts the RAM directly onto the internal 32-bit
       address bus but the external address bus is still 24-bit.
     */
    if (is6117 && (fl & MEM_MAPPING_ROMCS))
        map->base_ignore = 0xff000000;

    mem_log("mem_mapping_add(): Linked list structure: %08X -> %08X -> %08X\n", map->prev, map, map->next);

    /* If the mapping is disabled, there is no need to recalc anything. */
    if (size != 0x00000000)
        mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_add(mem_mapping_t *map,
                uint32_t       base,
                uint32_t       size,
                uint8_t (*read_b)(uint32_t addr, void *priv),
                uint16_t (*read_w)(uint32_t addr, void *priv),
                uint32_t (*read_l)(uint32_t addr, void *priv),
                void (*write_b)(uint32_t addr, uint8_t val, void *priv),
                void (*write_w)(uint32_t addr, uint16_t val, void *priv),
                void (*write_l)(uint32_t addr, uint32_t val, void *priv),
                uint8_t *exec,
                uint32_t fl,
                void    *priv)
{
    /* Do a sanity check */
    if ((base_mapping == NULL) && (last_mapping != NULL)) {
        fatal("mem_mapping_add(): NULL base mapping with non-NULL last mapping\n");
        return;
    } else if ((base_mapping != NULL) && (last_mapping == NULL)) {
        fatal("mem_mapping_add(): Non-NULL base mapping with NULL last mapping\n");
        return;
    } else if ((base_mapping != NULL) && (base_mapping->prev != NULL)) {
        fatal("mem_mapping_add(): Base mapping with a preceding mapping\n");
        return;
    } else if ((last_mapping != NULL) && (last_mapping->next != NULL)) {
        fatal("mem_mapping_add(): Last mapping with a following mapping\n");
        return;
    }

    /* Add mapping to the beginning of the list if necessary.*/
    if (base_mapping == NULL)
        base_mapping = map;

    /* Add mapping to the end of the list.*/
    if (last_mapping == NULL)
        map->prev = NULL;
    else {
        map->prev          = last_mapping;
        last_mapping->next = map;
    }
    last_mapping = map;

    mem_mapping_set(map, base, size, read_b, read_w, read_l,
                    write_b, write_w, write_l, exec, fl, priv);
}

void
mem_mapping_do_recalc(mem_mapping_t *map)
{
    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_handler(mem_mapping_t *map,
                        uint8_t (*read_b)(uint32_t addr, void *priv),
                        uint16_t (*read_w)(uint32_t addr, void *priv),
                        uint32_t (*read_l)(uint32_t addr, void *priv),
                        void (*write_b)(uint32_t addr, uint8_t val, void *priv),
                        void (*write_w)(uint32_t addr, uint16_t val, void *priv),
                        void (*write_l)(uint32_t addr, uint32_t val, void *priv))
{
    map->read_b  = read_b;
    map->read_w  = read_w;
    map->read_l  = read_l;
    map->write_b = write_b;
    map->write_w = write_w;
    map->write_l = write_l;

    map->write_l_run = NULL;
    map->read_l_run  = NULL;
    map->copy_l_run  = NULL;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

/* The memory viewer's way into video memory (mem_debug_add()). Keyed by
   the handlers, not the mapping: cards switch a mapping's handlers as their
   modes change, and the handler says how its priv is to be taken. */
#define MEM_DEBUG_MAX 32
static struct {
    uint8_t (*read_b)(uint32_t addr, void *priv);
    void (*write_b)(uint32_t addr, uint8_t val, void *priv);
    mem_debug_ptr_t debug_ptr;
} mem_debug[MEM_DEBUG_MAX];
static int mem_debug_num = 0;

void
mem_debug_add(uint8_t (*read_b)(uint32_t addr, void *priv),
              void (*write_b)(uint32_t addr, uint8_t val, void *priv),
              mem_debug_ptr_t debug_ptr)
{
    for (int i = 0; i < mem_debug_num; i++) {
        if (mem_debug[i].read_b == read_b)
            return;
    }
    if (mem_debug_num >= MEM_DEBUG_MAX)
        return;

    mem_debug[mem_debug_num].read_b    = read_b;
    mem_debug[mem_debug_num].write_b   = write_b;
    mem_debug[mem_debug_num].debug_ptr = debug_ptr;
    mem_debug_num++;
}

mem_debug_ptr_t
mem_debug_find(const mem_mapping_t *map, int write)
{
    if (!map->read_b)
        return NULL;

    for (int i = 0; i < mem_debug_num; i++) {
        if (mem_debug[i].read_b == map->read_b)
            return (!write || (map->write_b == mem_debug[i].write_b)) ? mem_debug[i].debug_ptr : NULL;
    }

    return NULL;
}

void
mem_mapping_set_write_handler(mem_mapping_t *map,
                              void (*write_b)(uint32_t addr, uint8_t val, void *priv),
                              void (*write_w)(uint32_t addr, uint16_t val, void *priv),
                              void (*write_l)(uint32_t addr, uint32_t val, void *priv))
{
    map->write_b = write_b;
    map->write_w = write_w;
    map->write_l = write_l;

    map->write_l_run = NULL;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_write_l_run(mem_mapping_t *map,
                            uint32_t (*write_l_run)(uint32_t addr, const uint32_t *src, uint32_t n, void *priv))
{
    map->write_l_run = write_l_run;
}

void
mem_mapping_set_read_l_run(mem_mapping_t *map,
                           uint32_t (*read_l_run)(uint32_t addr, uint32_t *dst, uint32_t n, void *priv))
{
    map->read_l_run = read_l_run;
}

void
mem_mapping_set_copy_l_run(mem_mapping_t *map,
                           uint32_t (*copy_l_run)(uint32_t dst_addr, uint32_t src_addr, uint32_t n, void *priv))
{
    map->copy_l_run = copy_l_run;
}

void
mem_mapping_set_addr(mem_mapping_t *map, uint32_t base, uint32_t size)
{
    /* Remove old mapping. */
    map->enable = 0;
    mem_mapping_recalc(map->base, map->size, map->base_ignore);

    /* Set new mapping. */
    map->enable = 1;
    map->base   = base;
    map->size   = size;
    /* A mapping added with no size got a mask of 0, which would fold every
       address onto the first byte of its exec memory; one set explicitly
       with mem_mapping_set_mask() is kept. */
    if (map->mask == 0x00000000)
        map->mask = 0xffffffff;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_base_ignore(mem_mapping_t *map, uint32_t base_ignore)
{
    /* Remove old mapping. */
    map->enable      = 0;
    mem_mapping_recalc(map->base, map->size, map->base_ignore);

    /* Set new mapping. */
    map->enable      = 1;
    map->base_ignore = base_ignore;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_exec(mem_mapping_t *map, uint8_t *exec)
{
    map->exec = exec;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_mask(mem_mapping_t *map, uint32_t mask)
{
    map->mask = mask;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_set_p(mem_mapping_t *map, void *priv)
{
    map->priv = priv;
}

void
mem_mapping_disable(mem_mapping_t *map)
{
    map->enable = 0;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_mapping_enable(mem_mapping_t *map)
{
    map->enable = 1;

    mem_mapping_recalc(map->base, map->size, map->base_ignore);
}

void
mem_set_access(uint8_t bitmap, int mode, uint32_t base, uint32_t size, uint16_t access)
{
    uint16_t       mask;
    uint16_t       smstate = 0x0000;
    const uint16_t smstates[4] = { 0x0000, (MEM_READ_SMRAM | MEM_WRITE_SMRAM),
                                   MEM_READ_SMRAM_EX, (MEM_READ_DISABLED_EX | MEM_WRITE_DISABLED_EX) };

    if (mode)
        mask = 0x2d6b;
    else
        mask = 0x1084;

    if (mode) {
        if (mode == 1)
            access = !!access;

        if (mode == 3) {
            if (access & ACCESS_SMRAM_X)
                smstate |= MEM_EXEC_SMRAM;
            if (access & ACCESS_SMRAM_R)
                smstate |= MEM_READ_SMRAM_2;
            if (access & ACCESS_SMRAM_W)
                smstate |= MEM_WRITE_SMRAM;
        } else
            smstate = smstates[access & 0x07];
    } else
        smstate = access & 0x6f7b;

    for (uint32_t c = 0; c < size; c += MEM_GRANULARITY_SIZE) {
        for (uint8_t i = 0; i < 4; i++) {
            if (bitmap & (1 << i)) {
                _mem_state[(c + base) >> MEM_GRANULARITY_BITS].vals[i] = (_mem_state[(c + base) >> MEM_GRANULARITY_BITS].vals[i] & mask) | smstate;
            }
        }

#ifdef ENABLE_MEM_LOG
        if (((c + base) >= 0xa0000) && ((c + base) <= 0xbffff)) {
            mem_log("Set mem state for block at %08X to %04X with bitmap %02X\n",
                    c + base, smstate, bitmap);
        }
#endif
    }

    mem_mapping_recalc(base, size, 0x00000000);
}

/* The processor's cache holding base..base+size: the CPU's accesses there, in
   SMM or not, go to the mappings flagged MEM_MAPPING_CACHE_ONLY, and the bus's
   still go to the bus. The other state bits are left as the chipset set them. */
void
mem_set_cache_access(uint32_t base, uint32_t size, int cached)
{
    const uint16_t bits = ACCESS_X_CACHE | ACCESS_W_CACHE | ACCESS_R_CACHE;

    for (uint32_t c = 0; c < size; c += MEM_GRANULARITY_SIZE) {
        for (uint8_t i = 0; i < 2; i++) {
            if (cached)
                _mem_state[(c + base) >> MEM_GRANULARITY_BITS].vals[i] |= bits;
            else
                _mem_state[(c + base) >> MEM_GRANULARITY_BITS].vals[i] &= ~bits;
        }
    }

    mem_mapping_recalc(base, size, 0x00000000);
}

/* Whether nothing answers on the bus anywhere in base..base+size: no RAM, ROM
   or device to read from or write back to. */
int
mem_bus_unbacked(uint32_t base, uint32_t size)
{
    for (uint64_t c = base; c < ((uint64_t) base + size); c += MEM_GRANULARITY_SIZE) {
        if (read_mapping_bus[c >> MEM_GRANULARITY_BITS] || write_mapping_bus[c >> MEM_GRANULARITY_BITS])
            return 0;
    }

    return 1;
}

void
mem_a20_init(void)
{
    if (is286) {
        mem_a20_key = mem_a20_alt = mem_a20_state = 0;
        rammask = cpu_16bitbus ? 0xffffff : 0xffffffff;
        if (is6117 || is386ex)
            rammask |= 0x3000000;
        flushmmucache();
#if 0
        mem_a20_state = mem_a20_key | mem_a20_alt;
#endif
    } else {
        rammask = 0xfffff;
        flushmmucache();
        mem_a20_key = mem_a20_alt = mem_a20_state = 0;
    }
}

/* Close all the memory mappings. */
void
mem_close(void)
{
    mem_mapping_t *map = base_mapping;
    mem_mapping_t *next;

    while (map != NULL) {
        next      = map->next;
        map->prev = map->next = NULL;
        map                   = next;
    }

    base_mapping = last_mapping = 0;
}

static void
mem_add_ram_mapping(mem_mapping_t *mapping, uint32_t base, uint32_t size)
{
    mem_mapping_add(mapping, base, size,
                    mem_read_ram, mem_read_ramw, mem_read_raml,
                    mem_write_ram, mem_write_ramw, mem_write_raml,
                    ram + base, MEM_MAPPING_INTERNAL, NULL);
}

static void
mem_init_ram_mapping(mem_mapping_t *mapping, uint32_t base, uint32_t size)
{
    mem_set_mem_state_both(base, size, MEM_READ_INTERNAL | MEM_WRITE_INTERNAL);
    mem_add_ram_mapping(mapping, base, size);
}

void
mem_zero(void)
{
    memset(ram, 0x00, ram_size + 16);
}

/* Reset the memory state. */
void
mem_reset(void)
{
    size_t m;
    uint8_t large_mem = 0;

    memset(page_ff, 0xff, sizeof(page_ff));

    if (byte_dirty_mask) {
        free(byte_dirty_mask);
        byte_dirty_mask = NULL;
    }

    if (byte_code_present_mask) {
        free(byte_code_present_mask);
        byte_code_present_mask = NULL;
    }

    if (mem_page_tracked_bm) {
        free(mem_page_tracked_bm);
        mem_page_tracked_bm = NULL;
        mem_page_tracked_sz = 0;
    }
    if (mem_pt_watch_bm) {
        free(mem_pt_watch_bm);
        mem_pt_watch_bm = NULL;
    }
    if (mem_pt_dirty_bm) {
        free(mem_pt_dirty_bm);
        mem_pt_dirty_bm = NULL;
    }
    mem_pt_watched_cnt    = 0;
    mem_agp_gart_watch_ok = 0;
    mem_agp_gart_pfn_lo   = 0u;
    mem_agp_gart_pfn_hi   = 0u;
    mem_agp_gart_base     = 0u;
    mem_agp_gart_len      = 0u;
    mem_agp_ap_base       = 0u;
    mem_agp_ap_mask       = 0u;
    memset(mem_agp_gart_pg_watched, 0, sizeof(mem_agp_gart_pg_watched));
    mem_agp_tlb_clear_tracking();

    /* Free the old pages array, if necessary. */
    if (pages) {
        free(pages);
        pages = NULL;
    }

    if (ram != NULL) {
        if (mem_fastmem_ram_is_section())
            mem_fastmem_free_ram(ram, ram_size);
        else
            plat_munmap(ram, ram_size);
        ram      = NULL;
        ram_size = 0;
    }

    m = 1024UL * (size_t) mem_size;

    ram_size = m;
    /* Allocate 16 extra bytes of RAM to mitigate some dynarec recompiler memory access quirks. */
    if (mem_fastmem_enabled)
        ram = mem_fastmem_alloc_ram(ram_size + 16);
    if (ram == NULL)
        ram = (uint8_t *) plat_mmap(ram_size + 16, 0, &large_mem); /* allocate and clear the RAM block */
    if (ram == NULL) {
        fatal("Failed to allocate RAM block. Make sure you have enough RAM available.\n");
        return;
    }

    if (large_mem)
        pclog("Allocated %.02lf megabytes of large pages for RAM\n", ram_size / (double)(1024 * 1024));

    /*
     * Allocate the page table based on how much RAM we have.
     * We re-allocate the table on each (hard) reset, as the
     * memory amount could have changed.
     */
    if (is286) {
        if (cpu_16bitbus) {
            /* 80286/386SX; maximum address space is 16MB + 16 MB for EMS. */
            m = 8192;
            /* ALi M6117 / Intel 386EX; maximum address space is 64MB. */
            if (is6117 || is386ex)
                m <<= 2;
        } else {
            /* 80386DX+; maximum address space is 4GB. */
            m = 1048576;
        }
    } else {
        /* 8088/86; maximum address space is 1MB. */
        m = 256;
    }

    addr_space_size = m;

    /*
     * Allocate and initialize the (new) page table.
     */
    pages_sz = m;
    pages    = (page_t *) calloc(m, sizeof(page_t));

    memset(page_lookup, 0x00, (1 << 20) * sizeof(page_t *));

    byte_dirty_mask = calloc(1, ((size_t) mem_size * 1024) / 8);

    byte_code_present_mask = calloc(1, ((size_t) mem_size * 1024) / 8);

    mem_page_tracked_sz = pages_sz;
    mem_page_tracked_bm = (uint64_t *) calloc(((size_t) pages_sz + 63u) >> 6, sizeof(uint64_t));
    mem_pt_watch_bm     = (uint64_t *) calloc(((size_t) pages_sz + 63u) >> 6, sizeof(uint64_t));
    mem_pt_dirty_bm     = (uint64_t *) calloc(((size_t) pages_sz + 63u) >> 6, sizeof(uint64_t));

    memset(mem_page_dirty_bitmap, 0x00, sizeof(mem_page_dirty_bitmap));
    mem_page_dirty_bitmap[0] = 1ULL;
    mem_cr3_pd_phys          = 0xffffffffu;
    mem_cr3_pd_gen           = 0;
    mem_cr3_pd_ptr           = NULL;

    for (uint32_t c = 0; c < pages_sz; c++) {
        if (((uint64_t) c << 12) >= ((uint64_t) mem_size << 10))
            pages[c].mem = page_ff;
        else {

            pages[c].mem = &ram[c << 12];
        }
        if (c < m) {
            pages[c].write_b = mem_write_ramb_page;
            pages[c].write_w = mem_write_ramw_page;
            pages[c].write_l = mem_write_raml_page;
        }
        pages[c].evict_prev             = EVICT_NOT_IN_LIST;
        pages[c].byte_dirty_mask        = &byte_dirty_mask[c * 64];
        pages[c].byte_code_present_mask = &byte_code_present_mask[c * 64];
        pages[c].byte_masks_own         = ((uint64_t) c << 12) < ((uint64_t) mem_size << 10);
        pages[c].dirty_bit              = (((c >> 1) + 1u) < MEM_PAGE_DIRTY_MAX_BITS) ? ((c >> 1) + 1u) : 0u;
        mem_page_track_update(c);
    }

    memset(_mem_exec, 0x00, sizeof(_mem_exec));
    /* Reads of absent physical memory return floating high bits - see rammap() above. */
    memset(mem_unbacked_pt_page, 0xff, sizeof(mem_unbacked_pt_page));
    memset(_mem_wp, 0x00, sizeof(_mem_wp));
    memset(_mem_wp_bus, 0x00, sizeof(_mem_wp_bus));
    memset(write_mapping, 0x00, sizeof(write_mapping));
    memset(read_mapping, 0x00, sizeof(read_mapping));
    memset(mem_ram_write_bitmap, 0x00, sizeof(mem_ram_write_bitmap));
    memset(mem_ram_read_bitmap, 0x00, sizeof(mem_ram_read_bitmap));
    memset(mem_is_ram_bitmap, 0x00, sizeof(mem_is_ram_bitmap));
    memset(mem_exec_ram_bitmap, 0x00, sizeof(mem_exec_ram_bitmap));
    memset(write_mapping_bus, 0x00, sizeof(write_mapping_bus));
    memset(read_mapping_bus, 0x00, sizeof(read_mapping_bus));

    base_mapping = last_mapping = NULL;

    /* Set the entire memory space as external. */
    memset(_mem_state, 0x00, sizeof(_mem_state));

    /* Set the low RAM space as internal. */
    mem_init_ram_mapping(&ram_low_mapping, 0x000000, (mem_size > 640) ? 0xa0000 : mem_size * 1024);

    if (mem_size > 1024) {
        if (cpu_16bitbus && !(is6117 || is386ex) && (mem_size > 16256))
            mem_init_ram_mapping(&ram_high_mapping, 0x100000, (16256 - 1024) * 1024);
        else if (cpu_16bitbus && (is6117 || is386ex) && (mem_size > 65408))
            mem_init_ram_mapping(&ram_high_mapping, 0x100000, (65408 - 1024) * 1024);
        else
           mem_init_ram_mapping(&ram_high_mapping, 0x100000, (mem_size - 1024) * 1024);
    }

    if (mem_size > 768) {
        mem_add_ram_mapping(&ram_mid_mapping, 0xa0000, 0x60000);

        mem_add_ram_mapping(&ram_mid_mapping2, 0xa0000, 0x60000);
        mem_mapping_disable(&ram_mid_mapping2);
    }

    mem_mapping_add(&ram_remapped_mapping, mem_size * 1024, 256 * 1024,
                    mem_read_remapped, mem_read_remappedw, mem_read_remappedl,
                    mem_write_remapped, mem_write_remappedw, mem_write_remappedl,
                    ram + 0xa0000, MEM_MAPPING_INTERNAL, NULL);
    mem_mapping_disable(&ram_remapped_mapping);

    /* Mapping for SiS 471 relocation which relocates A0000-BFFFF, D0000-EFFFF, which is non-contiguous. */
    mem_mapping_add(&ram_remapped_mapping2, mem_size * 1024, 256 * 1024,
                    mem_read_remapped2, mem_read_remappedw2, mem_read_remappedl2,
                    mem_write_remapped2, mem_write_remappedw2, mem_write_remappedl2,
                    ram + 0xd0000, MEM_MAPPING_INTERNAL, NULL);
    mem_mapping_disable(&ram_remapped_mapping2);

    cpu_car_reset();

    mem_a20_init();

    purgable_page_list_head = 0;
    purgeable_page_count    = 0;
}

void
mem_init(void)
{
    /* Perform a one-time init. */
    ram = rom = NULL;
    pages     = NULL;

    if (mem_mapping_mutex == NULL)
        mem_mapping_mutex = thread_create_mutex();
}

static void
mem_remap_top_ex_common(int kb, uint32_t start, int mid, int extended)
{
    uint32_t   c;
    int        offset;
    int        size = mem_size - 640;
    int        set        = 1;
    static int old_kb     = 0;
    int        sis_mode   = 0;
    uint32_t   start_addr = 0;
    uint32_t   addr = 0;

    mem_log("MEM: remapping top %iKB (mem=%i)\n", kb, mem_size);
    if (mem_size <= 640)
        return;

    /* SiS 471 special mode. */
    if (kb == -256) {
        kb       = 256;
        sis_mode = 1;
    }

    /* Legacy chipset relocation is confined to the 24-bit address space. */
    if (!extended && (kb != 0) && (mem_size >= (16384 - kb)))
        return;

    if (kb == 0) {
        kb  = old_kb;
        set = 0;
    }

    if (size > kb)
        size = kb;

    if (((uint64_t) start + size) > ((uint64_t) pages_sz << 2))
        return;

    if (set)
        old_kb = kb;

    remap_start_addr  = start << 10;
    remap_start_addr2 = (start << 10) + 0x00020000;

    for (c = ((start * 1024) >> 12); c < (((start + size) * 1024) >> 12); c++) {
        offset = c - ((start * 1024) >> 12);
        /* Use A0000-BFFFF, D0000-EFFFF instead of C0000-DFFFF, E0000-FFFFF. */
        addr = 0xa0000 + (offset << 12);
        if (sis_mode) {
            /* A0000-DFFFF -> A0000-BFFFF, D0000-EFFFF */
            if (addr >= 0x000c0000)
                addr += 0x00010000;
        }
        if (start_addr == 0)
            start_addr = addr;
        mem_set_page_byte_masks(&pages[c], addr >> 12);
        pages[c].mem     = set ? &ram[addr] : page_ff;
        pages[c].write_b = set ? mem_write_ramb_page : NULL;
        pages[c].write_w = set ? mem_write_ramw_page : NULL;
        pages[c].write_l = set ? mem_write_raml_page : NULL;
        mem_page_track_update(c);
    }

    mem_set_mem_state_both(start * 1024, size * 1024, set ? (MEM_READ_INTERNAL | MEM_WRITE_INTERNAL) : (MEM_READ_EXTERNAL | MEM_WRITE_EXTERNAL));

    for (c = 0xa0; c < 0xf0; c++) {
        if ((c >= 0xc0) && (c <= 0xcf))
            continue;

        mem_set_page_byte_masks(&pages[c], c);
        if (sis_mode || ((c << 12) >= (mem_size << 10)))
            pages[c].mem = page_ff;
        else {
            pages[c].mem = &ram[c << 12];
        }
        if (!sis_mode && (c < addr_space_size)) {
            pages[c].write_b = mem_write_ramb_page;
            pages[c].write_w = mem_write_ramw_page;
            pages[c].write_l = mem_write_raml_page;
        } else {
            pages[c].write_b = NULL;
            pages[c].write_w = NULL;
            pages[c].write_l = NULL;
        }
    }

    if (set) {
        if (sis_mode) {
            mem_mapping_set_addr(&ram_remapped_mapping, start * 1024, 0x00020000);
            mem_mapping_set_exec(&ram_remapped_mapping, ram + 0x000a0000);
            mem_mapping_set_addr(&ram_remapped_mapping2, (start * 1024) + 0x00020000, 0x00020000);
            mem_mapping_set_exec(&ram_remapped_mapping2, ram + 0x000d0000);

            if (mid) {
                mem_mapping_set_addr(&ram_mid_mapping, 0x000c0000, 0x00010000);
                mem_mapping_set_exec(&ram_mid_mapping, ram + 0x000c0000);
                mem_mapping_set_addr(&ram_mid_mapping2, 0x000f0000, 0x00010000);
                mem_mapping_set_exec(&ram_mid_mapping2, ram + 0x000f0000);
            }
        } else {
            mem_mapping_set_addr(&ram_remapped_mapping, start * 1024, size * 1024);
            mem_mapping_set_exec(&ram_remapped_mapping, ram + start_addr);
            mem_mapping_disable(&ram_remapped_mapping2);

            if (mid) {
                mem_mapping_set_addr(&ram_mid_mapping, 0x000a0000, 0x00060000);
                mem_mapping_set_exec(&ram_mid_mapping, ram + 0x000a0000);
                mem_mapping_disable(&ram_mid_mapping2);
            }
        }
    } else {
        mem_mapping_disable(&ram_remapped_mapping);
        mem_mapping_disable(&ram_remapped_mapping2);

        if (mid) {
            mem_mapping_set_addr(&ram_mid_mapping, 0x000a0000, 0x00060000);
            mem_mapping_set_exec(&ram_mid_mapping, ram + 0x000a0000);
            mem_mapping_disable(&ram_mid_mapping2);
        }
    }

    flushmmucache();
}

void
mem_remap_top_ex(int kb, uint32_t start)
{
    mem_remap_top_ex_common(kb, start, 1, 0);
}

void
mem_remap_top_ex_nomid(int kb, uint32_t start)
{
    mem_remap_top_ex_common(kb, start, 0, 0);
}

void
mem_remap_top(int kb)
{
    mem_remap_top_ex(kb, (mem_size >= 1024) ? mem_size : 1024);
}

void
mem_remap_top_extended(int kb)
{
    mem_remap_top_ex_common(kb, (mem_size >= 1024) ? mem_size : 1024,
                            1, !cpu_16bitbus);
}

void
mem_remap_top_nomid(int kb)
{
    mem_remap_top_ex_nomid(kb, (mem_size >= 1024) ? mem_size : 1024);
}

void
mem_reset_page_blocks(void)
{
    if (pages == NULL)
        return;

    if (mem_pt_watch_bm && mem_page_tracked_sz > 0u) {
        const size_t bm_bytes = (((size_t) mem_page_tracked_sz + 63u) >> 6) * sizeof(uint64_t);
        memset(mem_pt_watch_bm, 0, bm_bytes);
        if (mem_pt_dirty_bm)
            memset(mem_pt_dirty_bm, 0, bm_bytes);
        mem_pt_watched_cnt = 0u;
    }
    mem_agp_gart_watch_ok = 0;
    mem_agp_gart_pfn_lo   = 0u;
    mem_agp_gart_pfn_hi   = 0u;
    mem_agp_gart_base     = 0u;
    mem_agp_gart_len      = 0u;
    mem_agp_ap_base       = 0u;
    mem_agp_ap_mask       = 0u;
    memset(mem_agp_gart_pg_watched, 0, sizeof(mem_agp_gart_pg_watched));
    mem_agp_tlb_clear_tracking();
    for (uint32_t c = 0; c < pages_sz; c++) {
        pages[c].write_b             = mem_write_ramb_page;
        pages[c].write_w             = mem_write_ramw_page;
        pages[c].write_l             = mem_write_raml_page;
        pages[c].block               = BLOCK_INVALID;
        pages[c].block_2             = BLOCK_INVALID;
        pages[c].head                = BLOCK_INVALID;
        pages[c].untrack_probe_state = 0u;
        pages[c].smc_queued          = 0u;
        mem_page_track_update(c);
    }
}

/* A chipset that makes the A20 gate itself: it is told of the requests (the
   keyboard controller's output, port 92h's, its own) as they change, and A20
   follows mem_a20_gate alone. The CS5530 traps the change into an SMI, and
   the handler sets the MediaGX's A20M bit, which sets the gate. */
void  (*mem_a20_trap)(int state, void *priv) = NULL;
void   *mem_a20_trap_priv                    = NULL;
int     mem_a20_gate                         = 1;
static int mem_a20_request                   = -1;

void
mem_a20_recalc(void)
{
    int       state;
    uint32_t *mask;

    if (!is286) {
        rammask = 0xfffff;
        flushmmucache();
        mem_a20_key = mem_a20_alt = mem_a20_state = mem_a20_chipset = 0;

        return;
    }

    state = mem_a20_key | mem_a20_alt | mem_a20_chipset;
    if (mem_a20_trap != NULL) {
        if (state != mem_a20_request) {
            mem_a20_request = state;
            mem_a20_trap(state, mem_a20_trap_priv);
        }
        state = mem_a20_gate;
    }

    if (mem_a20_inhibit)
        state = 0;

    /* In SMM with A20 unmasked there, the mask is the one RSM puts back. */
    mask = (in_smm && unmask_a20_in_smm) ? &old_rammask : &rammask;
    if (state && !mem_a20_state) {
        *mask = cpu_16bitbus ? 0xffffff : 0xffffffff;
        if (is6117 || is386ex)
            *mask |= 0x3000000;
        flushmmucache();
    } else if (!state && mem_a20_state) {
        *mask = cpu_16bitbus ? 0xefffff : 0xffefffff;
        if (is6117 || is386ex)
            *mask |= 0x3000000;
        flushmmucache();
    }

    mem_a20_state = state;
}
