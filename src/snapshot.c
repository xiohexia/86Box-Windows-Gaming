/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Scoped VM state snapshotting (zstd-compressed chunked .86snap).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/device.h>
#include <86box/machine.h>
#include <86box/mem.h>
#include <86box/plat.h>
#include <86box/snapshot.h>
#include <86box/timer.h>
#include <86box/video.h>
#ifdef USE_DYNAREC
#    include "codegen.h"
#endif
#include <86box/runctl.h>

#define SNAP_MAGIC        "86SNAP01"
#define SNAP_FORMAT_VER   1u
#define SNAP_MAX_SECTIONS 128
#define SNAP_MAX_QUIESCE  16
#define SNAP_TAG_LEN      16
#define SNAP_FLAG_ZSTD    1u

typedef struct snapshot_section_t {
    char             tag[SNAP_TAG_LEN];
    uint32_t         version;
    snapshot_save_fn save_fn;
    snapshot_load_fn load_fn;
    void            *priv;
} snapshot_section_t;

typedef struct snapshot_quiesce_t {
    void (*pre_save)(void *priv);
    void (*post_load)(void *priv);
    void *priv;
} snapshot_quiesce_t;

struct snapshot_stream_t {
    uint8_t *buf;
    size_t   pos;
    size_t   len;
    size_t   cap;
    int      writing;
    int      error;
};

typedef struct snapshot_file_hdr_t {
    char     magic[8];
    uint32_t format_ver;
    uint32_t num_sections;
    uint32_t mem_size_kb;
    uint32_t reserved;
    char     machine_name[64];
} snapshot_file_hdr_t;

typedef struct snapshot_chunk_hdr_t {
    char     tag[SNAP_TAG_LEN];
    uint32_t version;
    uint32_t flags;
    uint64_t raw_size;
    uint64_t comp_size;
} snapshot_chunk_hdr_t;

static snapshot_section_t snap_sections[SNAP_MAX_SECTIONS];
static int                snap_num_sections = 0;

static snapshot_quiesce_t snap_quiesce[SNAP_MAX_QUIESCE];
static int                snap_num_quiesce = 0;

static char     snap_pending_save[1024];
static char     snap_pending_load[1024];
static char     snap_startup_load[1024];
static char     snap_auto_save_path[1024];
static uint64_t snap_auto_save_ms   = 0;
static int      snap_auto_save_done = 0;
static uint64_t snap_run_limit_ms   = 0;
static uint64_t snap_elapsed_ms     = 0;
static uint64_t snap_run_start_ns   = 0;
static int      snap_quit_requested = 0;

void
snapshot_reset_registry(void)
{
    snap_num_sections = 0;
    snap_num_quiesce  = 0;
}

void
snapshot_register(const char *tag, uint32_t version,
                  snapshot_save_fn save_fn, snapshot_load_fn load_fn,
                  void *priv)
{
    if (!tag || !tag[0])
        return;

    /* Overwrite existing entry with same tag if re-registered. */
    for (int i = 0; i < snap_num_sections; i++) {
        if (!strncmp(snap_sections[i].tag, tag, SNAP_TAG_LEN)) {
            snap_sections[i].version = version;
            snap_sections[i].save_fn = save_fn;
            snap_sections[i].load_fn = load_fn;
            snap_sections[i].priv    = priv;
            return;
        }
    }

    if (snap_num_sections >= SNAP_MAX_SECTIONS) {
        pclog("snapshot: registry full, cannot register '%s'\n", tag);
        return;
    }

    snapshot_section_t *sec = &snap_sections[snap_num_sections++];
    memset(sec, 0, sizeof(*sec));
    strncpy(sec->tag, tag, SNAP_TAG_LEN - 1);
    sec->version = version;
    sec->save_fn = save_fn;
    sec->load_fn = load_fn;
    sec->priv    = priv;
}

void
snapshot_register_quiesce(void (*pre_save)(void *priv),
                          void (*post_load)(void *priv),
                          void *priv)
{
    if (snap_num_quiesce >= SNAP_MAX_QUIESCE)
        return;
    snap_quiesce[snap_num_quiesce].pre_save  = pre_save;
    snap_quiesce[snap_num_quiesce].post_load = post_load;
    snap_quiesce[snap_num_quiesce].priv      = priv;
    snap_num_quiesce++;
}

static int
snap_stream_ensure(snapshot_stream_t *s, size_t need)
{
    if (s->error)
        return -1;
    if (need <= s->cap)
        return 0;

    size_t new_cap = s->cap ? s->cap : 4096;
    while (new_cap < need)
        new_cap *= 2;

    uint8_t *nb = (uint8_t *) realloc(s->buf, new_cap);
    if (!nb) {
        s->error = 1;
        return -1;
    }
    s->buf = nb;
    s->cap = new_cap;
    return 0;
}

int
snap_write(snapshot_stream_t *s, const void *buf, size_t len)
{
    if (!s || !s->writing || s->error)
        return -1;
    if (len == 0)
        return 0;
    if (snap_stream_ensure(s, s->pos + len) < 0)
        return -1;
    memcpy(s->buf + s->pos, buf, len);
    s->pos += len;
    if (s->pos > s->len)
        s->len = s->pos;
    return 0;
}

int
snap_read(snapshot_stream_t *s, void *buf, size_t len)
{
    if (!s || s->writing || s->error)
        return -1;
    if (len == 0)
        return 0;
    if (s->pos + len > s->len) {
        s->error = 1;
        return -1;
    }
    memcpy(buf, s->buf + s->pos, len);
    s->pos += len;
    return 0;
}

int snap_write_u8(snapshot_stream_t *s, uint8_t v)   { return snap_write(s, &v, sizeof(v)); }
int snap_write_u16(snapshot_stream_t *s, uint16_t v) { return snap_write(s, &v, sizeof(v)); }
int snap_write_u32(snapshot_stream_t *s, uint32_t v) { return snap_write(s, &v, sizeof(v)); }
int snap_write_u64(snapshot_stream_t *s, uint64_t v) { return snap_write(s, &v, sizeof(v)); }
int snap_write_i32(snapshot_stream_t *s, int32_t v)  { return snap_write(s, &v, sizeof(v)); }
int snap_write_i64(snapshot_stream_t *s, int64_t v)  { return snap_write(s, &v, sizeof(v)); }
int snap_write_f64(snapshot_stream_t *s, double v)   { return snap_write(s, &v, sizeof(v)); }

int snap_read_u8(snapshot_stream_t *s, uint8_t *v)   { return snap_read(s, v, sizeof(*v)); }
int snap_read_u16(snapshot_stream_t *s, uint16_t *v) { return snap_read(s, v, sizeof(*v)); }
int snap_read_u32(snapshot_stream_t *s, uint32_t *v) { return snap_read(s, v, sizeof(*v)); }
int snap_read_u64(snapshot_stream_t *s, uint64_t *v) { return snap_read(s, v, sizeof(*v)); }
int snap_read_i32(snapshot_stream_t *s, int32_t *v)  { return snap_read(s, v, sizeof(*v)); }
int snap_read_i64(snapshot_stream_t *s, int64_t *v)  { return snap_read(s, v, sizeof(*v)); }
int snap_read_f64(snapshot_stream_t *s, double *v)   { return snap_read(s, v, sizeof(*v)); }

int
snap_write_timer(snapshot_stream_t *s, const pc_timer_t *t)
{
    uint32_t fl = (uint32_t) (t->flags & (TIMER_ENABLED | TIMER_SPLIT));
    if (snap_write_u64(s, t->ts_integer) < 0)
        return -1;
    if (snap_write_u32(s, t->ts_frac) < 0)
        return -1;
    if (snap_write_u32(s, fl) < 0)
        return -1;
    if (snap_write_f64(s, t->period) < 0)
        return -1;
    return 0;
}

int
snap_read_timer(snapshot_stream_t *s, pc_timer_t *t)
{
    uint64_t ts_int = 0;
    uint32_t ts_fr  = 0;
    uint32_t fl     = 0;
    double   per    = 0.0;

    if (snap_read_u64(s, &ts_int) < 0)
        return -1;
    if (snap_read_u32(s, &ts_fr) < 0)
        return -1;
    if (snap_read_u32(s, &fl) < 0)
        return -1;
    if (snap_read_f64(s, &per) < 0)
        return -1;

    timer_disable(t);
    t->ts_integer  = ts_int;
    t->ts_frac     = ts_fr;
    t->period      = per;
    t->in_callback = 0;
    t->flags       = (t->flags & TIMER_V1_ADDED) | (int) (fl & TIMER_SPLIT);
    if (fl & TIMER_ENABLED)
        timer_enable(t);
    return 0;
}

/* Built-in RAM section (mem_size KB of guest RAM). */
static int
ram_snapshot_save(snapshot_stream_t *s, UNUSED(void *priv))
{
    const uint64_t ram_bytes = (uint64_t) mem_size * 1024ULL;
    if (snap_write_u64(s, ram_bytes) < 0)
        return -1;
    if (!ram || ram_bytes == 0)
        return -1;
    return snap_write(s, ram, (size_t) ram_bytes);
}

static int
ram_snapshot_load(snapshot_stream_t *s, UNUSED(void *priv), UNUSED(uint32_t version))
{
    uint64_t       ram_bytes = 0;
    const uint64_t expected  = (uint64_t) mem_size * 1024ULL;

    if (snap_read_u64(s, &ram_bytes) < 0)
        return -1;
    if (ram_bytes != expected || !ram) {
        pclog("snapshot: RAM size mismatch (file=%llu, vm=%llu)\n",
              (unsigned long long) ram_bytes, (unsigned long long) expected);
        return -1;
    }
    return snap_read(s, ram, (size_t) ram_bytes);
}

void
snapshot_register_ram(void)
{
    snapshot_register("RAM", 1, ram_snapshot_save, ram_snapshot_load, NULL);
}

static int
snapshot_save_now(const char *path)
{
    /* Do NOT silently enable hdd_overlay here: saving a snapshot during live
       gameplay must keep disk writes persistent to the real .vhd images so
       subsequent guest saves are never lost on exit. Only loading a snapshot
       (or explicit --snapshot-overlay) enforces the RAM-backed CoW overlay. */

    for (int i = 0; i < snap_num_quiesce; i++) {
        if (snap_quiesce[i].pre_save)
            snap_quiesce[i].pre_save(snap_quiesce[i].priv);
    }

    FILE *fp = plat_fopen(path, "wb");
    if (!fp) {
        pclog("snapshot: failed to open '%s' for writing\n", path);
        return -1;
    }

    snapshot_file_hdr_t fhdr;
    memset(&fhdr, 0, sizeof(fhdr));
    memcpy(fhdr.magic, SNAP_MAGIC, 8);
    fhdr.format_ver   = SNAP_FORMAT_VER;
    fhdr.num_sections = (uint32_t) snap_num_sections;
    fhdr.mem_size_kb  = mem_size;
    const char *mname = machine_get_internal_name_ex(machine);
    if (mname)
        strncpy(fhdr.machine_name, mname, sizeof(fhdr.machine_name) - 1);

    if (fwrite(&fhdr, sizeof(fhdr), 1, fp) != 1) {
        fclose(fp);
        return -1;
    }

    size_t total_raw  = 0;
    size_t total_comp = 0;
    int    ret        = 0;

    for (int i = 0; i < snap_num_sections; i++) {
        snapshot_section_t *sec = &snap_sections[i];
        snapshot_stream_t   st;
        memset(&st, 0, sizeof(st));
        st.writing = 1;

        if (!sec->save_fn || sec->save_fn(&st, sec->priv) < 0 || st.error) {
            pclog("snapshot: save failed in section '%s'\n", sec->tag);
            free(st.buf);
            ret = -1;
            break;
        }

        snapshot_chunk_hdr_t chdr;
        memset(&chdr, 0, sizeof(chdr));
        memcpy(chdr.tag, sec->tag, SNAP_TAG_LEN);
        chdr.version  = sec->version;
        chdr.raw_size = (uint64_t) st.len;

        uint8_t *comp_buf = NULL;
        const void *out_ptr = st.buf;
        size_t      out_len = st.len;

        /* Compress chunks >= 1 KB with fast zstd level 1. */
        if (st.len >= 1024) {
            const size_t bound = ZSTD_compressBound(st.len);
            comp_buf           = (uint8_t *) malloc(bound);
            if (comp_buf) {
                const size_t csz = ZSTD_compress(comp_buf, bound, st.buf, st.len, 1);
                if (!ZSTD_isError(csz) && csz < st.len) {
                    chdr.flags = SNAP_FLAG_ZSTD;
                    out_ptr    = comp_buf;
                    out_len    = csz;
                }
            }
        }
        chdr.comp_size = (uint64_t) out_len;

        if (fwrite(&chdr, sizeof(chdr), 1, fp) != 1 ||
            (out_len > 0 && fwrite(out_ptr, 1, out_len, fp) != out_len)) {
            pclog("snapshot: write error on section '%s'\n", sec->tag);
            free(comp_buf);
            free(st.buf);
            ret = -1;
            break;
        }

        total_raw += st.len;
        total_comp += out_len;
        free(comp_buf);
        free(st.buf);
    }

    fclose(fp);
    if (ret == 0) {
        pclog("snapshot: saved '%s' (%d sections, %.1f MB raw -> %.1f MB compressed)\n",
              path, snap_num_sections,
              (double) total_raw / (1024.0 * 1024.0),
              (double) total_comp / (1024.0 * 1024.0));
    }
    return ret;
}

static int
snapshot_load_now(const char *path)
{
    FILE *fp = plat_fopen(path, "rb");
    if (!fp) {
        pclog("snapshot: failed to open '%s' for reading\n", path);
        return -1;
    }

    snapshot_file_hdr_t fhdr;
    if (fread(&fhdr, sizeof(fhdr), 1, fp) != 1 ||
        memcmp(fhdr.magic, SNAP_MAGIC, 8) != 0 ||
        fhdr.format_ver != SNAP_FORMAT_VER) {
        pclog("snapshot: invalid or unsupported header in '%s'\n", path);
        fclose(fp);
        return -1;
    }

    const char *cur_mname = machine_get_internal_name_ex(machine);
    if (cur_mname && strncmp(fhdr.machine_name, cur_mname, sizeof(fhdr.machine_name)) != 0) {
        pclog("snapshot: machine mismatch (file='%s', vm='%s')\n", fhdr.machine_name, cur_mname);
        fclose(fp);
        return -1;
    }
    if (fhdr.mem_size_kb != mem_size) {
        pclog("snapshot: mem_size mismatch (file=%u KB, vm=%u KB)\n", fhdr.mem_size_kb, mem_size);
        fclose(fp);
        return -1;
    }

    /* Always enforce RAM-backed HDD overlay on snapshot restore. */
    hdd_overlay_set_enabled(1);
    hdd_overlay_clear_all();

    int loaded_count = 0;
    int ret          = 0;

    for (uint32_t i = 0; i < fhdr.num_sections; i++) {
        snapshot_chunk_hdr_t chdr;
        if (fread(&chdr, sizeof(chdr), 1, fp) != 1) {
            pclog("snapshot: truncated chunk header #%u\n", i);
            ret = -1;
            break;
        }
        chdr.tag[SNAP_TAG_LEN - 1] = '\0';

        uint8_t *comp_buf = NULL;
        if (chdr.comp_size > 0) {
            comp_buf = (uint8_t *) malloc((size_t) chdr.comp_size);
            if (!comp_buf || fread(comp_buf, 1, (size_t) chdr.comp_size, fp) != (size_t) chdr.comp_size) {
                pclog("snapshot: failed to read payload for '%s'\n", chdr.tag);
                free(comp_buf);
                ret = -1;
                break;
            }
        }

        snapshot_section_t *sec = NULL;
        for (int j = 0; j < snap_num_sections; j++) {
            if (!strncmp(snap_sections[j].tag, chdr.tag, SNAP_TAG_LEN)) {
                sec = &snap_sections[j];
                break;
            }
        }
        if (!sec || !sec->load_fn) {
            pclog("snapshot: skipping unknown section '%s'\n", chdr.tag);
            free(comp_buf);
            continue;
        }

        uint8_t *raw_buf = comp_buf;
        if (chdr.flags & SNAP_FLAG_ZSTD) {
            raw_buf = (uint8_t *) malloc((size_t) chdr.raw_size);
            if (!raw_buf) {
                free(comp_buf);
                ret = -1;
                break;
            }
            const size_t dsz = ZSTD_decompress(raw_buf, (size_t) chdr.raw_size,
                                               comp_buf, (size_t) chdr.comp_size);
            free(comp_buf);
            if (ZSTD_isError(dsz) || dsz != (size_t) chdr.raw_size) {
                pclog("snapshot: zstd decompress failed for '%s': %s\n",
                      chdr.tag, ZSTD_getErrorName(dsz));
                free(raw_buf);
                ret = -1;
                break;
            }
        }

        snapshot_stream_t st;
        memset(&st, 0, sizeof(st));
        st.buf     = raw_buf;
        st.len     = (size_t) chdr.raw_size;
        st.cap     = (size_t) chdr.raw_size;
        st.writing = 0;

        if (sec->load_fn(&st, sec->priv, chdr.version) < 0 || st.error) {
            pclog("snapshot: load failed in section '%s'\n", sec->tag);
            free(raw_buf);
            ret = -1;
            break;
        }
        if (st.pos != st.len) {
            pclog("snapshot: WARNING section '%s' v%u size mismatch (read=%llu len=%llu)\n",
                  sec->tag, chdr.version, (unsigned long long) st.pos, (unsigned long long) st.len);
        }

        free(raw_buf);
        loaded_count++;
    }

    fclose(fp);
    if (ret < 0)
        return -1;

    /* Post-load global coherence: flush MMU, reset dynarec, refresh display. */
    flushmmucache();
#ifdef USE_DYNAREC
    codegen_reset();
    cpu_state.chain_stop = INT32_MAX;
    cycles_main          = 0;
#endif
    cycles = 0;

    for (int i = 0; i < snap_num_quiesce; i++) {
        if (snap_quiesce[i].post_load)
            snap_quiesce[i].post_load(snap_quiesce[i].priv);
    }

    device_force_redraw();
    snap_elapsed_ms   = 0;
    snap_run_start_ns = plat_get_ns();
    pclog("snapshot: loaded '%s' (%d/%u sections, tsc=%llu, CS:EIP=%04X:%08X)\n",
          path, loaded_count, fhdr.num_sections,
          (unsigned long long) tsc, CS, cpu_state.pc);
    return 0;
}

void
snapshot_request_save(const char *path)
{
    if (!path || !path[0])
        return;
    strncpy(snap_pending_save, path, sizeof(snap_pending_save) - 1);
    snap_pending_save[sizeof(snap_pending_save) - 1] = '\0';
}

void
snapshot_request_load(const char *path)
{
    if (!path || !path[0])
        return;
    strncpy(snap_pending_load, path, sizeof(snap_pending_load) - 1);
    snap_pending_load[sizeof(snap_pending_load) - 1] = '\0';
}

void
snapshot_set_startup_load(const char *path)
{
    if (!path || !path[0])
        return;
    strncpy(snap_startup_load, path, sizeof(snap_startup_load) - 1);
    snap_startup_load[sizeof(snap_startup_load) - 1] = '\0';
    hdd_overlay_set_enabled(1);
}

void
snapshot_set_auto_save_ms(uint64_t ms, const char *path)
{
    if (!path || !path[0])
        return;
    snap_auto_save_ms   = ms;
    snap_auto_save_done = 0;
    strncpy(snap_auto_save_path, path, sizeof(snap_auto_save_path) - 1);
    snap_auto_save_path[sizeof(snap_auto_save_path) - 1] = '\0';
}

void
snapshot_set_run_limit_ms(uint64_t ms)
{
    snap_run_limit_ms   = ms;
    snap_elapsed_ms     = 0;
    snap_quit_requested = 0;
}

void
snapshot_on_hard_reset_done(void)
{
    if (snap_startup_load[0]) {
        strncpy(snap_pending_load, snap_startup_load, sizeof(snap_pending_load) - 1);
        snap_pending_load[sizeof(snap_pending_load) - 1] = '\0';
        snap_startup_load[0]                             = '\0';
    }
}

void
snapshot_process_pending(void)
{
    if (snap_pending_load[0]) {
        char path[sizeof(snap_pending_load)];
        memcpy(path, snap_pending_load, sizeof(path));
        snap_pending_load[0] = '\0';
        startblit();
        if (snapshot_load_now(path) == 0)
            runctl_on_snapshot_load();
        endblit();
    }
    if (snap_pending_save[0]) {
        char path[sizeof(snap_pending_save)];
        memcpy(path, snap_pending_save, sizeof(path));
        snap_pending_save[0] = '\0';
        startblit();
        snapshot_save_now(path);
        endblit();
    }
}

extern void cpu_386_flags_rebuild(void);

static inline uint64_t
snap_fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        h ^= (v >> (i * 8)) & 0xffULL;
        h *= 0x100000001b3ULL;
    }
    return h;
}

static uint64_t
snapshot_compute_parity_hash(void)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    if (is386)
        cpu_386_flags_rebuild();

    h = snap_fnv1a_u64(h, tsc);
    h = snap_fnv1a_u64(h, ((uint64_t) CS << 32) | (uint64_t) cpu_state.pc);
    h = snap_fnv1a_u64(h, ((uint64_t) cpu_state.eflags << 16) | (uint64_t) cpu_state.flags);
    h = snap_fnv1a_u64(h, ((uint64_t) cr0 << 32) | (uint64_t) cr2);
    h = snap_fnv1a_u64(h, ((uint64_t) cr3 << 32) | (uint64_t) cr4);
    h = snap_fnv1a_u64(h, ((uint64_t) (uint32_t) cpu_state.TOP << 32)
                              | ((uint64_t) cpu_state.npxs << 16)
                              | (uint64_t) cpu_state.npxc);
    h = snap_fnv1a_u64(h, (uint64_t) (uint32_t) cpu_halted);

    for (int i = 0; i < 8; i++)
        h = snap_fnv1a_u64(h, (uint64_t) cpu_state.regs[i].l);
    for (int i = 0; i < 8; i++) {
        uint64_t bits = 0;
        memcpy(&bits, &cpu_state.ST[i], sizeof(bits));
        h = snap_fnv1a_u64(h, bits);
        h = snap_fnv1a_u64(h, cpu_state.MM[i].q);
    }
    for (int i = 0; i < 8; i++) {
        h = snap_fnv1a_u64(h, cpu_state.XMM[i].q[0]);
        h = snap_fnv1a_u64(h, cpu_state.XMM[i].q[1]);
    }
    return h;
}

int
snapshot_tick_ms(uint32_t elapsed_ms)
{
    if (snap_run_limit_ms && !snap_run_start_ns)
        snap_run_start_ns = plat_get_ns();

    snap_elapsed_ms += elapsed_ms;

    if (snap_auto_save_ms && !snap_auto_save_done && snap_elapsed_ms >= snap_auto_save_ms) {
        snap_auto_save_done = 1;
        snapshot_request_save(snap_auto_save_path);
    }
    if (snap_run_limit_ms && snap_elapsed_ms >= snap_run_limit_ms) {
        snap_quit_requested = 1;
        double   wall_ms    = snap_run_start_ns ? (double) (plat_get_ns() - snap_run_start_ns) / 1e6 : 0.0;
        double   pct        = (wall_ms > 0.0) ? (100.0 * (double) snap_elapsed_ms / wall_ms) : 0.0;
        uint64_t parity     = snapshot_compute_parity_hash();
        pclog("snapshot: run limit reached (%llu ms, wall=%.1f ms, rate=%.2f%%, tsc=%llu, CS:EIP=%04X:%08X, halted=%d, parity=0x%016llx)\n",
              (unsigned long long) snap_elapsed_ms, wall_ms, pct, (unsigned long long) tsc,
              CS, cpu_state.pc, cpu_halted, (unsigned long long) parity);
        return 1;
    }
    return 0;
}

int
snapshot_should_quit(void)
{
    return snap_quit_requested;
}
