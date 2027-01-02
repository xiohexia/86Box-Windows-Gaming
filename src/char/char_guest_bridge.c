/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          86Box Guest Bridge COM character device: bidirectional clipboard
 *          sync, host/guest file transfer (outbox & inbox), and active guest
 *          application reporting for Discord Rich Presence.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>
#endif
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/char.h>
#include <86box/path.h>
#include <86box/plat.h>
#include <86box/plat_unused.h>
#include <86box/thread.h>
#include <86box/version.h>
#include <86box/guest_bridge_proto.h>
#include <86box/guest_bridge.h>

#define GB_TX_RING_SZ (512u * 1024u)
#define GB_TX_RING_MASK (GB_TX_RING_SZ - 1u)

typedef struct char_guest_bridge_t {
    char_port_t *port;
    mutex_t     *lock;

    /* Configuration */
    int  cfg_clipboard;
    int  cfg_file_transfer;
    int  cfg_discord_presence;
    char cfg_outbox_dir[512];

    /* Connection & guest metadata */
    int      connected;
    uint32_t guest_caps;
    char     guest_info[128];
    char     active_app[128];
    char     active_exe[64];
    char     active_title[128];

    /* Host -> Guest TX ring buffer (read by UART on CPU thread) */
    uint8_t           tx_ring[GB_TX_RING_SZ];
    uint32_t          tx_head;
    uint32_t          tx_tail;
    volatile uint32_t tx_count;

    /* Guest -> Host streaming RX frame parser */
    gb_rx_parser_t rx;

    /* Guest -> Host clipboard reassembly */
    uint8_t *rx_clip_buf;
    uint32_t rx_clip_cap;
    uint32_t rx_clip_id;
    uint32_t rx_clip_total;
    uint32_t rx_clip_got;
    uint32_t rx_clip_want_crc;
    uint16_t rx_clip_next_seq;
    int      rx_clip_active;

    /* Echo suppression: last clipboard received from guest */
    uint32_t last_guest_clip_crc;
    uint32_t last_guest_clip_len;
    int      has_last_guest_clip;

    /* Host -> Guest clipboard sequence ID */
    uint32_t next_clip_id;

    /* Guest -> Host file outbox receive state */
    FILE    *rx_file;
    int      rx_file_active;
    uint32_t rx_file_id;
    uint32_t rx_file_total;
    uint32_t rx_file_got;
    uint32_t rx_file_crc;
    uint16_t rx_file_next_seq;
    char     rx_file_name[GB_MAX_FILENAME + 1];
    char     rx_file_part_path[1536];
    char     rx_file_final_path[1280];

    /* Host -> Guest file inbox send state */
    FILE    *tx_file;
    int      tx_file_active;
    int      tx_file_finishing;
    uint32_t tx_file_id;
    uint32_t tx_file_total;
    uint32_t tx_file_sent;
    uint32_t tx_file_crc;
    uint16_t tx_file_seq;
    char     tx_file_name[GB_MAX_FILENAME + 1];
    uint32_t next_file_id;
} char_guest_bridge_t;

static mutex_t                       *g_gb_global_lock = NULL;
static char_guest_bridge_t           *g_gb_active      = NULL;
static guest_bridge_host_callbacks_t  g_gb_cb;
static int                            g_gb_has_cb      = 0;

static void
gb_global_lock_init(void)
{
    if (!g_gb_global_lock)
        g_gb_global_lock = thread_create_mutex();
}

static int
gb_strcasecmp(const char *a, const char *b)
{
    while (*a && *b) {
        const int ca = tolower((unsigned char) *a);
        const int cb = tolower((unsigned char) *b);
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char) *a) - tolower((unsigned char) *b);
}

static int
gb_rename_utf8(const char *src, const char *dst)
{
#ifdef _WIN32
    wchar_t wsrc[1024];
    wchar_t wdst[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, wsrc, 1024))
        return -1;
    if (!MultiByteToWideChar(CP_UTF8, 0, dst, -1, wdst, 1024))
        return -1;
    return MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(src, dst);
#endif
}

static int
gb_file_exists_utf8(const char *path)
{
    FILE *f = plat_fopen(path, "rb");
    if (f) {
        fclose(f);
        return 1;
    }
    return 0;
}

static void
gb_resolve_outbox_dir(const char_guest_bridge_t *dev, char *out, size_t out_sz)
{
    if (!out || !out_sz)
        return;

    if (dev && dev->cfg_outbox_dir[0]) {
        snprintf(out, out_sz, "%s", dev->cfg_outbox_dir);
    } else if (usr_path[0]) {
        char base[1024];
        snprintf(base, sizeof(base), "%s", usr_path);
        path_append_filename(out, base, "outbox");
    } else {
        snprintf(out, out_sz, "outbox");
    }

    size_t len = strlen(out);
    while ((len > 1) && ((out[len - 1] == '/') || (out[len - 1] == '\\'))) {
#ifdef _WIN32
        if ((len == 3) && (out[1] == ':'))
            break;
#endif
        out[--len] = '\0';
    }
}

/* Strictly sanitize guest-supplied filename to a safe single-segment basename. */
static int
gb_sanitize_filename(const char *in, size_t in_len, char *out, size_t out_sz)
{
    if (!in || !in_len || !out || (out_sz < 4))
        return 0;

    /* Take only the last path component. */
    size_t start = 0;
    for (size_t i = 0; i < in_len; i++) {
        if ((in[i] == '/') || (in[i] == '\\') || (in[i] == ':'))
            start = i + 1;
    }

    size_t w = 0;
    for (size_t i = start; (i < in_len) && (w + 1 < out_sz) && (w < GB_MAX_FILENAME); i++) {
        const unsigned char ch = (unsigned char) in[i];
        if (ch == 0)
            break;
        if ((ch < 0x20u) || (ch == 0x7fu))
            continue;
        if ((ch == '<') || (ch == '>') || (ch == ':') || (ch == '"')
            || (ch == '/') || (ch == '\\') || (ch == '|') || (ch == '?') || (ch == '*')) {
            out[w++] = '_';
            continue;
        }
        out[w++] = (char) ch;
    }

    /* Strip trailing dots/spaces (invalid on Windows). */
    while ((w > 0) && ((out[w - 1] == ' ') || (out[w - 1] == '.')))
        w--;
    out[w] = '\0';

    if ((w == 0) || !strcmp(out, ".") || !strcmp(out, ".."))
        return 0;
    if (strstr(out, "..") != NULL)
        return 0;

    return 1;
}

static void
gb_build_unique_path(const char *dir, const char *filename, char *out_path, size_t out_sz,
                     char *out_name, size_t out_name_sz)
{
    char candidate[1280];

    snprintf(candidate, sizeof(candidate), "%.960s/%.200s", dir, filename);
    if (!gb_file_exists_utf8(candidate)) {
        snprintf(out_path, out_sz, "%s", candidate);
        snprintf(out_name, out_name_sz, "%.192s", filename);
        return;
    }

    /* Split stem and extension for non-clobbering "name (N).ext". */
    const char *dot = strrchr(filename, '.');
    char        stem[GB_MAX_FILENAME + 1];
    char        ext[64];

    if (dot && (dot != filename) && (strlen(dot) < sizeof(ext))) {
        size_t slen = (size_t) (dot - filename);
        if (slen > (GB_MAX_FILENAME - 16u - strlen(dot)))
            slen = GB_MAX_FILENAME - 16u - strlen(dot);
        memcpy(stem, filename, slen);
        stem[slen] = '\0';
        snprintf(ext, sizeof(ext), "%s", dot);
    } else {
        snprintf(stem, sizeof(stem), "%.176s", filename);
        ext[0] = '\0';
    }

    for (int n = 1; n <= 999; n++) {
        char numbered[256];
        snprintf(numbered, sizeof(numbered), "%.176s (%d)%.63s", stem, n, ext);
        snprintf(candidate, sizeof(candidate), "%.960s/%.255s", dir, numbered);
        if (!gb_file_exists_utf8(candidate)) {
            snprintf(out_path, out_sz, "%s", candidate);
            snprintf(out_name, out_name_sz, "%.192s", numbered);
            return;
        }
    }

    snprintf(out_path, out_sz, "%.960s/%.200s", dir, filename);
    snprintf(out_name, out_name_sz, "%.192s", filename);
}

/* Must be called with dev->lock held. */
static int
gb_tx_enqueue_raw(char_guest_bridge_t *dev, const uint8_t *data, size_t len)
{
    if ((len == 0) || (len > (GB_TX_RING_SZ - dev->tx_count)))
        return 0;

    for (size_t i = 0; i < len; i++) {
        dev->tx_ring[dev->tx_head] = data[i];
        dev->tx_head               = (dev->tx_head + 1u) & GB_TX_RING_MASK;
    }
    dev->tx_count += (uint32_t) len;
    return 1;
}

/* Must be called with dev->lock held. */
static int
gb_tx_enqueue_frame(char_guest_bridge_t *dev, uint8_t msg_type, uint16_t seq,
                    const uint8_t *payload, uint16_t payload_len)
{
    uint8_t      frame[GB_MAX_FRAME];
    const size_t n = gb_frame_encode(frame, msg_type, seq, payload, payload_len);
    if (!n)
        return 0;
    return gb_tx_enqueue_raw(dev, frame, n);
}

/* Must be called with dev->lock held. */
static void
gb_send_file_ack(char_guest_bridge_t *dev, uint32_t file_id, uint16_t ack_seq, uint8_t status)
{
    uint8_t p[8];
    gb_put_u32(&p[0], file_id);
    gb_put_u16(&p[4], ack_seq);
    p[6] = status;
    p[7] = 0;
    gb_tx_enqueue_frame(dev, GB_MSG_FILE_ACK, ack_seq, p, (uint16_t) sizeof(p));
}

/* Must be called with dev->lock held. */
static void
gb_rx_file_abort(char_guest_bridge_t *dev)
{
    if (dev->rx_file) {
        fclose(dev->rx_file);
        dev->rx_file = NULL;
    }
    if (dev->rx_file_part_path[0]) {
        plat_remove(dev->rx_file_part_path);
        dev->rx_file_part_path[0] = '\0';
    }
    dev->rx_file_active = 0;
}

/* Must be called with dev->lock held. */
static void
gb_tx_file_close(char_guest_bridge_t *dev)
{
    if (dev->tx_file) {
        fclose(dev->tx_file);
        dev->tx_file = NULL;
    }
    dev->tx_file_active    = 0;
    dev->tx_file_finishing = 0;
}

/* Must be called with dev->lock held. Sends next chunk or FILE_END for Host -> Guest transfer. */
static void
gb_tx_file_pump(char_guest_bridge_t *dev)
{
    if (!dev->tx_file_active || !dev->tx_file)
        return;

    if (dev->tx_file_sent >= dev->tx_file_total) {
        uint8_t p[8];
        gb_put_u32(&p[0], dev->tx_file_id);
        gb_put_u32(&p[4], dev->tx_file_crc);
        dev->tx_file_finishing = 1;
        gb_tx_enqueue_frame(dev, GB_MSG_FILE_END, 0xffffu, p, (uint16_t) sizeof(p));
        return;
    }

    uint8_t payload[4 + GB_FILE_CHUNK_BYTES];
    size_t  want = dev->tx_file_total - dev->tx_file_sent;
    if (want > GB_FILE_CHUNK_BYTES)
        want = GB_FILE_CHUNK_BYTES;

    const size_t got = fread(&payload[4], 1, want, dev->tx_file);
    if (got == 0) {
        /* Unexpected EOF; finalize with bytes sent so far. */
        dev->tx_file_total = dev->tx_file_sent;
        uint8_t p[8];
        gb_put_u32(&p[0], dev->tx_file_id);
        gb_put_u32(&p[4], dev->tx_file_crc);
        dev->tx_file_finishing = 1;
        gb_tx_enqueue_frame(dev, GB_MSG_FILE_END, 0xffffu, p, (uint16_t) sizeof(p));
        return;
    }

    gb_put_u32(&payload[0], dev->tx_file_id);
    dev->tx_file_crc = gb_crc32_update(dev->tx_file_crc, &payload[4], got);
    dev->tx_file_sent += (uint32_t) got;
    gb_tx_enqueue_frame(dev, GB_MSG_FILE_DATA, dev->tx_file_seq, payload, (uint16_t) (4u + got));
    dev->tx_file_seq++;
}

static uint32_t
gb_host_caps(const char_guest_bridge_t *dev)
{
    uint32_t caps = 0;
    if (dev->cfg_clipboard)
        caps |= GB_CAP_CLIPBOARD;
    if (dev->cfg_file_transfer)
        caps |= GB_CAP_FILE_OUTBOX | GB_CAP_FILE_INBOX;
    if (dev->cfg_discord_presence)
        caps |= GB_CAP_APP_PRESENCE;
    return caps;
}

/* Prettify common retro game executables and filter out OS shell noise. */
int
guest_bridge_format_app_name(const char *exe_name, const char *window_title,
                             char *out_name, size_t out_sz)
{
    static const char *const ignored_exes[] = {
        "explorer.exe",
        "progman.exe",
        "systray.exe",
        "taskman.exe",
        "taskmgr.exe",
        "rundll32.exe",
        "msgsrv32.exe",
        "ddhelp.exe",
        "86boxguest.exe",
        "ctfmon.exe",
        "dwm.exe",
        "csrss.exe",
        "winlogon.exe",
        "services.exe",
        "lsass.exe",
        NULL
    };

    static const struct {
        const char *exe;
        const char *title;
    } known_games[] = {
        { "speed2.exe",            "Need for Speed: Underground 2" },
        { "speed.exe",             "Need for Speed: Underground" },
        { "nfshp2.exe",            "Need for Speed: Hot Pursuit 2" },
        { "nfs5.exe",              "Need for Speed: Porsche Unleashed" },
        { "nfshs.exe",             "Need for Speed: High Stakes" },
        { "jasp.exe",              "Star Wars Jedi Knight: Jedi Academy" },
        { "jamp.exe",              "Star Wars Jedi Knight: Jedi Academy" },
        { "jk2sp.exe",             "Star Wars Jedi Knight II: Jedi Outcast" },
        { "jk2mp.exe",             "Star Wars Jedi Knight II: Jedi Outcast" },
        { "sims.exe",              "The Sims" },
        { "sims2.exe",             "The Sims 2" },
        { "simcity 4.exe",         "SimCity 4" },
        { "sc3u.exe",              "SimCity 3000 Unlimited" },
        { "motocross.exe",         "Motocross Madness" },
        { "mcm.exe",               "Motocross Madness" },
        { "mcm2.exe",              "Motocross Madness 2" },
        { "hl.exe",                "Half-Life" },
        { "quake2.exe",            "Quake II" },
        { "quake3.exe",            "Quake III Arena" },
        { "unrealtournament.exe",  "Unreal Tournament" },
        { "ut.exe",                "Unreal Tournament" },
        { "unreal.exe",            "Unreal" },
        { "deusex.exe",            "Deus Ex" },
        { "diablo ii.exe",         "Diablo II" },
        { "starcraft.exe",         "StarCraft" },
        { "war3.exe",              "Warcraft III" },
        { "empires2.exe",          "Age of Empires II" },
        { "age2_x1.exe",           "Age of Empires II: The Conquerors" },
        { "rct.exe",               "RollerCoaster Tycoon" },
        { "rct2.exe",              "RollerCoaster Tycoon 2" },
        { "gta3.exe",              "Grand Theft Auto III" },
        { "gta-vc.exe",            "Grand Theft Auto: Vice City" },
        { "maxpayne.exe",          "Max Payne" },
        { "mohaa.exe",             "Medal of Honor: Allied Assault" },
        { "codsp.exe",             "Call of Duty" },
        { "wolfsp.exe",            "Return to Castle Wolfenstein" },
        { "wolfmp.exe",            "Return to Castle Wolfenstein (MP)" },
        { "pinball.exe",           "Microsoft Pinball Arcade" },
        { "halo.exe",              "Halo: Combat Evolved" },
        { "morrowind.exe",         "The Elder Scrolls III: Morrowind" },
        { "bf1942.exe",            "Battlefield 1942" },
        { "3dmark2001.exe",        "3DMark2001 SE" },
        { "3dmark2000.exe",        "3DMark2000" },
        { "3dmark99.exe",          "3DMark99 MAX" },
        { "86boxbench.exe",        "86Box-Bench" },
        { NULL,                    NULL }
    };

    if (!out_name || !out_sz)
        return 0;
    out_name[0] = '\0';

    const char *exe   = exe_name ? exe_name : "";
    const char *title = window_title ? window_title : "";

    /* Strip any path from exe_name. */
    const char *slash = strrchr(exe, '\\');
    if (slash)
        exe = slash + 1;
    slash = strrchr(exe, '/');
    if (slash)
        exe = slash + 1;

    if (!exe[0] && !title[0])
        return 0;

    for (int i = 0; ignored_exes[i]; i++) {
        if (!gb_strcasecmp(exe, ignored_exes[i]))
            return 0;
    }

    for (int i = 0; known_games[i].exe; i++) {
        if (!gb_strcasecmp(exe, known_games[i].exe)) {
            snprintf(out_name, out_sz, "%s", known_games[i].title);
            return 1;
        }
    }

    /* Fall back to cleaned window title, or executable stem if title is empty. */
    while ((*title == ' ') || (*title == '\t'))
        title++;
    if (title[0]) {
        /* Ignore generic desktop titles. */
        if (!gb_strcasecmp(title, "Program Manager") || !gb_strcasecmp(title, "Start"))
            return 0;
        snprintf(out_name, out_sz, "%s", title);
        size_t len = strlen(out_name);
        while ((len > 0) && ((out_name[len - 1] == ' ') || (out_name[len - 1] == '\t')))
            out_name[--len] = '\0';
        return len > 0;
    }

    if (exe[0]) {
        snprintf(out_name, out_sz, "%s", exe);
        char *dot = strrchr(out_name, '.');
        if (dot && !gb_strcasecmp(dot, ".exe"))
            *dot = '\0';
        return out_name[0] != '\0';
    }

    return 0;
}

static void
gb_copy_callbacks(guest_bridge_host_callbacks_t *out, int *has_out)
{
    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    *has_out = g_gb_has_cb;
    if (g_gb_has_cb)
        *out = g_gb_cb;
    else
        memset(out, 0, sizeof(*out));
    thread_release_mutex(g_gb_global_lock);
}

static void
gb_handle_frame(char_guest_bridge_t *dev, uint8_t msg_type, uint16_t seq,
                const uint8_t *payload, uint16_t len)
{
    guest_bridge_host_callbacks_t cb;
    int                           has_cb = 0;

    /* Deferred callback payloads invoked after releasing dev->lock. */
    int      fire_conn      = 0;
    int      conn_state     = 0;
    char     conn_info[128] = { 0 };

    char    *clip_deliver     = NULL;
    size_t   clip_deliver_len = 0;

    int      fire_file_rx       = 0;
    char     file_rx_path[1280] = { 0 };
    char     file_rx_name[GB_MAX_FILENAME + 1] = { 0 };
    uint32_t file_rx_size       = 0;

    int      fire_file_tx       = 0;
    int      file_tx_ok         = 0;
    char     file_tx_name[GB_MAX_FILENAME + 1] = { 0 };
    char     file_tx_err[128]   = { 0 };

    int      fire_app          = 0;
    char     app_display[128]  = { 0 };
    char     app_exe[64]       = { 0 };
    char     app_title[128]    = { 0 };

    thread_wait_mutex(dev->lock);

    switch (msg_type) {
        case GB_MSG_HELLO:
            {
                if (len >= 4) {
                    dev->guest_caps = gb_get_u32(&payload[0]);
                    size_t ilen     = (size_t) (len - 4u);
                    if (ilen >= sizeof(dev->guest_info))
                        ilen = sizeof(dev->guest_info) - 1u;
                    memcpy(dev->guest_info, &payload[4], ilen);
                    dev->guest_info[ilen] = '\0';
                } else {
                    dev->guest_caps = GB_CAP_CLIPBOARD | GB_CAP_FILE_OUTBOX | GB_CAP_FILE_INBOX | GB_CAP_APP_PRESENCE;
                    snprintf(dev->guest_info, sizeof(dev->guest_info), "Guest");
                }
                dev->connected       = 1;
                dev->rx_clip_active  = 0;
                gb_rx_file_abort(dev);
                gb_tx_file_close(dev);

                /* Send HELLO_ACK. */
                uint8_t     ack[128];
                const char *hinfo = EMU_NAME " " EMU_VERSION_FULL;
                size_t      hlen  = strlen(hinfo);
                if (hlen > (sizeof(ack) - 4u))
                    hlen = sizeof(ack) - 4u;
                gb_put_u32(&ack[0], gb_host_caps(dev));
                memcpy(&ack[4], hinfo, hlen);
                gb_tx_enqueue_frame(dev, GB_MSG_HELLO_ACK, seq, ack, (uint16_t) (4u + hlen));

                fire_conn  = 1;
                conn_state = 1;
                snprintf(conn_info, sizeof(conn_info), "%s", dev->guest_info);
                break;
            }

        case GB_MSG_PING:
            gb_tx_enqueue_frame(dev, GB_MSG_PONG, seq, payload, len);
            break;

        case GB_MSG_CLIP_TEXT:
            if (dev->cfg_clipboard && (len >= 4)) {
                const size_t tlen = (size_t) (len - 4u);
                clip_deliver      = (char *) malloc(tlen + 1u);
                if (clip_deliver) {
                    memcpy(clip_deliver, &payload[4], tlen);
                    clip_deliver[tlen]       = '\0';
                    clip_deliver_len         = tlen;
                    dev->last_guest_clip_crc = gb_crc32((const uint8_t *) clip_deliver, tlen);
                    dev->last_guest_clip_len = (uint32_t) tlen;
                    dev->has_last_guest_clip = 1;
                }
            }
            break;

        case GB_MSG_CLIP_BEGIN:
            if (dev->cfg_clipboard && (len >= 12)) {
                const uint32_t cid   = gb_get_u32(&payload[0]);
                const uint32_t total = gb_get_u32(&payload[4]);
                const uint32_t crc   = gb_get_u32(&payload[8]);
                if (total <= GB_MAX_CLIP_BYTES) {
                    if (total + 1u > dev->rx_clip_cap) {
                        uint8_t *nb = (uint8_t *) realloc(dev->rx_clip_buf, total + 1u);
                        if (nb) {
                            dev->rx_clip_buf = nb;
                            dev->rx_clip_cap = total + 1u;
                        } else {
                            dev->rx_clip_active = 0;
                            break;
                        }
                    }
                    dev->rx_clip_id       = cid;
                    dev->rx_clip_total    = total;
                    dev->rx_clip_got      = 0;
                    dev->rx_clip_want_crc = crc;
                    dev->rx_clip_next_seq = 0;
                    dev->rx_clip_active   = 1;
                }
            }
            break;

        case GB_MSG_CLIP_DATA:
            if (dev->rx_clip_active && (len >= 4)) {
                const uint32_t cid   = gb_get_u32(&payload[0]);
                const size_t   dlen  = (size_t) (len - 4u);
                if ((cid == dev->rx_clip_id) && (seq == dev->rx_clip_next_seq)
                    && (dev->rx_clip_got + dlen <= dev->rx_clip_total)) {
                    memcpy(dev->rx_clip_buf + dev->rx_clip_got, &payload[4], dlen);
                    dev->rx_clip_got += (uint32_t) dlen;
                    dev->rx_clip_next_seq++;
                } else {
                    dev->rx_clip_active = 0;
                }
            }
            break;

        case GB_MSG_CLIP_END:
            if (dev->rx_clip_active && (len >= 8)) {
                const uint32_t cid = gb_get_u32(&payload[0]);
                const uint32_t crc = gb_get_u32(&payload[4]);
                if ((cid == dev->rx_clip_id) && (dev->rx_clip_got == dev->rx_clip_total)) {
                    const uint32_t got_crc = gb_crc32(dev->rx_clip_buf, dev->rx_clip_got);
                    if ((got_crc == crc) && (got_crc == dev->rx_clip_want_crc)) {
                        clip_deliver = (char *) malloc(dev->rx_clip_got + 1u);
                        if (clip_deliver) {
                            memcpy(clip_deliver, dev->rx_clip_buf, dev->rx_clip_got);
                            clip_deliver[dev->rx_clip_got] = '\0';
                            clip_deliver_len               = dev->rx_clip_got;
                            dev->last_guest_clip_crc       = got_crc;
                            dev->last_guest_clip_len       = dev->rx_clip_got;
                            dev->has_last_guest_clip       = 1;
                        }
                    }
                }
                dev->rx_clip_active = 0;
            }
            break;

        case GB_MSG_FILE_BEGIN:
            if (len < 9)
                break;
            {
                const uint32_t fid   = gb_get_u32(&payload[0]);
                const uint32_t total = gb_get_u32(&payload[4]);

                if (!dev->cfg_file_transfer) {
                    gb_send_file_ack(dev, fid, 0, GB_STATUS_DISABLED);
                    break;
                }
                if (total > GB_MAX_FILE_BYTES) {
                    gb_send_file_ack(dev, fid, 0, GB_STATUS_TOO_LARGE);
                    break;
                }

                char safe_name[GB_MAX_FILENAME + 1];
                if (!gb_sanitize_filename((const char *) &payload[8], (size_t) (len - 8u),
                                          safe_name, sizeof(safe_name))) {
                    gb_send_file_ack(dev, fid, 0, GB_STATUS_BAD_NAME);
                    break;
                }

                gb_rx_file_abort(dev);

                char outbox[1024];
                gb_resolve_outbox_dir(dev, outbox, sizeof(outbox));
                if (!plat_dir_check(outbox))
                    plat_dir_create(outbox);

                gb_build_unique_path(outbox, safe_name,
                                     dev->rx_file_final_path, sizeof(dev->rx_file_final_path),
                                     dev->rx_file_name, sizeof(dev->rx_file_name));
                snprintf(dev->rx_file_part_path, sizeof(dev->rx_file_part_path),
                         "%s.part", dev->rx_file_final_path);

                dev->rx_file = plat_fopen(dev->rx_file_part_path, "wb");
                if (!dev->rx_file) {
                    dev->rx_file_part_path[0] = '\0';
                    gb_send_file_ack(dev, fid, 0, GB_STATUS_IO_ERR);
                    break;
                }

                dev->rx_file_active   = 1;
                dev->rx_file_id       = fid;
                dev->rx_file_total    = total;
                dev->rx_file_got      = 0;
                dev->rx_file_crc      = 0;
                dev->rx_file_next_seq = 0;
                gb_send_file_ack(dev, fid, 0, GB_STATUS_OK);
                break;
            }

        case GB_MSG_FILE_DATA:
            if (len < 4)
                break;
            {
                const uint32_t fid  = gb_get_u32(&payload[0]);
                const size_t   dlen = (size_t) (len - 4u);

                if (!dev->rx_file_active || (fid != dev->rx_file_id)) {
                    gb_send_file_ack(dev, fid, seq, GB_STATUS_SEQ_ERR);
                    break;
                }
                if (seq != dev->rx_file_next_seq) {
                    gb_send_file_ack(dev, fid, seq, GB_STATUS_SEQ_ERR);
                    break;
                }
                if (dev->rx_file_got + dlen > dev->rx_file_total) {
                    gb_rx_file_abort(dev);
                    gb_send_file_ack(dev, fid, seq, GB_STATUS_TOO_LARGE);
                    break;
                }
                if ((dlen > 0) && (fwrite(&payload[4], 1, dlen, dev->rx_file) != dlen)) {
                    gb_rx_file_abort(dev);
                    gb_send_file_ack(dev, fid, seq, GB_STATUS_IO_ERR);
                    break;
                }
                dev->rx_file_crc = gb_crc32_update(dev->rx_file_crc, &payload[4], dlen);
                dev->rx_file_got += (uint32_t) dlen;
                dev->rx_file_next_seq++;
                gb_send_file_ack(dev, fid, seq, GB_STATUS_OK);
                break;
            }

        case GB_MSG_FILE_END:
            if (len < 8)
                break;
            {
                const uint32_t fid      = gb_get_u32(&payload[0]);
                const uint32_t want_crc = gb_get_u32(&payload[4]);

                if (!dev->rx_file_active || (fid != dev->rx_file_id)) {
                    gb_send_file_ack(dev, fid, 0xffffu, GB_STATUS_SEQ_ERR);
                    break;
                }
                if ((dev->rx_file_got != dev->rx_file_total) || (dev->rx_file_crc != want_crc)) {
                    gb_rx_file_abort(dev);
                    gb_send_file_ack(dev, fid, 0xffffu, GB_STATUS_CRC_ERR);
                    break;
                }

                fclose(dev->rx_file);
                dev->rx_file        = NULL;
                dev->rx_file_active = 0;

                if (gb_rename_utf8(dev->rx_file_part_path, dev->rx_file_final_path) != 0) {
                    plat_remove(dev->rx_file_part_path);
                    dev->rx_file_part_path[0] = '\0';
                    gb_send_file_ack(dev, fid, 0xffffu, GB_STATUS_IO_ERR);
                    break;
                }
                dev->rx_file_part_path[0] = '\0';

                gb_send_file_ack(dev, fid, 0xffffu, GB_STATUS_OK);

                fire_file_rx = 1;
                snprintf(file_rx_path, sizeof(file_rx_path), "%s", dev->rx_file_final_path);
                snprintf(file_rx_name, sizeof(file_rx_name), "%s", dev->rx_file_name);
                file_rx_size = dev->rx_file_total;
                break;
            }

        case GB_MSG_FILE_ACK:
            if (dev->tx_file_active && (len >= 7)) {
                const uint32_t fid     = gb_get_u32(&payload[0]);
                const uint16_t ack_seq = gb_get_u16(&payload[4]);
                const uint8_t  status  = payload[6];

                if (fid == dev->tx_file_id) {
                    if (status != GB_STATUS_OK) {
                        fire_file_tx = 1;
                        file_tx_ok   = 0;
                        snprintf(file_tx_name, sizeof(file_tx_name), "%s", dev->tx_file_name);
                        snprintf(file_tx_err, sizeof(file_tx_err), "Guest rejected transfer (status %u)", status);
                        gb_tx_file_close(dev);
                    } else if (dev->tx_file_finishing && (ack_seq == 0xffffu)) {
                        fire_file_tx = 1;
                        file_tx_ok   = 1;
                        snprintf(file_tx_name, sizeof(file_tx_name), "%s", dev->tx_file_name);
                        gb_tx_file_close(dev);
                    } else {
                        gb_tx_file_pump(dev);
                    }
                }
            }
            break;

        case GB_MSG_APP_ACTIVE:
            if (dev->cfg_discord_presence && (len >= 4)) {
                const uint8_t exe_len   = payload[1];
                const uint8_t title_len = payload[2];
                if ((size_t) (4u + exe_len + title_len) <= (size_t) len) {
                    char exe_tmp[64];
                    char title_tmp[128];
                    char disp_tmp[128];

                    size_t el = exe_len;
                    if (el >= sizeof(exe_tmp))
                        el = sizeof(exe_tmp) - 1u;
                    memcpy(exe_tmp, &payload[4], el);
                    exe_tmp[el] = '\0';

                    size_t tl = title_len;
                    if (tl >= sizeof(title_tmp))
                        tl = sizeof(title_tmp) - 1u;
                    memcpy(title_tmp, &payload[4u + exe_len], tl);
                    title_tmp[tl] = '\0';

                    if (!guest_bridge_format_app_name(exe_tmp, title_tmp, disp_tmp, sizeof(disp_tmp)))
                        disp_tmp[0] = '\0';

                    if (strcmp(dev->active_app, disp_tmp) != 0) {
                        snprintf(dev->active_app, sizeof(dev->active_app), "%s", disp_tmp);
                        snprintf(dev->active_exe, sizeof(dev->active_exe), "%s", exe_tmp);
                        snprintf(dev->active_title, sizeof(dev->active_title), "%s", title_tmp);
                        fire_app = 1;
                        snprintf(app_display, sizeof(app_display), "%s", disp_tmp);
                        snprintf(app_exe, sizeof(app_exe), "%s", exe_tmp);
                        snprintf(app_title, sizeof(app_title), "%s", title_tmp);
                    }
                }
            }
            break;

        default:
            break;
    }

    thread_release_mutex(dev->lock);

    if (fire_conn || clip_deliver || fire_file_rx || fire_file_tx || fire_app) {
        gb_copy_callbacks(&cb, &has_cb);
        if (has_cb) {
            if (fire_conn && cb.on_connection_changed)
                cb.on_connection_changed(conn_state, conn_info, cb.ctx);
            if (clip_deliver && cb.on_clip_from_guest)
                cb.on_clip_from_guest(clip_deliver, clip_deliver_len, cb.ctx);
            if (fire_file_rx && cb.on_file_received)
                cb.on_file_received(file_rx_path, file_rx_name, file_rx_size, cb.ctx);
            if (fire_file_tx && cb.on_file_sent)
                cb.on_file_sent(file_tx_name, file_tx_ok, file_tx_ok ? NULL : file_tx_err, cb.ctx);
            if (fire_app && cb.on_app_changed)
                cb.on_app_changed(app_display, app_exe, app_title, cb.ctx);
        }
    }

    if (clip_deliver)
        free(clip_deliver);
}

static size_t
char_guest_bridge_read(uint8_t *buf, size_t len, void *priv)
{
    char_guest_bridge_t *dev = (char_guest_bridge_t *) priv;

    /* Lock-free fast check: zero mutex cost during idle gaming. */
    if (!dev->tx_count || !len)
        return 0;

    thread_wait_mutex(dev->lock);
    size_t got = 0;
    while ((got < len) && (dev->tx_count > 0)) {
        buf[got++]   = dev->tx_ring[dev->tx_tail];
        dev->tx_tail = (dev->tx_tail + 1u) & GB_TX_RING_MASK;
        dev->tx_count--;
    }
    thread_release_mutex(dev->lock);
    return got;
}

static size_t
char_guest_bridge_write(uint8_t *buf, size_t len, void *priv)
{
    char_guest_bridge_t *dev = (char_guest_bridge_t *) priv;

    for (size_t i = 0; i < len; i++) {
        if (gb_rx_feed(&dev->rx, buf[i])) {
            gb_handle_frame(dev, dev->rx.msg_type, dev->rx.seq,
                            &dev->rx.buf[GB_HDR_SIZE], dev->rx.payload_len);
        }
    }
    return len;
}

static uint32_t
char_guest_bridge_status(UNUSED(void *priv))
{
    return CHAR_COM_CTS | CHAR_COM_DSR | CHAR_COM_DCD;
}

static void
char_guest_bridge_close(void *priv)
{
    char_guest_bridge_t           *dev = (char_guest_bridge_t *) priv;
    guest_bridge_host_callbacks_t  cb;
    int                            has_cb     = 0;
    int                            was_conn   = 0;
    int                            had_app    = 0;

    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    if (g_gb_active == dev)
        g_gb_active = NULL;
    thread_release_mutex(g_gb_global_lock);

    thread_wait_mutex(dev->lock);
    was_conn = dev->connected;
    had_app  = (dev->active_app[0] != '\0');
    gb_rx_file_abort(dev);
    gb_tx_file_close(dev);
    if (dev->rx_clip_buf) {
        free(dev->rx_clip_buf);
        dev->rx_clip_buf = NULL;
    }
    thread_release_mutex(dev->lock);

    gb_copy_callbacks(&cb, &has_cb);
    if (has_cb) {
        if (had_app && cb.on_app_changed)
            cb.on_app_changed("", "", "", cb.ctx);
        if (was_conn && cb.on_connection_changed)
            cb.on_connection_changed(0, "", cb.ctx);
    }

    thread_close_mutex(dev->lock);
    free(dev);
}

static void *
char_guest_bridge_init(UNUSED(const device_t *info))
{
    char_guest_bridge_t *dev = (char_guest_bridge_t *) calloc(1, sizeof(char_guest_bridge_t));
    if (!dev)
        return NULL;

    dev->lock                 = thread_create_mutex();
    dev->cfg_clipboard        = device_get_config_int("clipboard_sync");
    dev->cfg_file_transfer    = device_get_config_int("file_transfer");
    dev->cfg_discord_presence = device_get_config_int("discord_presence");

    const char *outbox = device_get_config_string("outbox_dir");
    if (outbox && outbox[0])
        snprintf(dev->cfg_outbox_dir, sizeof(dev->cfg_outbox_dir), "%s", outbox);

    dev->next_clip_id = 1;
    dev->next_file_id = 1;
    gb_rx_reset(&dev->rx);

    dev->port = char_attach(CHAR_COM_IDLE_BACKOFF,
                            char_guest_bridge_read,
                            char_guest_bridge_write,
                            char_guest_bridge_status,
                            NULL, NULL, dev);

    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    g_gb_active = dev;
    thread_release_mutex(g_gb_global_lock);

    return dev;
}

/* ---- Public Host API (thread-safe, called from Qt/SDL frontend) --------- */

void
guest_bridge_set_callbacks(const guest_bridge_host_callbacks_t *cb)
{
    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    if (cb) {
        g_gb_cb     = *cb;
        g_gb_has_cb = 1;
    } else {
        memset(&g_gb_cb, 0, sizeof(g_gb_cb));
        g_gb_has_cb = 0;
    }
    thread_release_mutex(g_gb_global_lock);
}

int
guest_bridge_is_attached(void)
{
    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    const int attached = (g_gb_active != NULL);
    thread_release_mutex(g_gb_global_lock);
    return attached;
}

int
guest_bridge_is_connected(void)
{
    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    char_guest_bridge_t *dev = g_gb_active;
    int                  res = 0;
    if (dev) {
        thread_wait_mutex(dev->lock);
        res = dev->connected;
        thread_release_mutex(dev->lock);
    }
    thread_release_mutex(g_gb_global_lock);
    return res;
}

void
guest_bridge_get_status(int *attached, int *connected, char *guest_info, size_t info_sz,
                        char *outbox_dir, size_t outbox_sz, char *active_app, size_t app_sz)
{
    if (attached)
        *attached = 0;
    if (connected)
        *connected = 0;
    if (guest_info && info_sz)
        guest_info[0] = '\0';
    if (outbox_dir && outbox_sz)
        gb_resolve_outbox_dir(NULL, outbox_dir, outbox_sz);
    if (active_app && app_sz)
        active_app[0] = '\0';

    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    char_guest_bridge_t *dev = g_gb_active;
    if (dev) {
        thread_wait_mutex(dev->lock);
        if (attached)
            *attached = 1;
        if (connected)
            *connected = dev->connected;
        if (guest_info && info_sz)
            snprintf(guest_info, info_sz, "%s", dev->guest_info);
        if (outbox_dir && outbox_sz)
            gb_resolve_outbox_dir(dev, outbox_dir, outbox_sz);
        if (active_app && app_sz)
            snprintf(active_app, app_sz, "%s", dev->active_app);
        thread_release_mutex(dev->lock);
    }
    thread_release_mutex(g_gb_global_lock);
}

int
guest_bridge_send_host_clipboard(const char *utf8_text, size_t len)
{
    if (!utf8_text || (len == 0))
        return 0;
    if (len > GB_MAX_CLIP_BYTES)
        len = GB_MAX_CLIP_BYTES;

    const uint32_t crc = gb_crc32((const uint8_t *) utf8_text, len);

    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    char_guest_bridge_t *dev = g_gb_active;
    int                  ok  = 0;

    if (dev) {
        thread_wait_mutex(dev->lock);
        if (dev->connected && dev->cfg_clipboard && (dev->guest_caps & GB_CAP_CLIPBOARD)) {
            /* Suppress echo when Qt fires dataChanged right after we applied guest clipboard. */
            if (dev->has_last_guest_clip && (dev->last_guest_clip_len == (uint32_t) len)
                && (dev->last_guest_clip_crc == crc)) {
                dev->has_last_guest_clip = 0;
                ok                       = 1;
            } else {
                const uint32_t cid = dev->next_clip_id++;
                if (len <= (GB_MAX_PAYLOAD - 4u)) {
                    uint8_t p[GB_MAX_PAYLOAD];
                    gb_put_u32(&p[0], cid);
                    memcpy(&p[4], utf8_text, len);
                    ok = gb_tx_enqueue_frame(dev, GB_MSG_CLIP_TEXT, 0, p, (uint16_t) (4u + len));
                } else {
                    /* Estimate total wire bytes needed and ensure it fits in TX ring. */
                    const uint32_t chunks = (uint32_t) ((len + GB_CLIP_CHUNK_BYTES - 1u) / GB_CLIP_CHUNK_BYTES);
                    const size_t   need   = (size_t) (chunks + 2u) * (GB_HDR_SIZE + 12u + GB_CRC_SIZE) + len;
                    if (need <= (GB_TX_RING_SZ - dev->tx_count)) {
                        uint8_t hdr[12];
                        gb_put_u32(&hdr[0], cid);
                        gb_put_u32(&hdr[4], (uint32_t) len);
                        gb_put_u32(&hdr[8], crc);
                        ok = gb_tx_enqueue_frame(dev, GB_MSG_CLIP_BEGIN, 0, hdr, 12);

                        uint16_t seq = 0;
                        size_t   off = 0;
                        while (ok && (off < len)) {
                            size_t chunk = len - off;
                            if (chunk > GB_CLIP_CHUNK_BYTES)
                                chunk = GB_CLIP_CHUNK_BYTES;
                            uint8_t p[4 + GB_CLIP_CHUNK_BYTES];
                            gb_put_u32(&p[0], cid);
                            memcpy(&p[4], utf8_text + off, chunk);
                            ok = gb_tx_enqueue_frame(dev, GB_MSG_CLIP_DATA, seq++, p, (uint16_t) (4u + chunk));
                            off += chunk;
                        }
                        if (ok) {
                            uint8_t endp[8];
                            gb_put_u32(&endp[0], cid);
                            gb_put_u32(&endp[4], crc);
                            ok = gb_tx_enqueue_frame(dev, GB_MSG_CLIP_END, seq, endp, 8);
                        }
                    }
                }
            }
        }
        thread_release_mutex(dev->lock);
    }

    thread_release_mutex(g_gb_global_lock);
    return ok;
}

int
guest_bridge_send_file_to_guest(const char *host_path)
{
    if (!host_path || !host_path[0])
        return -1;

    FILE *f = plat_fopen(host_path, "rb");
    if (!f)
        return -2;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -2;
    }
    const long fsz = ftell(f);
    if ((fsz < 0) || ((uint64_t) fsz > GB_MAX_FILE_BYTES)) {
        fclose(f);
        return -3;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -2;
    }

    char safe_name[GB_MAX_FILENAME + 1];
    if (!gb_sanitize_filename(host_path, strlen(host_path), safe_name, sizeof(safe_name))) {
        fclose(f);
        return -4;
    }

    gb_global_lock_init();
    thread_wait_mutex(g_gb_global_lock);
    char_guest_bridge_t *dev = g_gb_active;
    int                  rc  = -5;

    if (dev) {
        thread_wait_mutex(dev->lock);
        if (!dev->connected || !dev->cfg_file_transfer || !(dev->guest_caps & GB_CAP_FILE_INBOX)) {
            rc = -5;
        } else if (dev->tx_file_active) {
            rc = -6; /* transfer already in progress */
        } else {
            const uint32_t fid  = dev->next_file_id++;
            const size_t   nlen = strlen(safe_name);
            uint8_t        p[8 + GB_MAX_FILENAME + 1];

            gb_put_u32(&p[0], fid);
            gb_put_u32(&p[4], (uint32_t) fsz);
            memcpy(&p[8], safe_name, nlen);

            if (gb_tx_enqueue_frame(dev, GB_MSG_FILE_BEGIN, 0, p, (uint16_t) (8u + nlen))) {
                dev->tx_file           = f;
                dev->tx_file_active    = 1;
                dev->tx_file_finishing = 0;
                dev->tx_file_id        = fid;
                dev->tx_file_total     = (uint32_t) fsz;
                dev->tx_file_sent      = 0;
                dev->tx_file_crc       = 0;
                dev->tx_file_seq       = 0;
                snprintf(dev->tx_file_name, sizeof(dev->tx_file_name), "%s", safe_name);
                f  = NULL; /* ownership transferred */
                rc = 0;
            } else {
                rc = -7;
            }
        }
        thread_release_mutex(dev->lock);
    }

    thread_release_mutex(g_gb_global_lock);
    if (f)
        fclose(f);
    return rc;
}

// clang-format off
static const device_config_t char_guest_bridge_com_config[] = {
    {
        .name           = "clipboard_sync",
        .description    = "Sync clipboard between host and guest",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "file_transfer",
        .description    = "Enable file transfer (Outbox / Send to Guest)",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "discord_presence",
        .description    = "Report active guest app/game to Discord",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "outbox_dir",
        .description    = "Host outbox directory (blank = VM outbox folder)",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t char_guest_bridge_com_device = {
    .name          = "86Box Guest Bridge",
    .internal_name = "guest_bridge",
    .flags         = DEVICE_COM | DEVICE_HOTPLUG,
    .local         = 0,
    .init          = char_guest_bridge_init,
    .close         = char_guest_bridge_close,
    .reset         = NULL,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = char_guest_bridge_com_config
};
