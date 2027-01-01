/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Fastmem 4 GB multi-ASID / dual-CPL virtual-memory shadow arenas
 *          for Windows x64 dynarec.
 *
 *          Architecture (Phase 1 + Phase 2 Reads + Phase 3 Writes, Flat-32):
 *          - Guest RAM is backed by a pagefile section (CreateFileMappingW)
 *            mapped linearly at ram[] for full CPU/DMA/snapshot coherence.
 *          - Up to FASTMEM_NUM_ARENAS (8) separate 4 GB + 128 KB placeholder
 *            arenas (64 KB pre-guard + 4 GB linear space + 64 KB post-guard)
 *            are reserved via VirtualAlloc2 (0 physical commit).
 *          - Each arena caches a distinct (CPL3, WP, paging, PSE, process PDE
 *            set) context: Ring-0 and Ring-3 never evict each other's mappings,
 *            and Win98 PDE-swap / Win2k CR3 process switches preserve hot game
 *            mappings across context switches with zero UnmapViewOfFile2 calls.
 *          - Each mapped 4 KB page lives in one of 3 hardware states via
 *            mapped_bm + writable_bm: PAGE_NOACCESS (unmapped), PAGE_READONLY
 *            (code/PT/GART/RO/clean pages), or PAGE_READWRITE (untracked dirty
 *            writable RAM). SMC, PT-watch, and GART-watch hooks downgrade any
 *            writable alias of a physical PFN to PAGE_READONLY in O(1) fast-path
 *            via fm_pfn_writable_cnt[] + VirtualProtect without losing reads.
 *          - Re-entering a cached arena validates only its active PDEs against
 *            live guest page tables (2 ns skip when write-watched PT is clean;
 *            surgical per-page unmap or RW->RO downgrade when a PTE changed).
 *          - A Vectored Exception Handler (VEH) intercepts read and write faults
 *            from registered JIT sites, maps/upgrades valid RAM pages directly
 *            or redirects to the site's slow stub, and backpatches persistent
 *            non-RAM / tracked (MMIO/VRAM/ROM/AGP/SMC/guard) sites in-place to
 *            JMP rel32.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <86box/86box.h>
#include <86box/mem.h>
#include <86box/mem_fastmem.h>

#ifdef USE_FASTMEM
int mem_fastmem_enabled = 1;
#else
int       mem_fastmem_enabled   = 0;
uintptr_t mem_fastmem_read_base = 0;
#endif

#ifdef USE_FASTMEM

#    include <stdatomic.h>
#    include <windows.h>
#    include "cpu.h"
#    include "x86.h"
#    include "../codegen/codegen_allocator.h"

#    ifndef MEM_RESERVE_PLACEHOLDER
#        define MEM_RESERVE_PLACEHOLDER 0x00040000UL
#    endif
#    ifndef MEM_REPLACE_PLACEHOLDER
#        define MEM_REPLACE_PLACEHOLDER 0x00004000UL
#    endif
#    ifndef MEM_PRESERVE_PLACEHOLDER
#        define MEM_PRESERVE_PLACEHOLDER 0x00000002UL
#    endif

#    ifndef LOOKUP_HI_FIRST
#        define LOOKUP_HI_FIRST 16u
#    endif

typedef PVOID(WINAPI *pfn_VirtualAlloc2_t)(
    HANDLE Process,
    PVOID  BaseAddress,
    SIZE_T Size,
    ULONG  AllocationType,
    ULONG  PageProtection,
    PVOID  ExtendedParameters,
    ULONG  ParameterCount);

typedef PVOID(WINAPI *pfn_MapViewOfFile3_t)(
    HANDLE  FileMapping,
    HANDLE  Process,
    PVOID   BaseAddress,
    ULONG64 Offset,
    SIZE_T  ViewSize,
    ULONG   AllocationType,
    ULONG   PageProtection,
    PVOID   ExtendedParameters,
    ULONG   ParameterCount);

typedef BOOL(WINAPI *pfn_UnmapViewOfFile2_t)(
    HANDLE Process,
    PVOID  BaseAddress,
    ULONG  UnmapFlags);

#    define FASTMEM_NUM_ARENAS          8u
#    define FASTMEM_GUARD_SIZE          (65536ULL)
#    define FASTMEM_ARENA_SIZE          (1ULL << 32)
#    define FASTMEM_TOTAL_SIZE          (FASTMEM_ARENA_SIZE + 2ULL * FASTMEM_GUARD_SIZE)
#    define FASTMEM_NUM_VPAGES          1048576u
#    define FASTMEM_BM_WORDS            (FASTMEM_NUM_VPAGES / 64u)
#    define FASTMEM_MAX_PAGES           65536u
#    define FASTMEM_RING_SIZE           131072u
#    define FASTMEM_RING_MASK           (FASTMEM_RING_SIZE - 1u)

#    define FM_PT_SEQ_SIZE              131072u
#    define FM_PT_SEQ_MASK              (FM_PT_SEQ_SIZE - 1u)

#    define FASTMEM_SITE_MAX            1048576u
#    define FASTMEM_HASH_BITS           21u
#    define FASTMEM_HASH_SIZE           (1u << FASTMEM_HASH_BITS)
#    define FASTMEM_HASH_MASK           (FASTMEM_HASH_SIZE - 1u)
#    define FASTMEM_SITE_NONE           0xffffffffu
#    define FASTMEM_BACKPATCH_THRESHOLD 8u
#    define FASTMEM_VPAGE_CHURN_LIMIT   8u
#    define FM_AGP_HASH_SIZE            16384u
#    define FM_AGP_HASH_MASK            (FM_AGP_HASH_SIZE - 1u)
#    define FASTMEM_AGP_CHURN_LIMIT     8u
/* Architecturally relevant PDE bits for 4 KB/4 MB Fastmem translation & perms:
   Frame(31:12) | PS(7) | A(5) | U(2) | W(1) | P(0). Excludes OS-available AVL
   bits (9..11, which Win98 VMM32 toggles freely), G(8), D(6), PCD/PWT(4:3). */
#    define FM_PDE_ARCH_MASK            0xfffff0a7u

#    define FM_VERIFY_OK                1
#    define FM_VERIFY_FAIL              0
#    define FM_VERIFY_AD_STALE          (-1)
#    define FM_VERIFY_PDE_STALE         (-2)
#    define FM_VERIFY_AGP_CHURN         (-3)

typedef struct fastmem_arena_t {
    uint8_t  *alloc;
    uintptr_t read_base;

    /* Lazily allocated on first activation of this arena. */
    uint64_t *split_bm;
    uint64_t *mapped_bm;
    uint64_t *writable_bm;
    uint32_t *mapped_pfn;
    uint32_t *ring;
    uint8_t  *vpage_churn;

    /* Lazily allocated on first AGP GART mapping in this arena. */
    uint64_t *agp_bm;
    uint32_t *mapped_pte_pfn;

    uint32_t  shadow_pde[1024];
    uint32_t  pt_seq[1024];
    uint32_t  pt_global_gen[1024];
    uint16_t  pidx_cnt[1024];
    uint16_t  pidx_writable_cnt[1024];
    uint16_t  pidx_agp_cnt[1024];
    uint64_t  pidx_bm[16];

    uint32_t  ring_head;
    uint32_t  ring_tail;
    uint32_t  mapped_cnt;
    uint32_t  writable_cnt;
    uint32_t  agp_cnt;

    uint8_t   valid;
    uint8_t   paging;
    uint8_t   pse_on;
    uint8_t   cpl3;
    uint8_t   wp_on;
    uint32_t  cr3_phys;
    uint64_t  pd_sig;
    uint64_t  last_use;
} fastmem_arena_t;

typedef struct fastmem_site_t {
    uintptr_t insn_rip;
    uintptr_t slow_stub_rip;
    uint32_t  next_in_chunk;
    uint32_t  chunk_idx;
    uint16_t  nonram_faults;
    uint8_t   backpatched;
    uint8_t   in_use;
    uint8_t   is_write;
    uint8_t   pad[3];
} fastmem_site_t;

int       mem_fastmem_active              = 0;
int       mem_fastmem_sites_full          = 0;
uintptr_t mem_fastmem_read_base           = 0;
uint32_t  mem_fastmem_active_cpl3         = 0xffffffffu;
uint32_t  mem_fastmem_pending_vpage       = 0xffffffffu;
uint32_t  mem_fastmem_pending_write_vpage = 0xffffffffu;

static pfn_VirtualAlloc2_t    pVirtualAlloc2    = NULL;
static pfn_MapViewOfFile3_t   pMapViewOfFile3   = NULL;
static pfn_UnmapViewOfFile2_t pUnmapViewOfFile2 = NULL;

static int       fm_api_checked     = 0;
static int       fm_api_ok          = 0;
static int       fm_arena_ready     = 0;
static int       fm_ram_is_section  = 0;
static int       fm_log_enabled     = 0;
static int       fm_atexit_reg      = 0;
static int       fm_stats_logged    = 0;

static HANDLE    fm_section         = NULL;
static uint8_t  *fm_ram_view        = NULL;
static size_t    fm_section_size    = 0;
static PVOID     fm_veh_handle      = NULL;

static uintptr_t fm_jit_base        = 0;
static uintptr_t fm_jit_end         = 0;

/* Multi-ASID arena pool (protected by re-entrant fm_lock, since
   mem_fastmem_pt_watch_check_arm -> mem_page_track_set ->
   mem_fastmem_protect_pfn_ro can re-enter on the CPU thread while fm_lock is
   already held). */
static atomic_flag            fm_lock            = ATOMIC_FLAG_INIT;
static _Thread_local uint32_t fm_lock_depth      = 0u;
static fastmem_arena_t fm_arenas[FASTMEM_NUM_ARENAS];
static uint32_t        fm_num_arenas      = 0;
static uint32_t        fm_cur_arena       = 0;
static int             fm_cpl_fast_idx[2] = { -1, -1 };
static int             fm_cpl_last_idx[2] = { -1, -1 };
static uint64_t          fm_lru_clock         = 0;
static uint32_t          fm_total_mapped      = 0;
static uint32_t          fm_total_writable    = 0;
static _Atomic uint32_t  fm_total_agp_mapped  = 0;
static _Atomic uint16_t  fm_agp_pfn_cnt[FM_AGP_HASH_SIZE];
static uint8_t           fm_agp_pfn_churn[FM_AGP_HASH_SIZE];
static _Atomic uint16_t *fm_pfn_writable_cnt  = NULL;
static uint32_t          fm_pfn_cnt           = 0;

/* Page-table write sequence numbers (bumped by mem_pt_on_write / disarm). */
static uint32_t        fm_pt_write_seq[FM_PT_SEQ_SIZE];
static uint32_t        fm_pt_global_gen   = 1u;

/* JIT site hash table + per-chunk linked lists (CPU thread only). */
static fastmem_site_t *fm_sites             = NULL;
static uint32_t       *fm_hash              = NULL;
static uint32_t       *fm_chunk_head        = NULL;
static uint32_t        fm_site_free_head    = FASTMEM_SITE_NONE;
static uint32_t        fm_site_live         = 0;
static uint32_t        fm_site_peak         = 0;
static uint32_t        fm_pending_idx       = FASTMEM_SITE_NONE;
static uint32_t        fm_pending_write_idx = FASTMEM_SITE_NONE;

/* Telemetry counters (printed when FASTMEM_LOG=1). */
static uint64_t fm_stat_veh_total        = 0;
static uint64_t fm_stat_veh_map_direct   = 0;
static uint64_t fm_stat_map_eager        = 0;
static uint64_t fm_stat_veh_w_direct     = 0;
static uint64_t fm_stat_veh_w_upgrade    = 0;
static uint64_t fm_stat_veh_w_miss       = 0;
static uint64_t fm_stat_veh_w_nonram     = 0;
static uint64_t fm_stat_map_w_eager      = 0;
static uint64_t fm_stat_w_prot_smc       = 0;
static uint64_t fm_stat_w_prot_reval     = 0;
static uint64_t fm_stat_w_upg_vp         = 0;
static uint64_t fm_stat_w_upg_remap      = 0;
static uint64_t fm_stat_veh_slow_miss    = 0;
static uint64_t fm_stat_veh_slow_guard   = 0;
static uint64_t fm_stat_veh_slow_nonram  = 0;
static uint64_t fm_stat_veh_slow_churn   = 0;
static uint64_t fm_stat_veh_slow_already = 0;
static uint64_t fm_stat_backpatched      = 0;
static uint64_t fm_stat_splits           = 0;
static uint64_t fm_stat_unmaps           = 0;
static uint64_t fm_stat_unmap_invlpg     = 0;
static uint64_t fm_stat_unmap_reval      = 0;
static uint64_t fm_stat_unmap_evict_ar   = 0;
static uint64_t fm_stat_unmap_flush      = 0;
static uint64_t fm_stat_flushes          = 0;
static uint64_t fm_stat_evictions        = 0;
static uint64_t fm_stat_ctx_switches     = 0;
static uint64_t fm_stat_cpl_fast         = 0;
static uint64_t fm_stat_cr3_fast         = 0;
static uint64_t fm_stat_ctx_hits         = 0;
static uint64_t fm_stat_ctx_misses       = 0;
static uint64_t fm_stat_pt_skips         = 0;
static uint64_t fm_stat_pt_scans         = 0;
static uint64_t fm_stat_veh_inv          = 0;
static uint64_t fm_stat_veh_cpl_mis      = 0;
static uint64_t fm_stat_veh_cr3_mis      = 0;
static uint32_t fm_stat_mis_logged       = 0;
static uint64_t fm_stat_map_fail         = 0;
static uint64_t fm_stat_split_fail       = 0;
static uint64_t fm_stat_site_overflow    = 0;
static uint32_t fm_stat_map_peak         = 0;
static uint32_t fm_stat_bp_logged        = 0;
static uint32_t fm_stat_bp_non11_logged  = 0;
static uint64_t fm_stat_bp_reason[16];
static uint64_t fm_stat_nr_sub[2][10];
static uint64_t fm_stat_nr_pending_r     = 0;
static uint64_t fm_stat_nr_pending_w     = 0;
static uint64_t fm_stat_nr_eager_r       = 0;
static uint64_t fm_stat_nr_eager_w       = 0;
static uint64_t fm_stat_agp_maps         = 0;
static uint64_t fm_stat_agp_flushes      = 0;
static uint64_t fm_stat_agp_unmap_single = 0;
static uint64_t fm_stat_agp_churn_skips  = 0;
static uint64_t fm_stat_ad_evicts        = 0;
static uint64_t fm_stat_pde_revals       = 0;

static inline void
fm_lock_acquire(void)
{
    if (fm_lock_depth++ == 0u) {
        while (atomic_flag_test_and_set_explicit(&fm_lock, memory_order_acquire)) {
#    if defined(__GNUC__) || defined(__clang__)
            __builtin_ia32_pause();
#    endif
        }
    }
}

static inline void
fm_lock_release(void)
{
    if (--fm_lock_depth == 0u)
        atomic_flag_clear_explicit(&fm_lock, memory_order_release);
}

static inline uint32_t
fm_hash_rip(uintptr_t rip)
{
    uint64_t x = (uint64_t) rip;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (uint32_t) x & FASTMEM_HASH_MASK;
}

static inline int
fm_jit_bounds_ready(void)
{
    if (UNLIKELY(fm_jit_base == 0))
        codegen_allocator_get_bounds(&fm_jit_base, &fm_jit_end);
    return fm_jit_base != 0;
}

static uint32_t
fm_site_find_idx(uintptr_t insn_rip)
{
    uint32_t slot = fm_hash_rip(insn_rip);

    while (1) {
        const uint32_t entry = fm_hash[slot];
        if (entry == 0u)
            return FASTMEM_SITE_NONE;
        const uint32_t idx = entry - 1u;
        if (fm_sites[idx].insn_rip == insn_rip)
            return idx;
        slot = (slot + 1u) & FASTMEM_HASH_MASK;
    }
}

static void
fm_hash_insert(uint32_t idx, uintptr_t insn_rip)
{
    uint32_t slot = fm_hash_rip(insn_rip);

    while (fm_hash[slot] != 0u)
        slot = (slot + 1u) & FASTMEM_HASH_MASK;
    fm_hash[slot] = idx + 1u;
}

/* Knuth Algorithm R backward-shift deletion: zero tombstones, O(1) lookup forever. */
static void
fm_hash_delete(uintptr_t insn_rip)
{
    uint32_t slot = fm_hash_rip(insn_rip);

    while (1) {
        const uint32_t entry = fm_hash[slot];
        if (entry == 0u)
            return;
        if (fm_sites[entry - 1u].insn_rip == insn_rip)
            break;
        slot = (slot + 1u) & FASTMEM_HASH_MASK;
    }

    uint32_t empty = slot;
    uint32_t scan  = (slot + 1u) & FASTMEM_HASH_MASK;
    while (fm_hash[scan] != 0u) {
        const uint32_t entry   = fm_hash[scan];
        const uint32_t home    = fm_hash_rip(fm_sites[entry - 1u].insn_rip);
        const uint32_t d_empty = (empty - home) & FASTMEM_HASH_MASK;
        const uint32_t d_scan  = (scan - home) & FASTMEM_HASH_MASK;

        if (d_empty < d_scan) {
            fm_hash[empty] = entry;
            empty          = scan;
        }
        scan = (scan + 1u) & FASTMEM_HASH_MASK;
    }
    fm_hash[empty] = 0u;
}

static int
fm_arena_ensure_tables_locked(fastmem_arena_t *ar)
{
    if (ar->mapped_bm != NULL) {
        if (!ar->cpl3 && (ar->vpage_churn == NULL))
            ar->vpage_churn = (uint8_t *) calloc(FASTMEM_NUM_VPAGES, sizeof(uint8_t));
        return 1;
    }

    ar->split_bm    = (uint64_t *) calloc(FASTMEM_BM_WORDS, sizeof(uint64_t));
    ar->mapped_bm   = (uint64_t *) calloc(FASTMEM_BM_WORDS, sizeof(uint64_t));
    ar->writable_bm = (uint64_t *) calloc(FASTMEM_BM_WORDS, sizeof(uint64_t));
    ar->mapped_pfn  = (uint32_t *) calloc(FASTMEM_NUM_VPAGES, sizeof(uint32_t));
    ar->ring        = (uint32_t *) calloc(FASTMEM_RING_SIZE, sizeof(uint32_t));
    ar->vpage_churn = ar->cpl3 ? NULL : (uint8_t *) calloc(FASTMEM_NUM_VPAGES, sizeof(uint8_t));

    if (!ar->split_bm || !ar->mapped_bm || !ar->writable_bm || !ar->mapped_pfn || !ar->ring || (!ar->cpl3 && !ar->vpage_churn)) {
        free(ar->split_bm);
        free(ar->mapped_bm);
        free(ar->writable_bm);
        free(ar->mapped_pfn);
        free(ar->ring);
        free(ar->vpage_churn);
        ar->split_bm = ar->mapped_bm = ar->writable_bm = NULL;
        ar->mapped_pfn = ar->ring = NULL;
        ar->vpage_churn           = NULL;
        return 0;
    }
    return 1;
}

static inline void
fm_pfn_writable_inc_locked(uint32_t pfn)
{
    if ((fm_pfn_writable_cnt != NULL) && (pfn < fm_pfn_cnt))
        atomic_fetch_add_explicit(&fm_pfn_writable_cnt[pfn], 1u, memory_order_release);
}

static inline void
fm_pfn_writable_dec_locked(uint32_t pfn)
{
    if ((fm_pfn_writable_cnt != NULL) && (pfn < fm_pfn_cnt)) {
        uint16_t cur = atomic_load_explicit(&fm_pfn_writable_cnt[pfn], memory_order_relaxed);
        if (cur > 0u)
            atomic_store_explicit(&fm_pfn_writable_cnt[pfn], (uint16_t) (cur - 1u), memory_order_release);
    }
}

static inline void
fm_clear_writable_meta_locked(fastmem_arena_t *ar, uint32_t vpage)
{
    if (ar->writable_bm == NULL)
        return;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);

    if (!(ar->writable_bm[word] & bit))
        return;

    ar->writable_bm[word] &= ~bit;
    if (ar->writable_cnt > 0u)
        ar->writable_cnt--;
    if (fm_total_writable > 0u)
        fm_total_writable--;
    const uint32_t pidx = vpage >> 10;
    if (ar->pidx_writable_cnt[pidx] > 0u)
        ar->pidx_writable_cnt[pidx]--;
    fm_pfn_writable_dec_locked(ar->mapped_pfn[vpage]);
}

static inline void
fm_set_writable_meta_locked(fastmem_arena_t *ar, uint32_t vpage, uint32_t pfn)
{
    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);

    if (ar->writable_bm[word] & bit)
        return;

    ar->writable_bm[word] |= bit;
    ar->writable_cnt++;
    fm_total_writable++;
    ar->pidx_writable_cnt[vpage >> 10]++;
    fm_pfn_writable_inc_locked(pfn);
}

static inline int
fm_vpage_is_churning(const fastmem_arena_t *ar, uint32_t vpage)
{
    /* Only quarantine ephemeral Ring-0 scratch windows (e.g. VxD/VMM sliding
       mappings); never quarantine Ring-3 user-space virtual addresses, which
       games legitimately reuse across streaming world alloc/free cycles. */
    return (!ar->cpl3) && (ar->vpage_churn != NULL) && (ar->vpage_churn[vpage] >= FASTMEM_VPAGE_CHURN_LIMIT);
}

static inline void
fm_clear_agp_meta_locked(fastmem_arena_t *ar, uint32_t vpage)
{
    if (ar->agp_bm == NULL)
        return;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);

    if (!(ar->agp_bm[word] & bit))
        return;

    ar->agp_bm[word] &= ~bit;
    if (ar->agp_cnt > 0u)
        ar->agp_cnt--;
    const uint32_t pidx = vpage >> 10;
    if (ar->pidx_agp_cnt[pidx] > 0u)
        ar->pidx_agp_cnt[pidx]--;
    const uint32_t bucket = ar->mapped_pte_pfn[vpage] & FM_AGP_HASH_MASK;
    uint16_t       bcur   = atomic_load_explicit(&fm_agp_pfn_cnt[bucket], memory_order_relaxed);
    if (bcur > 0u)
        atomic_store_explicit(&fm_agp_pfn_cnt[bucket], (uint16_t) (bcur - 1u), memory_order_release);
    uint32_t cur = atomic_load_explicit(&fm_total_agp_mapped, memory_order_relaxed);
    if (cur > 0u)
        atomic_store_explicit(&fm_total_agp_mapped, cur - 1u, memory_order_release);
}

static int
fm_arena_ensure_agp_tables_locked(fastmem_arena_t *ar)
{
    if (ar->agp_bm != NULL)
        return 1;

    ar->agp_bm         = (uint64_t *) calloc(FASTMEM_BM_WORDS, sizeof(uint64_t));
    ar->mapped_pte_pfn = (uint32_t *) calloc(FASTMEM_NUM_VPAGES, sizeof(uint32_t));
    if (!ar->agp_bm || !ar->mapped_pte_pfn) {
        free(ar->agp_bm);
        free(ar->mapped_pte_pfn);
        ar->agp_bm         = NULL;
        ar->mapped_pte_pfn = NULL;
        return 0;
    }
    return 1;
}

static void
fm_unmap_page_locked(fastmem_arena_t *ar, uint32_t vpage, int count_churn)
{
    if (ar->mapped_bm == NULL)
        return;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);

    if (!(ar->mapped_bm[word] & bit))
        return;

    fm_clear_writable_meta_locked(ar, vpage);
    fm_clear_agp_meta_locked(ar, vpage);

    ar->mapped_bm[word] &= ~bit;
    if (ar->mapped_cnt > 0u)
        ar->mapped_cnt--;
    if (fm_total_mapped > 0u)
        fm_total_mapped--;

    if (count_churn && !ar->cpl3 && (ar->vpage_churn != NULL) && (ar->vpage_churn[vpage] < 255u))
        ar->vpage_churn[vpage]++;

    const uint32_t pidx = vpage >> 10;
    if (ar->pidx_cnt[pidx] > 0u) {
        if (--ar->pidx_cnt[pidx] == 0u) {
            ar->pidx_bm[pidx >> 6] &= ~(1ULL << (pidx & 63u));
            ar->shadow_pde[pidx] = 0u;
        }
    }

    void *target = (void *) (ar->read_base + ((uintptr_t) vpage << 12));
    pUnmapViewOfFile2(GetCurrentProcess(), target, MEM_PRESERVE_PLACEHOLDER);
    fm_stat_unmaps++;
}

static void
fm_protect_page_ro_locked(fastmem_arena_t *ar, uint32_t vpage)
{
    if ((ar->writable_bm == NULL) || (ar->mapped_bm == NULL))
        return;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);
    if (!(ar->writable_bm[word] & bit))
        return;

    DWORD old_prot = 0;
    void *target   = (void *) (ar->read_base + ((uintptr_t) vpage << 12));
    if (VirtualProtect(target, 4096, PAGE_READONLY, &old_prot)) {
        fm_clear_writable_meta_locked(ar, vpage);
    } else {
        /* Fallback: unmap completely if VirtualProtect ever fails. */
        fm_unmap_page_locked(ar, vpage, 0);
    }
}

static uint32_t
fm_protect_pidx_ro_locked(fastmem_arena_t *ar, uint32_t pidx)
{
    uint32_t cnt = 0u;

    if ((ar->writable_bm == NULL) || (ar->pidx_writable_cnt[pidx] == 0u))
        return 0u;

    const uint32_t base_w = pidx << 4;
    for (uint32_t j = 0; j < 16u; j++) {
        uint64_t bits = ar->writable_bm[base_w + j];
        while (bits) {
            const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
            const uint32_t vpage = ((base_w + j) << 6) | b;
            bits &= bits - 1ULL;
            fm_protect_page_ro_locked(ar, vpage);
            cnt++;
        }
    }
    return cnt;
}

static int
fm_upgrade_page_rw_locked(fastmem_arena_t *ar, uint32_t vpage, uint64_t ram_offset)
{
    if (!fm_arena_ready || (fm_section == NULL) || !ar->valid || (ar->mapped_bm == NULL) || (ar->writable_bm == NULL))
        return 0;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);
    if (!(ar->mapped_bm[word] & bit))
        return 0;
    if (ar->writable_bm[word] & bit)
        return 1;

    const uint32_t pfn = (uint32_t) (ram_offset >> 12);
    if (ar->mapped_pfn[vpage] != pfn)
        return 0;

    void *target   = (void *) (ar->read_base + ((uintptr_t) vpage << 12));
    DWORD old_prot = 0;
    if (VirtualProtect(target, 4096, PAGE_READWRITE, &old_prot)) {
        fm_set_writable_meta_locked(ar, vpage, pfn);
        fm_stat_w_upg_vp++;
        return 1;
    }

    /* View was originally created PAGE_READONLY; replace with a PAGE_READWRITE view. */
    pUnmapViewOfFile2(GetCurrentProcess(), target, MEM_PRESERVE_PLACEHOLDER);
    void *mapped = pMapViewOfFile3(fm_section, GetCurrentProcess(), target,
                                   ram_offset, 4096,
                                   MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                   NULL, 0);
    if (mapped == NULL) {
        fm_stat_map_fail++;
        /* Placeholder is now unmapped; clean up read metadata so state stays exact. */
        fm_clear_agp_meta_locked(ar, vpage);
        ar->mapped_bm[word] &= ~bit;
        if (ar->mapped_cnt > 0u)
            ar->mapped_cnt--;
        if (fm_total_mapped > 0u)
            fm_total_mapped--;
        const uint32_t pidx = vpage >> 10;
        if (ar->pidx_cnt[pidx] > 0u) {
            if (--ar->pidx_cnt[pidx] == 0u) {
                ar->pidx_bm[pidx >> 6] &= ~(1ULL << (pidx & 63u));
                ar->shadow_pde[pidx] = 0u;
            }
        }
        return 0;
    }

    fm_set_writable_meta_locked(ar, vpage, pfn);
    fm_stat_w_upg_remap++;
    return 1;
}

static uint32_t
fm_unmap_pidx_locked(fastmem_arena_t *ar, uint32_t pidx, int count_churn)
{
    uint32_t cnt = 0u;

    if ((ar->mapped_bm == NULL) || (ar->pidx_cnt[pidx] == 0u))
        return 0u;

    const uint32_t base_w = pidx << 4;
    for (uint32_t j = 0; j < 16u; j++) {
        uint64_t bits = ar->mapped_bm[base_w + j];
        while (bits) {
            const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
            const uint32_t vpage = ((base_w + j) << 6) | b;
            bits &= bits - 1ULL;
            fm_unmap_page_locked(ar, vpage, count_churn);
            cnt++;
        }
    }
    return cnt;
}

static uint32_t
fm_flush_arena_locked(fastmem_arena_t *ar)
{
    uint32_t cnt = 0u;

    if ((ar->mapped_bm != NULL) && (ar->mapped_cnt != 0u)) {
        for (uint32_t w = 0; w < 16u; w++) {
            uint64_t pbits = ar->pidx_bm[w];
            while (pbits) {
                const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
                const uint32_t pidx = (w << 6) | pb;
                pbits &= pbits - 1ULL;
                cnt += fm_unmap_pidx_locked(ar, pidx, 0);
            }
        }
    }
    if (ar->vpage_churn != NULL)
        memset(ar->vpage_churn, 0, FASTMEM_NUM_VPAGES);
    ar->ring_head = 0u;
    ar->ring_tail = 0u;
    ar->valid     = 0u;
    return cnt;
}

static void
fm_evict_if_needed_locked(fastmem_arena_t *ar)
{
    /* Only evict live pages when ar->mapped_cnt actually hits FASTMEM_MAX_PAGES. */
    while ((ar->ring_head - ar->ring_tail) >= FASTMEM_RING_SIZE) {
        if (ar->ring_tail == ar->ring_head)
            break;
        const uint32_t old_vpage = ar->ring[ar->ring_tail & FASTMEM_RING_MASK];
        ar->ring_tail++;
        if (ar->mapped_cnt >= FASTMEM_MAX_PAGES) {
            if (ar->mapped_bm[old_vpage >> 6] & (1ULL << (old_vpage & 63u))) {
                fm_unmap_page_locked(ar, old_vpage, 0);
                fm_stat_evictions++;
            }
        }
    }
    while (ar->mapped_cnt >= FASTMEM_MAX_PAGES) {
        if (ar->ring_tail == ar->ring_head)
            break;
        const uint32_t old_vpage = ar->ring[ar->ring_tail & FASTMEM_RING_MASK];
        ar->ring_tail++;
        if (ar->mapped_bm[old_vpage >> 6] & (1ULL << (old_vpage & 63u))) {
            fm_unmap_page_locked(ar, old_vpage, 0);
            fm_stat_evictions++;
        }
    }
}

static int
fm_map_page_locked(fastmem_arena_t *ar, uint32_t vpage, uint64_t ram_offset,
                   uint32_t pde_masked, uint32_t pt_pfn, int record_pde, int want_write,
                   int is_agp, uint32_t pte_pfn)
{
    if (!fm_arena_ready || (fm_section == NULL) || !ar->valid)
        return 0;
    if ((vpage < LOOKUP_HI_FIRST) || (vpage >= FASTMEM_NUM_VPAGES))
        return 0;
    if ((ram_offset & 0xfffULL) || ((ram_offset + 4096ULL) > fm_section_size))
        return 0;
    if (!fm_arena_ensure_tables_locked(ar))
        return 0;
    if (is_agp && !fm_arena_ensure_agp_tables_locked(ar))
        return 0;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);
    const uint32_t pfn  = (uint32_t) (ram_offset >> 12);

    if (ar->mapped_bm[word] & bit) {
        const int was_agp = (ar->agp_bm != NULL) && ((ar->agp_bm[word] & bit) != 0ULL);
        if ((ar->mapped_pfn[vpage] == pfn) && (was_agp == is_agp)
            && (!is_agp || (ar->mapped_pte_pfn[vpage] == pte_pfn))) {
            if (want_write && !(ar->writable_bm[word] & bit))
                return fm_upgrade_page_rw_locked(ar, vpage, ram_offset);
            return 1;
        }
        fm_unmap_page_locked(ar, vpage, 0);
    }

    fm_evict_if_needed_locked(ar);

    void *target = (void *) (ar->read_base + ((uintptr_t) vpage << 12));
    if (!(ar->split_bm[word] & bit)) {
        if (!VirtualFree(target, 4096, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            const DWORD err = GetLastError();
            /* ERROR_INVALID_ADDRESS (487) occurs harmlessly when both adjacent
               pages were already split, leaving this exact 4 KB slot isolated. */
            if (err != ERROR_INVALID_ADDRESS) {
                fm_stat_split_fail++;
                return 0;
            }
        }
        ar->split_bm[word] |= bit;
        fm_stat_splits++;
    }

    const ULONG prot   = want_write ? PAGE_READWRITE : PAGE_READONLY;
    void       *mapped = pMapViewOfFile3(fm_section, GetCurrentProcess(), target,
                                         ram_offset, 4096,
                                         MEM_REPLACE_PLACEHOLDER, prot,
                                         NULL, 0);
    if (mapped == NULL) {
        fm_stat_map_fail++;
        return 0;
    }

    ar->mapped_bm[word] |= bit;
    ar->mapped_pfn[vpage] = pfn;
    ar->mapped_cnt++;
    fm_total_mapped++;
    if (fm_total_mapped > fm_stat_map_peak)
        fm_stat_map_peak = fm_total_mapped;

    if (is_agp) {
        ar->agp_bm[word] |= bit;
        ar->mapped_pte_pfn[vpage] = pte_pfn;
        ar->agp_cnt++;
        ar->pidx_agp_cnt[vpage >> 10]++;
        atomic_fetch_add_explicit(&fm_agp_pfn_cnt[pte_pfn & FM_AGP_HASH_MASK], 1u, memory_order_release);
        atomic_fetch_add_explicit(&fm_total_agp_mapped, 1u, memory_order_release);
        fm_stat_agp_maps++;
    }

    if (want_write)
        fm_set_writable_meta_locked(ar, vpage, pfn);

    const uint32_t pidx = vpage >> 10;
    if (ar->pidx_cnt[pidx]++ == 0u) {
        ar->pidx_bm[pidx >> 6] |= (1ULL << (pidx & 63u));
        if (record_pde) {
            ar->shadow_pde[pidx]    = pde_masked;
            ar->pt_global_gen[pidx] = fm_pt_global_gen;
            if (pt_pfn != 0xffffffffu) {
                mem_fastmem_pt_watch_check_arm(pt_pfn);
                ar->pt_seq[pidx] = fm_pt_write_seq[pt_pfn & FM_PT_SEQ_MASK];
            } else {
                ar->pt_seq[pidx] = 0u;
            }
        }
    }

    ar->ring[ar->ring_head & FASTMEM_RING_MASK] = vpage;
    ar->ring_head++;
    return 1;
}

static inline int
fm_decode_ram_offset(uint32_t vpage, uintptr_t rl_ptr, uint64_t *ram_offset_out)
{
    const uint64_t ram_bytes = (uint64_t) mem_size << 10;

    if ((rl_ptr == (uintptr_t) LOOKUP_INV) || (ram == NULL) || (ram_bytes == 0ULL))
        return 0;
    if (!mem_a20_state || cpu_dr_armed)
        return 0;

    const uintptr_t host_ptr = rl_ptr + ((uintptr_t) vpage << 12);
    const uintptr_t ram_base = (uintptr_t) ram;
    if ((host_ptr < ram_base) || (host_ptr >= (ram_base + (uintptr_t) ram_bytes)))
        return 0;

    const uint64_t off = (uint64_t) (host_ptr - ram_base);
    if ((off & 0xfffULL) || ((off + 4096ULL) > ram_bytes) || ((off + 4096ULL) > (uint64_t) fm_section_size))
        return 0;

    *ram_offset_out = off;
    return 1;
}

/* Verify that vpage -> ram_off matches the live guest page table of arena `ar`
   (including Present, Accessed, and Ring-3 User bits), supporting both direct
   RAM mappings and write-watched AGP GART aperture mappings backed by RAM.
   Returns:
     FM_VERIFY_OK (1)        : valid to map (*can_write_out, *is_agp_out, *pte_pfn_out set)
     FM_VERIFY_FAIL (0)      : genuinely unmappable (non-RAM / RO / tracked / PA mismatch)
     FM_VERIFY_AD_STALE (-1) : valid PA/perms, only Accessed(0x20) or Dirty(0x40) bit cleared
     FM_VERIFY_PDE_STALE (-2): live architectural PDE changed while ar->pidx_cnt[pidx] > 0 */
static int
fm_verify_live_pt_for_map(const fastmem_arena_t *ar, uint32_t vpage, uint64_t ram_off,
                          int require_write, uint32_t *pde_masked_out,
                          uint32_t *pt_pfn_out, int *can_write_out,
                          int *is_agp_out, uint32_t *pte_pfn_out, uint32_t *fail_sub_out)
{
    const uint32_t pfn        = (uint32_t) (ram_off >> 12);
    const int      pfn_ram_wr = mem_fastmem_pfn_is_writable_ram(pfn);

    if (fail_sub_out)
        *fail_sub_out = 0u;
    *is_agp_out  = 0;
    *pte_pfn_out = pfn;

    if (!ar->paging) {
        *pde_masked_out = 0u;
        *pt_pfn_out     = 0xffffffffu;
        *can_write_out  = pfn_ram_wr;
        if (require_write && !pfn_ram_wr && fail_sub_out)
            *fail_sub_out = 8u;
        return require_write ? (pfn_ram_wr ? FM_VERIFY_OK : FM_VERIFY_FAIL) : FM_VERIFY_OK;
    }

    const uint32_t *pd = mem_fastmem_pt_ptr(ar->cr3_phys);
    if (pd == NULL) {
        if (fail_sub_out) *fail_sub_out = 1u;
        return FM_VERIFY_FAIL;
    }

    const uint32_t pidx       = vpage >> 10;
    const uint32_t pde        = pd[pidx];
    const uint32_t base_r     = ar->cpl3 ? 0x05u : 0x01u; /* Present [| User] */
    const uint32_t r_need     = base_r | 0x20u;           /* + Accessed */
    const uint32_t base_w     = base_r | ((ar->cpl3 || ar->wp_on) ? 0x02u : 0x00u);
    const uint32_t w_pde_need = r_need | ((ar->cpl3 || ar->wp_on) ? 0x02u : 0x00u);
    const uint32_t w_pte_need = w_pde_need | 0x40u;       /* + Dirty */
    const uint32_t pde_mask   = pde & FM_PDE_ARCH_MASK;

    if ((pde & base_r) != base_r) {
        if (fail_sub_out) *fail_sub_out = 2u;
        return FM_VERIFY_FAIL;
    }
    if ((pde & 0x20u) == 0u) {
        if (fail_sub_out) *fail_sub_out = 2u;
        return FM_VERIFY_AD_STALE;
    }

    if ((ar->pidx_cnt[pidx] > 0u) && (ar->shadow_pde[pidx] != pde_mask)) {
        if (fail_sub_out) *fail_sub_out = 3u;
        return FM_VERIFY_PDE_STALE;
    }

    if (ar->pse_on && (pde & 0x80u)) {
        if ((cpu_features & CPU_FEATURE_PSE36) && (pde & 0x1e000u)) {
            if (fail_sub_out) *fail_sub_out = 4u;
            return FM_VERIFY_FAIL;
        }
        const uint32_t pse_pa = (pde & ~0x3fffffu) | ((vpage & 0x3ffu) << 12);
        if ((uint64_t) pse_pa != ram_off) {
            if (fail_sub_out) *fail_sub_out = 4u;
            return FM_VERIFY_FAIL;
        }
        const int cw    = pfn_ram_wr && ((pde & w_pte_need) == w_pte_need);
        *pde_masked_out = pde_mask;
        *pt_pfn_out     = 0xffffffffu;
        *can_write_out  = cw;
        if (require_write && !cw) {
            if (pfn_ram_wr && ((pde & base_w) == base_w) && ((pde & 0x40u) == 0u))
                return FM_VERIFY_AD_STALE;
            if (fail_sub_out)
                *fail_sub_out = pfn_ram_wr ? 9u : 8u;
            return FM_VERIFY_FAIL;
        }
        return FM_VERIFY_OK;
    }

    const uint32_t  pt_phys = pde & ~0xfffu;
    const uint32_t *pt      = mem_fastmem_pt_ptr(pt_phys);
    if (pt == NULL) {
        if (fail_sub_out) *fail_sub_out = 5u;
        return FM_VERIFY_FAIL;
    }

    const uint32_t pte    = pt[vpage & 0x3ffu];
    const uint32_t pte_pa = pte & ~0xfffu;
    if ((pte & base_r) != base_r) {
        if (fail_sub_out) *fail_sub_out = 6u;
        return FM_VERIFY_FAIL;
    }

    int is_agp = 0;
    if ((uint64_t) pte_pa != ram_off) {
        if (!mem_fastmem_agp_check(pte_pa, ram_off)) {
            if (fail_sub_out) *fail_sub_out = 7u;
            return FM_VERIFY_FAIL;
        }
        if (UNLIKELY(fm_agp_pfn_churn[(pte_pa >> 12) & FM_AGP_HASH_MASK] >= FASTMEM_AGP_CHURN_LIMIT))
            return FM_VERIFY_AGP_CHURN;
        is_agp = 1;
    }

    if ((pte & 0x20u) == 0u) {
        if (fail_sub_out) *fail_sub_out = 6u;
        return FM_VERIFY_AD_STALE;
    }

    const int cw    = pfn_ram_wr && ((pde & w_pde_need) == w_pde_need) && ((pte & w_pte_need) == w_pte_need);
    *pde_masked_out = pde_mask;
    *pt_pfn_out     = pt_phys >> 12;
    *can_write_out  = cw;
    *is_agp_out     = is_agp;
    *pte_pfn_out    = pte_pa >> 12;
    if (require_write && !cw) {
        if (pfn_ram_wr && ((pde & base_w) == base_w) && ((pte & base_w) == base_w) && ((pte & 0x40u) == 0u))
            return FM_VERIFY_AD_STALE;
        if (fail_sub_out)
            *fail_sub_out = pfn_ram_wr ? 9u : 8u;
        return FM_VERIFY_FAIL;
    }
    return FM_VERIFY_OK;
}

static uint64_t
fm_compute_pd_sig(const uint32_t *pd)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    for (uint32_t i = 0; i < 512u; i++) {
        const uint32_t v = pd[i] & (FM_PDE_ARCH_MASK & ~0x20u);
        if (v != 0u) {
            h ^= ((uint64_t) i << 32) | (uint64_t) v;
            h *= 0x100000001b3ULL;
        }
    }
    return h;
}

/* Revalidate a single active PDE slot `pidx` in arena `ar` against `pd[pidx]`. */
static void
fm_revalidate_pidx_locked(fastmem_arena_t *ar, const uint32_t *pd, uint32_t pidx,
                          uint32_t cur_pse, uint32_t need)
{
    if (ar->pidx_cnt[pidx] == 0u)
        return;

    const uint32_t w_pde_need = need | ((ar->cpl3 || ar->wp_on) ? 0x02u : 0x00u);
    const uint32_t w_pte_need = w_pde_need | 0x40u;
    const uint32_t pde        = pd[pidx];
    const uint32_t pde_mask   = pde & FM_PDE_ARCH_MASK;

    if ((pde & need) != need) {
        fm_stat_unmap_reval += fm_unmap_pidx_locked(ar, pidx, 1);
        return;
    }
    if (cur_pse && (pde & 0x80u)) {
        if (((cpu_features & CPU_FEATURE_PSE36) && (pde & 0x1e000u))
            || (ar->shadow_pde[pidx] != pde_mask)) {
            fm_stat_unmap_reval += fm_unmap_pidx_locked(ar, pidx, 1);
        } else if ((ar->pidx_writable_cnt[pidx] > 0u) && ((pde & w_pte_need) != w_pte_need)) {
            fm_stat_w_prot_reval += fm_protect_pidx_ro_locked(ar, pidx);
        } else {
            fm_stat_pt_skips++;
        }
        return;
    }

    const uint32_t pt_phys = pde & ~0xfffu;
    const uint32_t pt_pfn  = pt_phys >> 12;

    if ((ar->shadow_pde[pidx] == pde_mask)
        && (ar->pt_global_gen[pidx] == fm_pt_global_gen)
        && mem_fastmem_pt_watch_check_arm(pt_pfn)
        && (fm_pt_write_seq[pt_pfn & FM_PT_SEQ_MASK] == ar->pt_seq[pidx])) {
        fm_stat_pt_skips++;
        return;
    }

    fm_stat_pt_scans++;
    const uint32_t *pt = mem_fastmem_pt_ptr(pt_phys);
    if (pt == NULL) {
        fm_stat_unmap_reval += fm_unmap_pidx_locked(ar, pidx, 1);
        return;
    }

    const int      pde_w_ok  = ((pde & w_pde_need) == w_pde_need);
    const uint32_t base_need = ar->cpl3 ? 0x05u : 0x01u;
    const uint32_t base_w    = pidx << 4;
    for (uint32_t j = 0; j < 16u; j++) {
        uint64_t bits = ar->mapped_bm[base_w + j];
        while (bits) {
            const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
            const uint32_t vpage = ((base_w + j) << 6) | b;
            bits &= bits - 1ULL;

            const uint32_t pte        = pt[vpage & 0x3ffu];
            const int      is_agp     = (ar->agp_bm != NULL) && ((ar->agp_bm[base_w + j] & (1ULL << b)) != 0ULL);
            const uint32_t expect_pfn = is_agp ? ar->mapped_pte_pfn[vpage] : ar->mapped_pfn[vpage];
            if (((pte & need) != need) || ((pte >> 12) != expect_pfn)) {
                /* Only count true remaps/unmaps toward churn quarantine;
                   OS working-set aging that merely clears the Accessed bit
                   (0x20) on an unchanged PFN, or AGP unmaps, must never
                   quarantine pages. */
                const int real_remap = (!is_agp
                                        && (((pte & base_need) != base_need)
                                            || ((pte >> 12) != expect_pfn))) ? 1 : 0;
                fm_unmap_page_locked(ar, vpage, real_remap);
                fm_stat_unmap_reval++;
            } else if ((ar->writable_bm != NULL) && (ar->writable_bm[base_w + j] & (1ULL << b))) {
                if (!pde_w_ok || ((pte & w_pte_need) != w_pte_need)
                    || !mem_fastmem_pfn_is_writable_ram(ar->mapped_pfn[vpage])) {
                    fm_protect_page_ro_locked(ar, vpage);
                    fm_stat_w_prot_reval++;
                }
            }
        }
    }
    if (ar->pidx_cnt[pidx] > 0u) {
        ar->shadow_pde[pidx]    = pde_mask;
        ar->pt_global_gen[pidx] = fm_pt_global_gen;
        mem_fastmem_pt_watch_check_arm(pt_pfn);
        ar->pt_seq[pidx]        = fm_pt_write_seq[pt_pfn & FM_PT_SEQ_MASK];
    }
}

/* Validate only `ar`'s active PDEs against the live guest page tables. */
static void
fm_revalidate_arena_locked(fastmem_arena_t *ar, const uint32_t *pd, uint32_t cur_pse, uint32_t need)
{
    if (ar->mapped_cnt == 0u)
        return;

    for (uint32_t w = 0; w < 16u; w++) {
        uint64_t pbits = ar->pidx_bm[w];
        while (pbits) {
            const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
            const uint32_t pidx = (w << 6) | pb;
            pbits &= pbits - 1ULL;
            fm_revalidate_pidx_locked(ar, pd, pidx, cur_pse, need);
        }
    }
}

static int
fm_verify_live_pt_with_reval(fastmem_arena_t *ar, uint32_t vpage, uint64_t ram_off,
                             int require_write, uint32_t *pde_masked_out,
                             uint32_t *pt_pfn_out, int *can_write_out,
                             int *is_agp_out, uint32_t *pte_pfn_out, uint32_t *fail_sub_out)
{
    int rc = fm_verify_live_pt_for_map(ar, vpage, ram_off, require_write,
                                       pde_masked_out, pt_pfn_out, can_write_out,
                                       is_agp_out, pte_pfn_out, fail_sub_out);
    if (UNLIKELY(rc == FM_VERIFY_PDE_STALE) && ar->paging) {
        const uint32_t *pd = mem_fastmem_pt_ptr(ar->cr3_phys);
        if (pd != NULL) {
            fm_lock_acquire();
            fm_revalidate_pidx_locked(ar, pd, vpage >> 10, ar->pse_on, ar->cpl3 ? 0x25u : 0x21u);
            fm_lock_release();
            fm_stat_pde_revals++;
            rc = fm_verify_live_pt_for_map(ar, vpage, ram_off, require_write,
                                           pde_masked_out, pt_pfn_out, can_write_out,
                                           is_agp_out, pte_pfn_out, fail_sub_out);
        }
    }
    return rc;
}

/* Select or switch to the best arena for the current (CPL3, WP, paging, CR3, PD)
   state and validate only its active PDEs against the live guest page tables. */
static void
fm_select_and_validate_context(uint32_t cur_cpl3, int pde_unchanged_hint)
{
    if (!fm_arena_ready || !mem_fastmem_active)
        return;

    mem_fastmem_pending_vpage       = 0xffffffffu;
    mem_fastmem_pending_write_vpage = 0xffffffffu;
    fm_pending_idx                  = FASTMEM_SITE_NONE;
    fm_pending_write_idx            = FASTMEM_SITE_NONE;

    const int paging_on    = ((cr0 >> 31) && !(cr4 & CR4_PAE) && !mem_held_num
                              && mem_a20_state && !cpu_dr_armed) ? 1 : 0;
    const uint32_t cur_cr3 = cr3 & ~0xfffu;
    const uint32_t cur_pse = (cr4 & CR4_PSE) ? 1u : 0u;
    const uint8_t  cur_wp  = ((is486 || isibm486) && (cr0 & WP_FLAG)) ? 1u : 0u;
    const uint8_t  ar_wp   = cur_cpl3 ? 1u : cur_wp;
    const uint32_t *pd     = paging_on ? mem_fastmem_pt_ptr(cur_cr3) : NULL;

    fm_lock_acquire();

    /* Fast path when PDEs did not change since the last CR3 and this CPL's
       cached arena still matches (paging, CPL3, WP, CR3, PSE): skip PD hashing
       and the 8-arena overlap scan, and validate only this arena's active PDEs. */
    if (pde_unchanged_hint && paging_on && (pd != NULL)) {
        const int last_a = fm_cpl_last_idx[cur_cpl3];
        if (last_a >= 0) {
            fastmem_arena_t *ar = &fm_arenas[last_a];
            if (ar->valid && ar->paging && (ar->cpl3 == (uint8_t) cur_cpl3)
                && (ar->wp_on == ar_wp)
                && (ar->cr3_phys == cur_cr3) && (ar->pse_on == (uint8_t) cur_pse)) {
                const uint32_t need = cur_cpl3 ? 0x25u : 0x21u;
                fm_stat_cr3_fast++;
                fm_revalidate_arena_locked(ar, pd, cur_pse, need);
                ar->last_use              = ++fm_lru_clock;
                fm_cur_arena              = (uint32_t) last_a;
                mem_fastmem_read_base     = ar->read_base;
                mem_fastmem_active_cpl3   = cur_cpl3;
                fm_cpl_fast_idx[cur_cpl3] = last_a;
                fm_lock_release();
                return;
            }
        }
    }

    fm_stat_ctx_switches++;

    if (!paging_on || (pd == NULL)) {
        /* Paging off / PAE / special mode: use arena 0 in non-paged mode. */
        fastmem_arena_t *ar = &fm_arenas[0];
        if (!ar->valid || ar->paging || (ar->cpl3 != (uint8_t) cur_cpl3) || (ar->wp_on != ar_wp)) {
            fm_stat_unmap_evict_ar += fm_flush_arena_locked(ar);
            ar->valid    = 1u;
            ar->paging   = 0u;
            ar->pse_on   = 0u;
            ar->cpl3     = (uint8_t) cur_cpl3;
            ar->wp_on    = ar_wp;
            ar->cr3_phys = 0xffffffffu;
            ar->pd_sig   = 0ULL;
        }
        ar->last_use              = ++fm_lru_clock;
        fm_cur_arena              = 0u;
        mem_fastmem_read_base     = ar->read_base;
        mem_fastmem_active_cpl3   = cur_cpl3;
        fm_cpl_fast_idx[cur_cpl3] = 0;
        fm_cpl_last_idx[cur_cpl3] = 0;
        fm_lock_release();
        return;
    }

    const uint64_t cur_sig  = fm_compute_pd_sig(pd);
    const uint32_t need     = cur_cpl3 ? 0x25u : 0x21u;
    uint32_t       best_idx = 0xffffffffu;
    int64_t        best_scr = -1;
    uint32_t       free_idx = 0xffffffffu;
    uint32_t       lru_idx  = 0u;
    uint64_t       lru_use  = UINT64_MAX;

    /* Pre-scan free and LRU slots first so candidate filtering always knows
       whether an unused arena is still available (even when checking arena 0). */
    for (uint32_t a = 0; a < fm_num_arenas; a++) {
        const fastmem_arena_t *ar = &fm_arenas[a];
        if (!ar->valid) {
            if (free_idx == 0xffffffffu)
                free_idx = a;
        } else if (ar->last_use < lru_use) {
            lru_use = ar->last_use;
            lru_idx = a;
        }
    }

    for (uint32_t a = 0; a < fm_num_arenas; a++) {
        fastmem_arena_t *ar = &fm_arenas[a];

        if (!ar->valid)
            continue;
        if (!ar->paging || (ar->cpl3 != (uint8_t) cur_cpl3) || (ar->wp_on != ar_wp) || (ar->pse_on != (uint8_t) cur_pse))
            continue;

        if (ar->mapped_cnt == 0u) {
            if ((ar->cr3_phys == cur_cr3) && (ar->pd_sig == cur_sig) && (best_scr < 1)) {
                best_idx = a;
                best_scr = 1;
            }
            continue;
        }

        uint32_t preserved      = 0u;
        uint32_t lost           = 0u;
        uint32_t priv_preserved = 0u;
        uint32_t priv_lost      = 0u;

        for (uint32_t w = 0; w < 16u; w++) {
            uint64_t pbits = ar->pidx_bm[w];
            while (pbits) {
                const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
                const uint32_t pidx = (w << 6) | pb;
                pbits &= pbits - 1ULL;

                const uint32_t cnt      = ar->pidx_cnt[pidx];
                const uint32_t live_pde = pd[pidx];
                if (((live_pde & need) == need) && ((live_pde & FM_PDE_ARCH_MASK) == ar->shadow_pde[pidx])) {
                    preserved += cnt;
                    if (pidx < 512u)
                        priv_preserved += cnt;
                } else {
                    lost += cnt;
                    if (pidx < 512u)
                        priv_lost += cnt;
                }
            }
        }

        /* Never hijack another process's hot private arena simply because it
           also mapped shared DLL/AGP pages (>= 2 GB): allocate a free arena or
           recycle the stalest LRU arena instead. */
        if (cur_cpl3) {
            if ((priv_lost > 16u) && (priv_lost >= priv_preserved))
                continue;
            if ((free_idx != 0xffffffffu) && (priv_lost > 0u) && (priv_lost >= priv_preserved))
                continue;
        } else {
            if ((free_idx != 0xffffffffu) && (priv_lost > 32u) && (priv_lost >= priv_preserved))
                continue;
        }

        const int exact_priv = (ar->pd_sig == cur_sig) && (priv_lost == 0u);
        if ((preserved > lost) || (exact_priv && (preserved >= lost))) {
            int64_t scr = (int64_t) preserved - 4 * (int64_t) lost;
            if (exact_priv)
                scr += 65536;
            if (ar->cr3_phys == cur_cr3)
                scr += 16;
            if (scr > best_scr) {
                best_scr = scr;
                best_idx = a;
            }
        }
    }

    fastmem_arena_t *ar;
    if (best_idx != 0xffffffffu) {
        fm_stat_ctx_hits++;
        ar = &fm_arenas[best_idx];
        fm_revalidate_arena_locked(ar, pd, cur_pse, need);
    } else {
        fm_stat_ctx_misses++;
        best_idx = (free_idx != 0xffffffffu) ? free_idx : lru_idx;
        ar       = &fm_arenas[best_idx];
        fm_stat_unmap_evict_ar += fm_flush_arena_locked(ar);
        ar->valid  = 1u;
        ar->paging = 1u;
        ar->pse_on = (uint8_t) cur_pse;
        ar->cpl3   = (uint8_t) cur_cpl3;
        ar->wp_on  = ar_wp;
    }

    ar->cr3_phys              = cur_cr3;
    ar->pd_sig                = cur_sig;
    ar->last_use              = ++fm_lru_clock;
    fm_cur_arena              = best_idx;
    mem_fastmem_read_base     = ar->read_base;
    mem_fastmem_active_cpl3   = cur_cpl3;
    fm_cpl_fast_idx[cur_cpl3] = (int) best_idx;
    fm_cpl_last_idx[cur_cpl3] = (int) best_idx;
    fm_lock_release();
}

static inline void
fm_backpatch_site(fastmem_site_t *site, uint32_t reason_code, uintptr_t fault_addr, uintptr_t base)
{
    if (site->backpatched)
        return;
    const intptr_t rel = (intptr_t) site->slow_stub_rip - (intptr_t) (site->insn_rip + 5u);
    if (rel != (int32_t) rel)
        return;

    uint8_t *p = (uint8_t *) site->insn_rip;
    int32_t  r = (int32_t) rel;
    p[0]       = 0xe9; /* JMP rel32 */
    memcpy(p + 1, &r, sizeof(r));
    site->backpatched = 1;
    fm_stat_backpatched++;
    if (reason_code < 16u)
        fm_stat_bp_reason[reason_code]++;
    if (fm_log_enabled && ((fm_stat_bp_logged < 12u) || ((reason_code != 11u) && (fm_stat_bp_non11_logged < 24u)))) {
        fm_stat_bp_logged++;
        if (reason_code != 11u)
            fm_stat_bp_non11_logged++;
        const uint32_t gpc = codegen_allocator_guest_pc_at((const void *) site->insn_rip);
        const int64_t  va  = (int64_t) fault_addr - (int64_t) base;
        pclog("FASTMEM BP #%u: guest_pc=0x%08x reason=%u guest_va=0x%" PRIx64 " (nf=%u)\n",
              fm_stat_bp_logged, gpc, reason_code, (uint64_t) va, (unsigned) site->nonram_faults);
    }
}

static LONG CALLBACK
fastmem_veh(PEXCEPTION_POINTERS ep)
{
    if (!mem_fastmem_active || (ep == NULL) || (ep->ExceptionRecord == NULL) || (ep->ContextRecord == NULL))
        return EXCEPTION_CONTINUE_SEARCH;

    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if ((er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) || (er->NumberParameters < 2))
        return EXCEPTION_CONTINUE_SEARCH;
    /* Intercept read (0) and write (1) access violations; ignore DEP/exec (8). */
    const ULONG_PTR access_type = er->ExceptionInformation[0];
    if ((access_type != 0) && (access_type != 1))
        return EXCEPTION_CONTINUE_SEARCH;

    const uintptr_t rip        = (uintptr_t) ep->ContextRecord->Rip;
    const uintptr_t fault_addr = (uintptr_t) er->ExceptionInformation[1];
    fastmem_arena_t *ar        = &fm_arenas[fm_cur_arena];
    const uintptr_t arena_lo   = (uintptr_t) ar->alloc;
    const uintptr_t arena_hi   = arena_lo + (uintptr_t) FASTMEM_TOTAL_SIZE;

    if ((fault_addr < arena_lo) || (fault_addr >= arena_hi))
        return EXCEPTION_CONTINUE_SEARCH;
    if (!fm_jit_bounds_ready() || (rip < fm_jit_base) || (rip >= fm_jit_end))
        return EXCEPTION_CONTINUE_SEARCH;

    const uint32_t site_idx = fm_site_find_idx(rip);
    if (site_idx == FASTMEM_SITE_NONE)
        return EXCEPTION_CONTINUE_SEARCH;

    fastmem_site_t *site = &fm_sites[site_idx];
    if (UNLIKELY((uint8_t) access_type != site->is_write))
        return EXCEPTION_CONTINUE_SEARCH;

    fm_stat_veh_total++;

    if (fm_pending_idx != FASTMEM_SITE_NONE) {
        fastmem_site_t *prev = &fm_sites[fm_pending_idx];
        if (prev->in_use && (prev->nonram_faults < 0xffffu)) {
            prev->nonram_faults++;
            fm_stat_nr_pending_r++;
        }
        fm_pending_idx            = FASTMEM_SITE_NONE;
        mem_fastmem_pending_vpage = 0xffffffffu;
    }
    if (fm_pending_write_idx != FASTMEM_SITE_NONE) {
        fastmem_site_t *prev = &fm_sites[fm_pending_write_idx];
        if (prev->in_use && (prev->nonram_faults < 0xffffu)) {
            prev->nonram_faults++;
            fm_stat_nr_pending_w++;
        }
        fm_pending_write_idx            = FASTMEM_SITE_NONE;
        mem_fastmem_pending_write_vpage = 0xffffffffu;
    }

    const uint32_t cur_cpl3 = (CPL == 3) ? 1u : 0u;
    const uint8_t  cur_wp   = ((is486 || isibm486) && (cr0 & WP_FLAG)) ? 1u : 0u;
    if (UNLIKELY(!ar->valid || (ar->cpl3 != (uint8_t) cur_cpl3)
                 || (!ar->cpl3 && (ar->wp_on != cur_wp))
                 || (ar->paging && (ar->cr3_phys != (cr3 & ~0xfffu))))) {
        if (!ar->valid)
            fm_stat_veh_inv++;
        else if (ar->cpl3 != (uint8_t) cur_cpl3)
            fm_stat_veh_cpl_mis++;
        else
            fm_stat_veh_cr3_mis++;
        if (fm_log_enabled && (fm_stat_mis_logged < 8u)) {
            fm_stat_mis_logged++;
            pclog("FASTMEM MIS #%u: pc=0x%08x wr=%u valid=%u ar_cpl3=%u cur_cpl3=%u wp=%u/%u ar_cr3=0x%08x cr3=0x%08x\n",
                  fm_stat_mis_logged, codegen_allocator_guest_pc_at((const void *) rip),
                  (unsigned) site->is_write, (unsigned) ar->valid, (unsigned) ar->cpl3, cur_cpl3,
                  (unsigned) ar->wp_on, (unsigned) cur_wp, ar->cr3_phys, cr3 & ~0xfffu);
        }
        ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    const uintptr_t valid_lo = ar->read_base + ((uintptr_t) LOOKUP_HI_FIRST << 12);
    const uintptr_t valid_hi = ar->read_base + (uintptr_t) FASTMEM_ARENA_SIZE;

    if ((fault_addr >= valid_lo) && (fault_addr < valid_hi)) {
        const uint32_t vpage = (uint32_t) ((fault_addr - ar->read_base) >> 12);

        if (UNLIKELY(fm_vpage_is_churning(ar, vpage))) {
            fm_stat_veh_slow_churn++;
            if (site->nonram_faults < 0xffffu)
                site->nonram_faults++;
            if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                fm_backpatch_site(site, site->is_write ? 14u : 4u, fault_addr, ar->read_base);
            ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        if (site->is_write) {
            const uintptr_t wl = writelookup2[vpage];

            if (wl != (uintptr_t) LOOKUP_INV) {
                uint64_t ram_off    = 0;
                uint32_t pde_masked = 0;
                uint32_t pt_pfn     = 0xffffffffu;
                int      can_write  = 0;
                int      is_agp     = 0;
                uint32_t pte_pfn    = 0u;
                uint32_t fail_sub   = 0u;
                int      vrc        = FM_VERIFY_FAIL;

                if (fm_decode_ram_offset(vpage, wl, &ram_off))
                    vrc = fm_verify_live_pt_with_reval(ar, vpage, ram_off, 1, &pde_masked, &pt_pfn,
                                                       &can_write, &is_agp, &pte_pfn, &fail_sub);

                if (vrc == FM_VERIFY_OK) {
                    int already  = 0;
                    int upgraded = 0;
                    int mapped   = 0;

                    fm_lock_acquire();
                    if ((ar->mapped_bm != NULL) && (ar->mapped_bm[vpage >> 6] & (1ULL << (vpage & 63u)))) {
                        const int was_agp = (ar->agp_bm != NULL) && ((ar->agp_bm[vpage >> 6] & (1ULL << (vpage & 63u))) != 0ULL);
                        if ((ar->writable_bm != NULL) && (ar->writable_bm[vpage >> 6] & (1ULL << (vpage & 63u))))
                            already = 1;
                        else if ((ar->mapped_pfn[vpage] == (uint32_t) (ram_off >> 12))
                                 && (was_agp == is_agp)
                                 && (!is_agp || (ar->mapped_pte_pfn[vpage] == pte_pfn)))
                            upgraded = fm_upgrade_page_rw_locked(ar, vpage, ram_off);
                        else {
                            fm_unmap_page_locked(ar, vpage, 0);
                            mapped = fm_map_page_locked(ar, vpage, ram_off, pde_masked, pt_pfn, ar->paging, 1, is_agp, pte_pfn);
                        }
                    } else {
                        mapped = fm_map_page_locked(ar, vpage, ram_off, pde_masked, pt_pfn, ar->paging, 1, is_agp, pte_pfn);
                    }
                    fm_lock_release();

                    if (upgraded) {
                        site->nonram_faults = 0;
                        fm_stat_veh_w_upgrade++;
                        return EXCEPTION_CONTINUE_EXECUTION;
                    }
                    if (mapped) {
                        site->nonram_faults = 0;
                        fm_stat_veh_w_direct++;
                        return EXCEPTION_CONTINUE_EXECUTION;
                    }
                    if (already)
                        fm_stat_veh_slow_already++;
                } else if (vrc == FM_VERIFY_AGP_CHURN) {
                    fm_stat_agp_churn_skips++;
                    fm_stat_veh_slow_churn++;
                    if (site->nonram_faults < 0xffffu)
                        site->nonram_faults++;
                    if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                        fm_backpatch_site(site, 14u, fault_addr, ar->read_base);
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                } else if (vrc == FM_VERIFY_AD_STALE) {
                    /* OS cleared Accessed/Dirty bit on a still-cached TLB page:
                       evict the stale TLB slot so the slow path walks the PT,
                       sets A/D architecturally, and maps the page eagerly. */
                    if (mem_fastmem_evict_stale_tlb(vpage, 1)) {
                        fm_stat_ad_evicts++;
                        fm_pending_write_idx            = site_idx;
                        mem_fastmem_pending_write_vpage = vpage;
                    }
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                } else {
                    fm_stat_veh_w_nonram++;
                    fm_stat_nr_sub[1][fail_sub < 10u ? fail_sub : 9u]++;
                    if (site->nonram_faults < 0xffffu)
                        site->nonram_faults++;
                    if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                        fm_backpatch_site(site, 11u, fault_addr, ar->read_base);
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            } else if (page_lookup[vpage] != NULL) {
                /* Known write-tracked code / PT / GART page: never enters writelookup2. */
                fm_stat_veh_w_nonram++;
                if (site->nonram_faults < 0xffffu)
                    site->nonram_faults++;
                if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                    fm_backpatch_site(site, 15u, fault_addr, ar->read_base);
                ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                return EXCEPTION_CONTINUE_EXECUTION;
            } else {
                fm_stat_veh_w_miss++;
                if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD) {
                    fm_backpatch_site(site, 12u, fault_addr, ar->read_base);
                } else {
                    fm_pending_write_idx            = site_idx;
                    mem_fastmem_pending_write_vpage = vpage;
                }
                ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        } else {
            const uintptr_t rl = readlookup2[vpage];

            if (rl != (uintptr_t) LOOKUP_INV) {
                uint64_t ram_off    = 0;
                uint32_t pde_masked = 0;
                uint32_t pt_pfn     = 0xffffffffu;
                int      can_write  = 0;
                int      is_agp     = 0;
                uint32_t pte_pfn    = 0u;
                uint32_t fail_sub   = 0u;
                int      vrc        = FM_VERIFY_FAIL;

                if (fm_decode_ram_offset(vpage, rl, &ram_off))
                    vrc = fm_verify_live_pt_with_reval(ar, vpage, ram_off, 0, &pde_masked, &pt_pfn,
                                                       &can_write, &is_agp, &pte_pfn, &fail_sub);

                if (vrc == FM_VERIFY_OK) {
                    int already = 0;
                    int mapped  = 0;

                    fm_lock_acquire();
                    if ((ar->mapped_bm != NULL) && (ar->mapped_bm[vpage >> 6] & (1ULL << (vpage & 63u))))
                        already = 1;
                    else
                        mapped = fm_map_page_locked(ar, vpage, ram_off, pde_masked, pt_pfn, ar->paging, can_write, is_agp, pte_pfn);
                    fm_lock_release();

                    if (mapped) {
                        site->nonram_faults = 0;
                        fm_stat_veh_map_direct++;
                        return EXCEPTION_CONTINUE_EXECUTION;
                    }
                    if (already)
                        fm_stat_veh_slow_already++;
                } else if (vrc == FM_VERIFY_AGP_CHURN) {
                    fm_stat_agp_churn_skips++;
                    fm_stat_veh_slow_churn++;
                    if (site->nonram_faults < 0xffffu)
                        site->nonram_faults++;
                    if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                        fm_backpatch_site(site, 4u, fault_addr, ar->read_base);
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                } else if (vrc == FM_VERIFY_AD_STALE) {
                    /* OS working-set aging cleared Accessed bit on a still-cached
                       read TLB page: evict it so slow path refreshes A bit and
                       eagerly maps the page without penalizing the site. */
                    if (mem_fastmem_evict_stale_tlb(vpage, 0)) {
                        fm_stat_ad_evicts++;
                        fm_pending_idx            = site_idx;
                        mem_fastmem_pending_vpage = vpage;
                    }
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                } else {
                    fm_stat_veh_slow_nonram++;
                    fm_stat_nr_sub[0][fail_sub < 10u ? fail_sub : 9u]++;
                    if (site->nonram_faults < 0xffffu)
                        site->nonram_faults++;
                    if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
                        fm_backpatch_site(site, 1u, fault_addr, ar->read_base);
                    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            } else {
                fm_stat_veh_slow_miss++;
                if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD) {
                    fm_backpatch_site(site, 2u, fault_addr, ar->read_base);
                } else {
                    fm_pending_idx            = site_idx;
                    mem_fastmem_pending_vpage = vpage;
                }
                ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    } else {
        fm_stat_veh_slow_guard++;
        if (site->nonram_faults < 0xffffu)
            site->nonram_faults++;
        if (site->nonram_faults >= FASTMEM_BACKPATCH_THRESHOLD)
            fm_backpatch_site(site, site->is_write ? 13u : 3u, fault_addr, ar->read_base);
    }

    ep->ContextRecord->Rip = (DWORD64) site->slow_stub_rip;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void
fm_atexit_handler(void)
{
    mem_fastmem_log_stats();
}

static int
fm_init_apis(void)
{
    if (fm_api_checked)
        return fm_api_ok;
    fm_api_checked = 1;

    const char *env = getenv("FASTMEM_LOG");
    if (env && (env[0] != '\0') && (env[0] != '0'))
        fm_log_enabled = 1;

    HMODULE hkb = GetModuleHandleW(L"kernelbase.dll");
    if (hkb == NULL)
        hkb = LoadLibraryW(L"kernelbase.dll");
    if (hkb == NULL)
        return 0;

    pVirtualAlloc2    = (pfn_VirtualAlloc2_t) (uintptr_t) GetProcAddress(hkb, "VirtualAlloc2");
    pMapViewOfFile3   = (pfn_MapViewOfFile3_t) (uintptr_t) GetProcAddress(hkb, "MapViewOfFile3");
    pUnmapViewOfFile2 = (pfn_UnmapViewOfFile2_t) (uintptr_t) GetProcAddress(hkb, "UnmapViewOfFile2");

    fm_api_ok = (pVirtualAlloc2 != NULL) && (pMapViewOfFile3 != NULL) && (pUnmapViewOfFile2 != NULL);
    return fm_api_ok;
}

static int
fm_init_arenas(void)
{
    if (fm_arena_ready)
        return 1;
    if (!fm_init_apis()) {
        pclog("Fastmem: Windows 10 1803+ placeholder APIs unavailable; falling back to software TLB.\n");
        return 0;
    }

    memset(fm_arenas, 0, sizeof(fm_arenas));
    fm_num_arenas = 0u;
    for (uint32_t a = 0; a < FASTMEM_NUM_ARENAS; a++) {
        uint8_t *ptr = (uint8_t *) pVirtualAlloc2(GetCurrentProcess(), NULL,
                                                  (SIZE_T) FASTMEM_TOTAL_SIZE,
                                                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                                  PAGE_NOACCESS, NULL, 0);
        if (ptr == NULL)
            break;
        fm_arenas[fm_num_arenas].alloc     = ptr;
        fm_arenas[fm_num_arenas].read_base = (uintptr_t) ptr + (uintptr_t) FASTMEM_GUARD_SIZE;
        fm_num_arenas++;
    }
    if (fm_num_arenas == 0u) {
        pclog("Fastmem: VirtualAlloc2(4 GB + 128 KB placeholder) failed (err=%lu); falling back to software TLB.\n",
              (unsigned long) GetLastError());
        return 0;
    }

    fm_sites      = (fastmem_site_t *) calloc(FASTMEM_SITE_MAX, sizeof(fastmem_site_t));
    fm_hash       = (uint32_t *) calloc(FASTMEM_HASH_SIZE, sizeof(uint32_t));
    fm_chunk_head = (uint32_t *) malloc((size_t) MEM_BLOCK_NR * sizeof(uint32_t));

    if (!fm_sites || !fm_hash || !fm_chunk_head) {
        for (uint32_t a = 0; a < fm_num_arenas; a++)
            VirtualFree(fm_arenas[a].alloc, 0, MEM_RELEASE);
        fm_num_arenas = 0u;
        free(fm_sites);
        free(fm_hash);
        free(fm_chunk_head);
        fm_sites = NULL;
        fm_hash = fm_chunk_head = NULL;
        pclog("Fastmem: out of host memory for site tables; falling back to software TLB.\n");
        return 0;
    }

    for (uint32_t c = 0; c < MEM_BLOCK_NR; c++)
        fm_chunk_head[c] = FASTMEM_SITE_NONE;
    for (uint32_t i = 0; i < (FASTMEM_SITE_MAX - 1u); i++)
        fm_sites[i].next_in_chunk = i + 1u;
    fm_sites[FASTMEM_SITE_MAX - 1u].next_in_chunk = FASTMEM_SITE_NONE;
    fm_site_free_head                             = 0u;
    fm_site_live                                  = 0u;

    fm_cur_arena            = 0u;
    mem_fastmem_read_base   = fm_arenas[0].read_base;
    mem_fastmem_active_cpl3 = 0xffffffffu;

    fm_veh_handle = AddVectoredExceptionHandler(1, fastmem_veh);
    if (fm_veh_handle == NULL) {
        pclog("Fastmem: AddVectoredExceptionHandler failed; falling back to software TLB.\n");
        return 0;
    }

    if (!fm_atexit_reg) {
        atexit(fm_atexit_handler);
        fm_atexit_reg = 1;
    }

    fm_arena_ready = 1;
    pclog("Fastmem: %u x 4 GB multi-ASID placeholder arenas active (base0=0x%016" PRIx64 ", max_pages/arena=%u)\n",
          fm_num_arenas, (uint64_t) mem_fastmem_read_base, FASTMEM_MAX_PAGES);
    return 1;
}

uint8_t *
mem_fastmem_alloc_ram(size_t size)
{
    if (!mem_fastmem_enabled)
        return NULL;

    mem_fastmem_flush_all();

    if (!fm_init_arenas()) {
        mem_fastmem_active = 0;
        return NULL;
    }

    const size_t sec_size = (size + 4095ULL) & ~4095ULL;
    HANDLE       hsec     = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                               (DWORD) ((uint64_t) sec_size >> 32),
                                               (DWORD) ((uint64_t) sec_size & 0xffffffffULL),
                                               NULL);
    if (hsec == NULL) {
        pclog("Fastmem: CreateFileMappingW(%" PRIu64 ") failed (err=%lu); falling back to plat_mmap.\n",
              (uint64_t) sec_size, (unsigned long) GetLastError());
        mem_fastmem_active = 0;
        return NULL;
    }

    uint8_t *view = (uint8_t *) MapViewOfFile(hsec, FILE_MAP_ALL_ACCESS, 0, 0, sec_size);
    if (view == NULL) {
        pclog("Fastmem: MapViewOfFile(%" PRIu64 ") failed (err=%lu); falling back to plat_mmap.\n",
              (uint64_t) sec_size, (unsigned long) GetLastError());
        CloseHandle(hsec);
        mem_fastmem_active = 0;
        return NULL;
    }

    const uint32_t new_pfn_cnt = (uint32_t) (sec_size >> 12);
    free(fm_pfn_writable_cnt);
    fm_pfn_writable_cnt = (_Atomic uint16_t *) calloc(new_pfn_cnt, sizeof(_Atomic uint16_t));
    if (fm_pfn_writable_cnt == NULL) {
        UnmapViewOfFile(view);
        CloseHandle(hsec);
        fm_pfn_cnt         = 0u;
        mem_fastmem_active = 0;
        return NULL;
    }
    fm_pfn_cnt              = new_pfn_cnt;
    fm_section              = hsec;
    fm_ram_view             = view;
    fm_section_size         = sec_size;
    fm_ram_is_section       = 1;
    mem_fastmem_active      = 1;
    mem_fastmem_active_cpl3 = 0xffffffffu;
    return view;
}

void
mem_fastmem_free_ram(uint8_t *ptr, size_t size)
{
    (void) size;

    mem_fastmem_flush_all();
    mem_fastmem_active = 0;

    if (fm_ram_view != NULL) {
        if (ptr == fm_ram_view)
            UnmapViewOfFile(fm_ram_view);
        fm_ram_view = NULL;
    }
    if (fm_section != NULL) {
        CloseHandle(fm_section);
        fm_section = NULL;
    }
    free(fm_pfn_writable_cnt);
    fm_pfn_writable_cnt = NULL;
    fm_pfn_cnt          = 0u;
    fm_section_size     = 0;
    fm_ram_is_section   = 0;
}

int
mem_fastmem_ram_is_section(void)
{
    return fm_ram_is_section;
}

void
mem_fastmem_on_slow_install(uint32_t vpage, uintptr_t readlookup2_ptr)
{
    const uint32_t pending = fm_pending_idx;

    mem_fastmem_pending_vpage = 0xffffffffu;
    fm_pending_idx            = FASTMEM_SITE_NONE;

    if (!mem_fastmem_active || (vpage < LOOKUP_HI_FIRST) || (vpage >= FASTMEM_NUM_VPAGES))
        return;

    fastmem_arena_t *ar       = &fm_arenas[fm_cur_arena];
    const uint32_t   cur_cpl3 = (CPL == 3) ? 1u : 0u;
    const uint8_t    cur_wp   = ((is486 || isibm486) && (cr0 & WP_FLAG)) ? 1u : 0u;
    if (UNLIKELY(!ar->valid || (ar->cpl3 != (uint8_t) cur_cpl3)
                 || (!ar->cpl3 && (ar->wp_on != cur_wp))
                 || (ar->paging && (ar->cr3_phys != (cr3 & ~0xfffu)))))
        return;

    uint64_t ram_off    = 0;
    uint32_t pde_masked = 0;
    uint32_t pt_pfn     = 0xffffffffu;
    int      can_write  = 0;
    int      is_agp     = 0;
    uint32_t pte_pfn    = 0u;

    if (!fm_vpage_is_churning(ar, vpage)
        && fm_decode_ram_offset(vpage, readlookup2_ptr, &ram_off)
        && (fm_verify_live_pt_with_reval(ar, vpage, ram_off, 0, &pde_masked, &pt_pfn,
                                         &can_write, &is_agp, &pte_pfn, NULL) == FM_VERIFY_OK)) {
        fm_lock_acquire();
        const int ok = fm_map_page_locked(ar, vpage, ram_off, pde_masked, pt_pfn, ar->paging, can_write, is_agp, pte_pfn);
        fm_lock_release();
        if (ok) {
            fm_stat_map_eager++;
            if ((pending != FASTMEM_SITE_NONE) && fm_sites[pending].in_use)
                fm_sites[pending].nonram_faults = 0;
        }
    } else if ((pending != FASTMEM_SITE_NONE) && fm_sites[pending].in_use) {
        if (fm_sites[pending].nonram_faults < 0xffffu) {
            fm_sites[pending].nonram_faults++;
            fm_stat_nr_eager_r++;
        }
    }
}

void
mem_fastmem_on_write_install(uint32_t vpage, uintptr_t writelookup2_ptr)
{
    const uint32_t pending = fm_pending_write_idx;

    mem_fastmem_pending_write_vpage = 0xffffffffu;
    fm_pending_write_idx            = FASTMEM_SITE_NONE;

    if (!mem_fastmem_active || (vpage < LOOKUP_HI_FIRST) || (vpage >= FASTMEM_NUM_VPAGES))
        return;

    fastmem_arena_t *ar       = &fm_arenas[fm_cur_arena];
    const uint32_t   cur_cpl3 = (CPL == 3) ? 1u : 0u;
    const uint8_t    cur_wp   = ((is486 || isibm486) && (cr0 & WP_FLAG)) ? 1u : 0u;
    if (UNLIKELY(!ar->valid || (ar->cpl3 != (uint8_t) cur_cpl3)
                 || (!ar->cpl3 && (ar->wp_on != cur_wp))
                 || (ar->paging && (ar->cr3_phys != (cr3 & ~0xfffu)))))
        return;

    uint64_t ram_off    = 0;
    uint32_t pde_masked = 0;
    uint32_t pt_pfn     = 0xffffffffu;
    int      can_write  = 0;
    int      is_agp     = 0;
    uint32_t pte_pfn    = 0u;

    if (!fm_vpage_is_churning(ar, vpage)
        && fm_decode_ram_offset(vpage, writelookup2_ptr, &ram_off)
        && (fm_verify_live_pt_with_reval(ar, vpage, ram_off, 1, &pde_masked, &pt_pfn,
                                         &can_write, &is_agp, &pte_pfn, NULL) == FM_VERIFY_OK)) {
        fm_lock_acquire();
        const int ok = fm_map_page_locked(ar, vpage, ram_off, pde_masked, pt_pfn, ar->paging, 1, is_agp, pte_pfn);
        fm_lock_release();
        if (ok) {
            fm_stat_map_w_eager++;
            if ((pending != FASTMEM_SITE_NONE) && fm_sites[pending].in_use)
                fm_sites[pending].nonram_faults = 0;
        }
    } else if ((pending != FASTMEM_SITE_NONE) && fm_sites[pending].in_use) {
        if (fm_sites[pending].nonram_faults < 0xffffu) {
            fm_sites[pending].nonram_faults++;
            fm_stat_nr_eager_w++;
        }
    }
}

void
mem_fastmem_protect_pfn_ro(uint32_t pfn)
{
    if (!fm_arena_ready || (fm_pfn_writable_cnt == NULL) || (pfn >= fm_pfn_cnt))
        return;
    if (LIKELY(atomic_load_explicit(&fm_pfn_writable_cnt[pfn], memory_order_acquire) == 0u))
        return;

    fm_lock_acquire();
    for (uint32_t a = 0; (a < fm_num_arenas)
         && (atomic_load_explicit(&fm_pfn_writable_cnt[pfn], memory_order_relaxed) > 0u); a++) {
        fastmem_arena_t *ar = &fm_arenas[a];
        if ((ar->writable_cnt == 0u) || (ar->writable_bm == NULL))
            continue;
        for (uint32_t w = 0; (w < 16u) && (ar->writable_cnt > 0u); w++) {
            uint64_t pbits = ar->pidx_bm[w];
            while (pbits) {
                const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
                const uint32_t pidx = (w << 6) | pb;
                pbits &= pbits - 1ULL;
                if (ar->pidx_writable_cnt[pidx] == 0u)
                    continue;
                const uint32_t base_w = pidx << 4;
                for (uint32_t j = 0; j < 16u; j++) {
                    uint64_t bits = ar->writable_bm[base_w + j];
                    while (bits) {
                        const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
                        const uint32_t vpage = ((base_w + j) << 6) | b;
                        bits &= bits - 1ULL;
                        if (ar->mapped_pfn[vpage] == pfn) {
                            fm_protect_page_ro_locked(ar, vpage);
                            fm_stat_w_prot_smc++;
                        }
                    }
                }
            }
        }
    }
    fm_lock_release();
}

void
mem_fastmem_on_wp_change(void)
{
    if (!mem_fastmem_active)
        return;
    /* MOV CR0 calls flushmmucache_write() before updating cr0 = new_cr0 and
       ends the JIT block. Invalidating Ring-0 fast/last indices and active_cpl3
       forces codegen_prepare_chain_state() to re-select/validate the Ring-0
       arena under the new CR0.WP before the next JIT block executes. */
    fm_cpl_fast_idx[0]              = -1;
    fm_cpl_last_idx[0]              = -1;
    mem_fastmem_active_cpl3         = 0xffffffffu;
    mem_fastmem_pending_vpage       = 0xffffffffu;
    mem_fastmem_pending_write_vpage = 0xffffffffu;
    fm_pending_idx                  = FASTMEM_SITE_NONE;
    fm_pending_write_idx            = FASTMEM_SITE_NONE;
}

void
mem_fastmem_unmap_vpage_all(uint32_t vpage)
{
    if (!fm_arena_ready || (vpage < LOOKUP_HI_FIRST) || (vpage >= FASTMEM_NUM_VPAGES))
        return;

    const uint32_t word = vpage >> 6;
    const uint64_t bit  = 1ULL << (vpage & 63u);

    fm_lock_acquire();
    for (uint32_t a = 0; a < fm_num_arenas; a++) {
        fastmem_arena_t *ar = &fm_arenas[a];
        if ((ar->mapped_bm != NULL) && (ar->mapped_bm[word] & bit)) {
            fm_unmap_page_locked(ar, vpage, 1);
            fm_stat_unmap_invlpg++;
        }
    }
    fm_lock_release();
}

void
mem_fastmem_unmap_agp_pfn(uint32_t ap_pfn)
{
    if (!fm_arena_ready)
        return;
    if (LIKELY(atomic_load_explicit(&fm_total_agp_mapped, memory_order_acquire) == 0u))
        return;
    const uint32_t bucket = ap_pfn & FM_AGP_HASH_MASK;
    if (LIKELY(atomic_load_explicit(&fm_agp_pfn_cnt[bucket], memory_order_acquire) == 0u))
        return;

    fm_lock_acquire();
    uint32_t unmapped = 0u;
    for (uint32_t a = 0; (a < fm_num_arenas)
         && (atomic_load_explicit(&fm_agp_pfn_cnt[bucket], memory_order_relaxed) > 0u); a++) {
        fastmem_arena_t *ar = &fm_arenas[a];
        if ((ar->agp_cnt == 0u) || (ar->agp_bm == NULL))
            continue;
        for (uint32_t w = 0; (w < 16u) && (ar->agp_cnt > 0u); w++) {
            uint64_t pbits = ar->pidx_bm[w];
            while (pbits && (ar->agp_cnt > 0u)) {
                const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
                const uint32_t pidx = (w << 6) | pb;
                pbits &= pbits - 1ULL;
                if (ar->pidx_agp_cnt[pidx] == 0u)
                    continue;
                const uint32_t base_w = pidx << 4;
                for (uint32_t j = 0; j < 16u; j++) {
                    uint64_t bits = ar->agp_bm[base_w + j];
                    while (bits) {
                        const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
                        const uint32_t vpage = ((base_w + j) << 6) | b;
                        bits &= bits - 1ULL;
                        if (ar->mapped_pte_pfn[vpage] == ap_pfn) {
                            fm_unmap_page_locked(ar, vpage, 0);
                            unmapped++;
                        }
                    }
                }
                if (atomic_load_explicit(&fm_agp_pfn_cnt[bucket], memory_order_relaxed) == 0u)
                    break;
            }
        }
    }
    if (unmapped > 0u) {
        fm_stat_agp_unmap_single += unmapped;
        if (fm_agp_pfn_churn[bucket] < 255u)
            fm_agp_pfn_churn[bucket]++;
    }
    fm_lock_release();
}

void
mem_fastmem_unmap_all_agp(void)
{
    if (!fm_arena_ready)
        return;
    if (LIKELY(atomic_load_explicit(&fm_total_agp_mapped, memory_order_acquire) == 0u))
        return;

    fm_lock_acquire();
    uint32_t flushed = 0u;
    for (uint32_t a = 0; (a < fm_num_arenas)
         && (atomic_load_explicit(&fm_total_agp_mapped, memory_order_relaxed) > 0u); a++) {
        fastmem_arena_t *ar = &fm_arenas[a];
        if ((ar->agp_cnt == 0u) || (ar->agp_bm == NULL))
            continue;
        for (uint32_t w = 0; (w < 16u) && (ar->agp_cnt > 0u); w++) {
            uint64_t pbits = ar->pidx_bm[w];
            while (pbits && (ar->agp_cnt > 0u)) {
                const uint32_t pb   = (uint32_t) __builtin_ctzll(pbits);
                const uint32_t pidx = (w << 6) | pb;
                pbits &= pbits - 1ULL;
                if (ar->pidx_agp_cnt[pidx] == 0u)
                    continue;
                const uint32_t base_w = pidx << 4;
                for (uint32_t j = 0; j < 16u; j++) {
                    uint64_t bits = ar->agp_bm[base_w + j];
                    while (bits) {
                        const uint32_t b     = (uint32_t) __builtin_ctzll(bits);
                        const uint32_t vpage = ((base_w + j) << 6) | b;
                        bits &= bits - 1ULL;
                        fm_unmap_page_locked(ar, vpage, 0);
                        flushed++;
                    }
                }
            }
        }
    }
    memset(fm_agp_pfn_churn, 0, sizeof(fm_agp_pfn_churn));
    if (flushed > 0u)
        fm_stat_agp_flushes++;
    fm_lock_release();
}

void
mem_fastmem_on_cr3(int pde_changed)
{
    if (!mem_fastmem_active)
        return;
    const uint32_t cur_cpl3 = (CPL == 3) ? 1u : 0u;
    fm_cpl_fast_idx[0]      = -1;
    fm_cpl_fast_idx[1]      = -1;
    if (pde_changed) {
        fm_cpl_last_idx[0] = -1;
        fm_cpl_last_idx[1] = -1;
    }
    fm_select_and_validate_context(cur_cpl3, !pde_changed);
}

void
mem_fastmem_sync_cpl(uint32_t cpl3)
{
    if (!mem_fastmem_active)
        return;
    const uint32_t c      = cpl3 ? 1u : 0u;
    const int      fast_a = fm_cpl_fast_idx[c];

    if (LIKELY((fast_a >= 0) && fm_arenas[fast_a].valid)) {
        fm_cur_arena                    = (uint32_t) fast_a;
        mem_fastmem_read_base           = fm_arenas[fast_a].read_base;
        mem_fastmem_active_cpl3         = c;
        mem_fastmem_pending_vpage       = 0xffffffffu;
        mem_fastmem_pending_write_vpage = 0xffffffffu;
        fm_pending_idx                  = FASTMEM_SITE_NONE;
        fm_pending_write_idx            = FASTMEM_SITE_NONE;
        fm_stat_cpl_fast++;
        return;
    }
    fm_select_and_validate_context(c, fm_cpl_last_idx[c] >= 0);
}

void
mem_fastmem_flush_all(void)
{
    if (!fm_arena_ready)
        return;

    mem_fastmem_pending_vpage       = 0xffffffffu;
    mem_fastmem_pending_write_vpage = 0xffffffffu;
    fm_pending_idx                  = FASTMEM_SITE_NONE;
    fm_pending_write_idx            = FASTMEM_SITE_NONE;

    fm_lock_acquire();
    uint32_t flushed = 0u;
    for (uint32_t a = 0; a < fm_num_arenas; a++)
        flushed += fm_flush_arena_locked(&fm_arenas[a]);
    memset(fm_agp_pfn_churn, 0, sizeof(fm_agp_pfn_churn));
    if (flushed > 0u) {
        fm_stat_flushes++;
        fm_stat_unmap_flush += flushed;
    }
    fm_cur_arena            = 0u;
    fm_cpl_fast_idx[0]      = -1;
    fm_cpl_fast_idx[1]      = -1;
    fm_cpl_last_idx[0]      = -1;
    fm_cpl_last_idx[1]      = -1;
    mem_fastmem_read_base   = fm_arenas[0].read_base;
    mem_fastmem_active_cpl3 = 0xffffffffu;
    fm_lock_release();
}

void
mem_fastmem_pt_note_write(uint32_t pfn)
{
    fm_pt_write_seq[pfn & FM_PT_SEQ_MASK]++;
}

void
mem_fastmem_pt_note_all_dirty(void)
{
    if (++fm_pt_global_gen == 0u)
        fm_pt_global_gen = 1u;
}

int
mem_fastmem_register_site(uintptr_t insn_rip, uintptr_t slow_stub_rip, int is_write)
{
    if (!fm_arena_ready || !fm_jit_bounds_ready())
        return 0;
    if ((insn_rip < fm_jit_base) || (insn_rip >= fm_jit_end))
        return 0;

    const uint32_t chunk_idx = (uint32_t) ((insn_rip - fm_jit_base) / MEM_BLOCK_SIZE);
    if (chunk_idx >= MEM_BLOCK_NR)
        return 0;

    if (fm_site_free_head == FASTMEM_SITE_NONE) {
        fm_stat_site_overflow++;
        mem_fastmem_sites_full = 1;
        return 0;
    }

    const uint32_t  idx  = fm_site_free_head;
    fastmem_site_t *site = &fm_sites[idx];
    fm_site_free_head    = site->next_in_chunk;

    site->insn_rip           = insn_rip;
    site->slow_stub_rip      = slow_stub_rip;
    site->chunk_idx          = chunk_idx;
    site->nonram_faults      = 0;
    site->backpatched        = 0;
    site->in_use             = 1;
    site->is_write           = is_write ? 1u : 0u;
    site->next_in_chunk      = fm_chunk_head[chunk_idx];
    fm_chunk_head[chunk_idx] = idx;

    fm_hash_insert(idx, insn_rip);
    fm_site_live++;
    if (fm_site_live > fm_site_peak)
        fm_site_peak = fm_site_live;
    if (UNLIKELY(fm_site_live >= (FASTMEM_SITE_MAX - 512u)))
        mem_fastmem_sites_full = 1;
    return 1;
}

void
mem_fastmem_clear_chunk(uint32_t chunk_idx)
{
    if (!fm_arena_ready || (chunk_idx >= MEM_BLOCK_NR))
        return;

    uint32_t idx = fm_chunk_head[chunk_idx];
    if (idx == FASTMEM_SITE_NONE)
        return;

    fm_chunk_head[chunk_idx] = FASTMEM_SITE_NONE;
    while (idx != FASTMEM_SITE_NONE) {
        fastmem_site_t *site = &fm_sites[idx];
        const uint32_t  next = site->next_in_chunk;

        if (idx == fm_pending_idx) {
            fm_pending_idx            = FASTMEM_SITE_NONE;
            mem_fastmem_pending_vpage = 0xffffffffu;
        }
        if (idx == fm_pending_write_idx) {
            fm_pending_write_idx            = FASTMEM_SITE_NONE;
            mem_fastmem_pending_write_vpage = 0xffffffffu;
        }
        fm_hash_delete(site->insn_rip);
        site->in_use        = 0;
        site->is_write      = 0;
        site->insn_rip      = 0;
        site->slow_stub_rip = 0;
        site->next_in_chunk = fm_site_free_head;
        fm_site_free_head   = idx;
        if (fm_site_live > 0u)
            fm_site_live--;
        idx = next;
    }
    if (UNLIKELY(mem_fastmem_sites_full && (fm_site_live < (FASTMEM_SITE_MAX - 1024u))))
        mem_fastmem_sites_full = 0;
}

void
mem_fastmem_clear_all(void)
{
    if (!fm_arena_ready)
        return;

    fm_pending_idx                  = FASTMEM_SITE_NONE;
    fm_pending_write_idx            = FASTMEM_SITE_NONE;
    mem_fastmem_pending_vpage       = 0xffffffffu;
    mem_fastmem_pending_write_vpage = 0xffffffffu;
    mem_fastmem_sites_full          = 0;

    if (fm_site_live == 0u)
        return;

    memset(fm_hash, 0, (size_t) FASTMEM_HASH_SIZE * sizeof(uint32_t));
    for (uint32_t c = 0; c < MEM_BLOCK_NR; c++)
        fm_chunk_head[c] = FASTMEM_SITE_NONE;
    for (uint32_t i = 0; i < (FASTMEM_SITE_MAX - 1u); i++) {
        fm_sites[i].in_use        = 0;
        fm_sites[i].is_write      = 0;
        fm_sites[i].insn_rip      = 0;
        fm_sites[i].slow_stub_rip = 0;
        fm_sites[i].next_in_chunk = i + 1u;
    }
    fm_sites[FASTMEM_SITE_MAX - 1u].in_use        = 0;
    fm_sites[FASTMEM_SITE_MAX - 1u].is_write      = 0;
    fm_sites[FASTMEM_SITE_MAX - 1u].insn_rip      = 0;
    fm_sites[FASTMEM_SITE_MAX - 1u].slow_stub_rip = 0;
    fm_sites[FASTMEM_SITE_MAX - 1u].next_in_chunk = FASTMEM_SITE_NONE;
    fm_site_free_head                             = 0u;
    fm_site_live                                  = 0u;
}

void
mem_fastmem_log_stats(void)
{
    if (!fm_arena_ready || !fm_log_enabled || fm_stats_logged)
        return;
    fm_stats_logged = 1;

    pclog("FASTMEM STATS: arenas=%u ctx(sw=%" PRIu64 " cr3_fast=%" PRIu64 " cpl_fast=%" PRIu64
          " hit=%" PRIu64 " miss=%" PRIu64 " pt_skip=%" PRIu64 " pt_scan=%" PRIu64
          ") sites(live=%u peak=%u ovf=%" PRIu64 ") bp=%" PRIu64
          " veh(tot=%" PRIu64 " dir=%" PRIu64 " miss=%" PRIu64 " grd=%" PRIu64
          " nonram=%" PRIu64 " churn=%" PRIu64 " alr=%" PRIu64 " inv=%" PRIu64
          " cplm=%" PRIu64 " cr3m=%" PRIu64 ") eager=%" PRIu64
          " wr(dir=%" PRIu64 " upg=%" PRIu64 "[vp=%" PRIu64 ",rm=%" PRIu64
          "] miss=%" PRIu64 " nr=%" PRIu64 " eager=%" PRIu64 " ro=%" PRIu64 "/%" PRIu64
          " cur=%u)"
          " pages(cur=%u peak=%u splits=%" PRIu64 " unmaps=%" PRIu64
          "[reval=%" PRIu64 " invlpg=%" PRIu64 " ev_ar=%" PRIu64 " fl=%" PRIu64 "(%" PRIu64
          ") ev_pg=%" PRIu64 "] fail=%" PRIu64 "/%" PRIu64 ")\n",
          fm_num_arenas, fm_stat_ctx_switches, fm_stat_cr3_fast, fm_stat_cpl_fast,
          fm_stat_ctx_hits, fm_stat_ctx_misses, fm_stat_pt_skips, fm_stat_pt_scans,
          fm_site_live, fm_site_peak, fm_stat_site_overflow, fm_stat_backpatched,
          fm_stat_veh_total, fm_stat_veh_map_direct, fm_stat_veh_slow_miss,
          fm_stat_veh_slow_guard, fm_stat_veh_slow_nonram, fm_stat_veh_slow_churn,
          fm_stat_veh_slow_already, fm_stat_veh_inv, fm_stat_veh_cpl_mis, fm_stat_veh_cr3_mis,
          fm_stat_map_eager,
          fm_stat_veh_w_direct, fm_stat_veh_w_upgrade, fm_stat_w_upg_vp, fm_stat_w_upg_remap,
          fm_stat_veh_w_miss, fm_stat_veh_w_nonram, fm_stat_map_w_eager,
          fm_stat_w_prot_smc, fm_stat_w_prot_reval, fm_total_writable,
          fm_total_mapped, fm_stat_map_peak, fm_stat_splits, fm_stat_unmaps,
          fm_stat_unmap_reval, fm_stat_unmap_invlpg, fm_stat_unmap_evict_ar,
          fm_stat_unmap_flush, fm_stat_flushes, fm_stat_evictions,
          fm_stat_split_fail, fm_stat_map_fail);

    pclog("FASTMEM BP_REASONS: r1(nr)=%" PRIu64 " r2(miss)=%" PRIu64 " r3(grd)=%" PRIu64 " r4(ch)=%" PRIu64
          " w11(nr)=%" PRIu64 " w12(miss)=%" PRIu64 " w13(grd)=%" PRIu64 " w14(ch)=%" PRIu64 " w15(trk)=%" PRIu64
          " pend(r=%" PRIu64 ",w=%" PRIu64 ") eager_fail(r=%" PRIu64 ",w=%" PRIu64 ")"
          " agp(maps=%" PRIu64 ",fl=%" PRIu64 ",s_unm=%" PRIu64 ",ch_sk=%" PRIu64 ",cur=%u) ad_ev=%" PRIu64 " pde_rv=%" PRIu64 "\n",
          fm_stat_bp_reason[1], fm_stat_bp_reason[2], fm_stat_bp_reason[3], fm_stat_bp_reason[4],
          fm_stat_bp_reason[11], fm_stat_bp_reason[12], fm_stat_bp_reason[13], fm_stat_bp_reason[14], fm_stat_bp_reason[15],
          fm_stat_nr_pending_r, fm_stat_nr_pending_w, fm_stat_nr_eager_r, fm_stat_nr_eager_w,
          fm_stat_agp_maps, fm_stat_agp_flushes, fm_stat_agp_unmap_single, fm_stat_agp_churn_skips,
          (unsigned) atomic_load_explicit(&fm_total_agp_mapped, memory_order_relaxed),
          fm_stat_ad_evicts, fm_stat_pde_revals);
    pclog("FASTMEM NR_SUB_R: dec=%" PRIu64 " pd0=%" PRIu64 " pde_f=%" PRIu64 " sh_pde=%" PRIu64 " pse=%" PRIu64
          " pt0=%" PRIu64 " pte_f=%" PRIu64 " pa_mis=%" PRIu64 " wr_trk=%" PRIu64 " wr_fl=%" PRIu64 "\n",
          fm_stat_nr_sub[0][0], fm_stat_nr_sub[0][1], fm_stat_nr_sub[0][2], fm_stat_nr_sub[0][3], fm_stat_nr_sub[0][4],
          fm_stat_nr_sub[0][5], fm_stat_nr_sub[0][6], fm_stat_nr_sub[0][7], fm_stat_nr_sub[0][8], fm_stat_nr_sub[0][9]);
    pclog("FASTMEM NR_SUB_W: dec=%" PRIu64 " pd0=%" PRIu64 " pde_f=%" PRIu64 " sh_pde=%" PRIu64 " pse=%" PRIu64
          " pt0=%" PRIu64 " pte_f=%" PRIu64 " pa_mis=%" PRIu64 " wr_trk=%" PRIu64 " wr_fl=%" PRIu64 "\n",
          fm_stat_nr_sub[1][0], fm_stat_nr_sub[1][1], fm_stat_nr_sub[1][2], fm_stat_nr_sub[1][3], fm_stat_nr_sub[1][4],
          fm_stat_nr_sub[1][5], fm_stat_nr_sub[1][6], fm_stat_nr_sub[1][7], fm_stat_nr_sub[1][8], fm_stat_nr_sub[1][9]);

    for (uint32_t a = 0; a < fm_num_arenas; a++) {
        const fastmem_arena_t *ar = &fm_arenas[a];
        if (ar->valid || ar->mapped_cnt) {
            pclog("FASTMEM ARENA[%u]: valid=%u paging=%u cpl3=%u wp=%u cr3=0x%08x mapped=%u wr=%u\n",
                  a, (unsigned) ar->valid, (unsigned) ar->paging, (unsigned) ar->cpl3,
                  (unsigned) ar->wp_on, ar->cr3_phys, ar->mapped_cnt, ar->writable_cnt);
        }
    }
}

void
mem_fastmem_format_stats(char *buf, size_t len)
{
    if (!buf || (len == 0u))
        return;
    if (!fm_arena_ready || !mem_fastmem_active) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, len,
             "sites=%u/%u(peak=%u,ovf=%" PRIu64 ") bp=%" PRIu64
             " veh=%" PRIu64 "(r=%" PRIu64 "/%" PRIu64 ",w=%" PRIu64 "+%" PRIu64 "/%" PRIu64
             ",nr=%" PRIu64 "+%" PRIu64 ",ch=%" PRIu64 ",cplm=%" PRIu64 ")"
             " pages=%u/%u(wr=%u,ro=%" PRIu64 "+%" PRIu64 ",unm=%" PRIu64
             ",ev=%" PRIu64 ",fail=%" PRIu64 "/%" PRIu64 ")",
             fm_site_live, FASTMEM_SITE_MAX, fm_site_peak, fm_stat_site_overflow,
             fm_stat_backpatched,
             fm_stat_veh_total, fm_stat_veh_map_direct, fm_stat_veh_slow_miss,
             fm_stat_veh_w_direct, fm_stat_veh_w_upgrade, fm_stat_veh_w_miss,
             fm_stat_veh_slow_nonram, fm_stat_veh_w_nonram, fm_stat_veh_slow_churn, fm_stat_veh_cpl_mis,
             fm_total_mapped, FASTMEM_MAX_PAGES, fm_total_writable,
             fm_stat_w_prot_smc, fm_stat_w_prot_reval, fm_stat_unmaps,
             fm_stat_evictions, fm_stat_split_fail, fm_stat_map_fail);
}

#endif /* USE_FASTMEM */
