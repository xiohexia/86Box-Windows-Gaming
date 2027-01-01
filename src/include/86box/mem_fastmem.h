/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Fastmem 4 GB multi-ASID / dual-CPL virtual-memory shadow arenas
 *          for x86-64 dynarec.
 */
#ifndef EMU_MEM_FASTMEM_H
#define EMU_MEM_FASTMEM_H

#include <stddef.h>
#include <stdint.h>

#if defined(USE_DYNAREC) && (defined(__amd64__) || defined(_M_X64)) && defined(_WIN32) && !defined(USE_GDBSTUB)
#    define USE_FASTMEM 1
#endif

extern int       mem_fastmem_enabled;
extern uintptr_t mem_fastmem_read_base;

#ifdef USE_FASTMEM

extern int       mem_fastmem_active;
extern int       mem_fastmem_sites_full;
extern uint32_t  mem_fastmem_active_cpl3;
extern uint32_t  mem_fastmem_pending_vpage;
extern uint32_t  mem_fastmem_pending_write_vpage;

extern uint8_t *mem_fastmem_alloc_ram(size_t size);
extern void     mem_fastmem_free_ram(uint8_t *ptr, size_t size);
extern int      mem_fastmem_ram_is_section(void);

extern void mem_fastmem_on_slow_install(uint32_t vpage, uintptr_t readlookup2_ptr);
extern void mem_fastmem_on_write_install(uint32_t vpage, uintptr_t writelookup2_ptr);
extern void mem_fastmem_protect_pfn_ro(uint32_t pfn);
extern void mem_fastmem_on_wp_change(void);
extern void mem_fastmem_unmap_vpage_all(uint32_t vpage);
extern void mem_fastmem_unmap_agp_pfn(uint32_t ap_pfn);
extern void mem_fastmem_unmap_all_agp(void);
extern void mem_fastmem_on_cr3(int pde_changed);
extern void mem_fastmem_sync_cpl(uint32_t cpl3);
extern void mem_fastmem_flush_all(void);

extern void mem_fastmem_pt_note_write(uint32_t pfn);
extern void mem_fastmem_pt_note_all_dirty(void);

/* Implemented in src/mem/mem.c */
extern const uint32_t *mem_fastmem_pt_ptr(uint32_t phys_addr);
extern int             mem_fastmem_pt_watch_check_arm(uint32_t pt_pfn);
extern int             mem_fastmem_pfn_is_writable_ram(uint32_t pfn);
extern int             mem_fastmem_agp_check(uint32_t ap_pa, uint64_t ram_off);
extern int             mem_fastmem_evict_stale_tlb(uint32_t vpage, int is_write);

extern int  mem_fastmem_register_site(uintptr_t insn_rip, uintptr_t slow_stub_rip, int is_write);
extern void mem_fastmem_clear_chunk(uint32_t chunk_idx);
extern void mem_fastmem_clear_all(void);
extern void mem_fastmem_log_stats(void);
extern void mem_fastmem_format_stats(char *buf, size_t len);

#else /* !USE_FASTMEM */

#    define mem_fastmem_active              0
#    define mem_fastmem_sites_full          0
#    define mem_fastmem_active_cpl3         0xffffffffu
#    define mem_fastmem_pending_vpage       0xffffffffu
#    define mem_fastmem_pending_write_vpage 0xffffffffu

static inline uint8_t *
mem_fastmem_alloc_ram(size_t size)
{
    (void) size;
    return NULL;
}

static inline void
mem_fastmem_free_ram(uint8_t *ptr, size_t size)
{
    (void) ptr;
    (void) size;
}

static inline int
mem_fastmem_ram_is_section(void)
{
    return 0;
}

static inline void
mem_fastmem_on_slow_install(uint32_t vpage, uintptr_t readlookup2_ptr)
{
    (void) vpage;
    (void) readlookup2_ptr;
}

static inline void
mem_fastmem_on_write_install(uint32_t vpage, uintptr_t writelookup2_ptr)
{
    (void) vpage;
    (void) writelookup2_ptr;
}

static inline void
mem_fastmem_protect_pfn_ro(uint32_t pfn)
{
    (void) pfn;
}

static inline void
mem_fastmem_on_wp_change(void)
{
}

static inline void
mem_fastmem_unmap_vpage_all(uint32_t vpage)
{
    (void) vpage;
}

static inline void
mem_fastmem_unmap_agp_pfn(uint32_t ap_pfn)
{
    (void) ap_pfn;
}

static inline void
mem_fastmem_unmap_all_agp(void)
{
}

static inline void
mem_fastmem_on_cr3(int pde_changed)
{
    (void) pde_changed;
}

static inline void
mem_fastmem_sync_cpl(uint32_t cpl3)
{
    (void) cpl3;
}

static inline void
mem_fastmem_flush_all(void)
{
}

static inline void
mem_fastmem_pt_note_write(uint32_t pfn)
{
    (void) pfn;
}

static inline void
mem_fastmem_pt_note_all_dirty(void)
{
}

static inline int
mem_fastmem_register_site(uintptr_t insn_rip, uintptr_t slow_stub_rip, int is_write)
{
    (void) insn_rip;
    (void) slow_stub_rip;
    (void) is_write;
    return 0;
}

static inline void
mem_fastmem_clear_chunk(uint32_t chunk_idx)
{
    (void) chunk_idx;
}

static inline void
mem_fastmem_clear_all(void)
{
}

static inline void
mem_fastmem_log_stats(void)
{
}

static inline void
mem_fastmem_format_stats(char *buf, size_t len)
{
    if (buf && len)
        buf[0] = '\0';
}

#endif /* USE_FASTMEM */

#endif /* EMU_MEM_FASTMEM_H */
