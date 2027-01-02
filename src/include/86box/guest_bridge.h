/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Host-side API for the 86Box Guest Bridge COM character device.
 */
#ifndef EMU_GUEST_BRIDGE_H
#define EMU_GUEST_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct guest_bridge_host_callbacks_t {
    void (*on_clip_from_guest)(const char *utf8_text, size_t len, void *ctx);
    void (*on_file_received)(const char *host_path, const char *filename, uint32_t size, void *ctx);
    void (*on_file_sent)(const char *filename, int ok, const char *err_msg, void *ctx);
    void (*on_app_changed)(const char *display_name, const char *exe_name, const char *window_title, void *ctx);
    void (*on_connection_changed)(int connected, const char *guest_info, void *ctx);
    void *ctx;
} guest_bridge_host_callbacks_t;

/* Register UI/frontend callbacks (called from Qt/SDL frontend; pass NULL to clear). */
extern void guest_bridge_set_callbacks(const guest_bridge_host_callbacks_t *cb);

/* Host -> Guest operations (thread-safe; may be called from GUI thread). */
extern int  guest_bridge_is_attached(void);
extern int  guest_bridge_is_connected(void);
extern void guest_bridge_get_status(int *attached, int *connected, char *guest_info, size_t info_sz,
                                    char *outbox_dir, size_t outbox_sz, char *active_app, size_t app_sz);
extern int  guest_bridge_send_host_clipboard(const char *utf8_text, size_t len);
extern int  guest_bridge_send_file_to_guest(const char *host_path);

/* Prettify a guest executable / window title for Discord Rich Presence.
   Returns 1 if a meaningful non-shell application is active, 0 if idle/desktop. */
extern int  guest_bridge_format_app_name(const char *exe_name, const char *window_title,
                                         char *out_name, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* EMU_GUEST_BRIDGE_H */
