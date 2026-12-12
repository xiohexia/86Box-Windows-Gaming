/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Scoped VM state snapshotting and RAM-backed HDD write overlay.
 */
#ifndef EMU_SNAPSHOT_H
#define EMU_SNAPSHOT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pc_timer_t;
typedef struct snapshot_stream_t snapshot_stream_t;

typedef int (*snapshot_save_fn)(snapshot_stream_t *s, void *priv);
typedef int (*snapshot_load_fn)(snapshot_stream_t *s, void *priv, uint32_t version);

/* Registry management (cleared on every hard reset). */
extern void snapshot_reset_registry(void);
extern void snapshot_register(const char *tag, uint32_t version,
                              snapshot_save_fn save_fn, snapshot_load_fn load_fn,
                              void *priv);

/* Stream write helpers (return 0 on success, -1 on error). */
extern int snap_write(snapshot_stream_t *s, const void *buf, size_t len);
extern int snap_write_u8(snapshot_stream_t *s, uint8_t v);
extern int snap_write_u16(snapshot_stream_t *s, uint16_t v);
extern int snap_write_u32(snapshot_stream_t *s, uint32_t v);
extern int snap_write_u64(snapshot_stream_t *s, uint64_t v);
extern int snap_write_i32(snapshot_stream_t *s, int32_t v);
extern int snap_write_i64(snapshot_stream_t *s, int64_t v);
extern int snap_write_f64(snapshot_stream_t *s, double v);
extern int snap_write_timer(snapshot_stream_t *s, const struct pc_timer_t *t);

/* Stream read helpers (return 0 on success, -1 on error). */
extern int snap_read(snapshot_stream_t *s, void *buf, size_t len);
extern int snap_read_u8(snapshot_stream_t *s, uint8_t *v);
extern int snap_read_u16(snapshot_stream_t *s, uint16_t *v);
extern int snap_read_u32(snapshot_stream_t *s, uint32_t *v);
extern int snap_read_u64(snapshot_stream_t *s, uint64_t *v);
extern int snap_read_i32(snapshot_stream_t *s, int32_t *v);
extern int snap_read_i64(snapshot_stream_t *s, int64_t *v);
extern int snap_read_f64(snapshot_stream_t *s, double *v);
extern int snap_read_timer(snapshot_stream_t *s, struct pc_timer_t *t);

#define snap_write_pod(s, v) snap_write((s), &(v), sizeof(v))
#define snap_read_pod(s, v)  snap_read((s), &(v), sizeof(v))

/* Async request API (safe to call from UI/CLI; executed at pc_run() boundary). */
extern void snapshot_request_save(const char *path);
extern void snapshot_request_load(const char *path);
extern void snapshot_process_pending(void);

/* CLI / benchmark automation hooks. */
extern void snapshot_set_startup_load(const char *path);
extern void snapshot_set_auto_save_ms(uint64_t ms, const char *path);
extern void snapshot_set_run_limit_ms(uint64_t ms);
extern void snapshot_on_hard_reset_done(void);
extern int  snapshot_tick_ms(uint32_t elapsed_ms);
extern int  snapshot_should_quit(void);

/* Subsystem snapshot registration hooks. */
extern void snapshot_register_ram(void);
extern void snapshot_register_cpu(void);
extern void timer_snapshot_register(void);
extern void hdd_overlay_register_snapshot(void);
extern void pic_snapshot_register(void);
extern void pit_snapshot_register(void);
extern void dma_snapshot_register(void);
extern void pci_snapshot_register(void);
extern void nvr_snapshot_register(void);

/* RAM-backed copy-on-write HDD sector overlay (protects real .vhd images). */
extern void hdd_overlay_set_enabled(int enabled);
extern int  hdd_overlay_is_enabled(void);
extern void hdd_overlay_clear_all(void);

/* Optional pre-save / post-load device quiesce hooks (e.g., Radeon Vulkan). */
extern void snapshot_register_quiesce(void (*pre_save)(void *priv),
                                      void (*post_load)(void *priv),
                                      void *priv);

#ifdef __cplusplus
}
#endif

#endif /* EMU_SNAPSHOT_H */
