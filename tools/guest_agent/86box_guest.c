/*
 * 86BoxGuest.exe — 32-bit Windows 95 / 98 / ME / 2000 / XP Guest Agent
 *
 * Talks to 86Box's "86Box Guest Bridge" COM character device (auto-detected on
 * COM1-COM4) with zero kernel drivers:
 *   - Two-way Host <-> Guest Clipboard sync (SetClipboardViewer + UTF-8/ANSI)
 *   - Drag-and-drop / File Picker / Explorer "Send To" -> Host Outbox
 *   - Host -> Guest Inbox (C:\86Box_Inbox\)
 *   - Foreground application / game reporting for Discord Rich Presence
 *
 * Build with tools/guest_agent/Makefile (i686-w64-mingw32-gcc, -nostdlib).
 */
#define COBJMACROS
#include <stdint.h>
#include <stddef.h>
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <objbase.h>
#include <tlhelp32.h>

#include <86box/guest_bridge_proto.h>

/* ---- Minimal freestanding helpers (-nostdlib) --------------------------- */

void *
memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *) dst;
    while (n--)
        *p++ = (uint8_t) c;
    return dst;
}

void *
memcpy(void *dst, const void *src, size_t n)
{
    uint8_t       *d = (uint8_t *) dst;
    const uint8_t *s = (const uint8_t *) src;
    while (n--)
        *d++ = *s++;
    return dst;
}

size_t
strlen(const char *s)
{
    size_t n = 0;
    if (!s)
        return 0;
    while (s[n])
        n++;
    return n;
}

static size_t
s_len(const char *s)
{
    return strlen(s);
}

static int
s_cmp(const char *a, const char *b)
{
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return (unsigned char) *a - (unsigned char) *b;
}

static int
s_icmp(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = (unsigned char) *a++;
        int cb = (unsigned char) *b++;
        if (ca >= 'A' && ca <= 'Z')
            ca += 32;
        if (cb >= 'A' && cb <= 'Z')
            cb += 32;
        if (ca != cb)
            return ca - cb;
    }
    return (unsigned char) *a - (unsigned char) *b;
}

static void
s_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || !cap)
        return;
    size_t i = 0;
    if (src) {
        while (src[i] && (i + 1 < cap)) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void
s_cat(char *dst, size_t cap, const char *src)
{
    if (!dst || !cap || !src)
        return;
    size_t i = s_len(dst);
    size_t j = 0;
    while (src[j] && (i + 1 < cap))
        dst[i++] = src[j++];
    dst[i] = '\0';
}

static void *
mem_alloc(size_t n)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n ? n : 1);
}

static void *
mem_realloc(void *p, size_t n)
{
    if (!p)
        return mem_alloc(n);
    return HeapReAlloc(GetProcessHeap(), 0, p, n ? n : 1);
}

static void
mem_free(void *p)
{
    if (p)
        HeapFree(GetProcessHeap(), 0, p);
}

/* ---- Constants & Window IDs --------------------------------------------- */

#define APP_WND_CLASS       "86BoxGuestAgentWnd"
#define APP_MUTEX_NAME      "86BoxGuestAgentSingleInstance"
#define INBOX_DIR           "C:\\86Box_Inbox"
#define COPYDATA_SEND_FILE  0x86B00001u

#define WM_TRAYICON         (WM_APP + 1)
#define WM_APP_SET_CLIP     (WM_APP + 2)
#define WM_APP_STATUS_UPD   (WM_APP + 3)
#define WM_APP_LOG_LINE     (WM_APP + 4)

#define TIMER_APP_WATCH     1

#define IDM_OPEN_DROP       1001
#define IDM_SEND_FILE       1002
#define IDM_OPEN_INBOX      1003
#define IDM_SYNC_CLIP       1004
#define IDM_TOGGLE_CLIP     1005
#define IDM_TOGGLE_APP      1006
#define IDM_INSTALL_SENDTO  1007
#define IDM_TOGGLE_AUTOSTART 1008
#define IDM_EXIT            1009

#define IDC_STATUS_LABEL    2001
#define IDC_BTN_SEND        2002
#define IDC_BTN_INBOX       2003
#define IDC_BTN_CLIP        2004
#define IDC_LOG_EDIT        2005

#define SEND_QUEUE_MAX      32

/* ---- Toolhelp32 dynamic resolution (Win98 / ME / 2000 / XP) ------------- */

typedef HANDLE(WINAPI *pfnCreateToolhelp32Snapshot)(DWORD, DWORD);
typedef BOOL(WINAPI *pfnProcess32First)(HANDLE, LPPROCESSENTRY32);
typedef BOOL(WINAPI *pfnProcess32Next)(HANDLE, LPPROCESSENTRY32);

static pfnCreateToolhelp32Snapshot fnCreateToolhelp32Snapshot = NULL;
static pfnProcess32First           fnProcess32First           = NULL;
static pfnProcess32Next            fnProcess32Next            = NULL;

static void
resolve_toolhelp(void)
{
    HMODULE hK32 = GetModuleHandleA("kernel32.dll");
    if (!hK32)
        return;
    fnCreateToolhelp32Snapshot = (pfnCreateToolhelp32Snapshot) (void *) GetProcAddress(hK32, "CreateToolhelp32Snapshot");
    fnProcess32First           = (pfnProcess32First) (void *) GetProcAddress(hK32, "Process32First");
    fnProcess32Next            = (pfnProcess32Next) (void *) GetProcAddress(hK32, "Process32Next");
}

static int
get_process_exe_name(DWORD pid, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!fnCreateToolhelp32Snapshot || !fnProcess32First || !fnProcess32Next)
        return 0;

    HANDLE snap = fnCreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;

    PROCESSENTRY32 pe;
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    int found = 0;

    if (fnProcess32First(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid) {
                const char *base = pe.szExeFile;
                for (const char *p = pe.szExeFile; *p; p++) {
                    if ((*p == '\\') || (*p == '/'))
                        base = p + 1;
                }
                s_copy(out, out_sz, base);
                found = 1;
                break;
            }
        } while (fnProcess32Next(snap, &pe));
    }

    CloseHandle(snap);
    return found;
}

/* ---- Global State ------------------------------------------------------- */

static HINSTANCE        g_hinst          = NULL;
static HWND             g_hwnd           = NULL;
static HWND             g_lbl_status     = NULL;
static HWND             g_edit_log       = NULL;
static HWND             g_next_cb_viewer = NULL;
static HICON            g_icon_conn      = NULL;
static HICON            g_icon_disc      = NULL;
static HANDLE           g_worker_thread  = NULL;
static CRITICAL_SECTION g_lock;

static volatile LONG g_running        = 1;
static int           g_force_port     = 0; /* 0 = auto COM1..COM4, else 1..4 */
static int           g_opt_clip_sync  = 1;
static int           g_opt_app_report = 1;
static int           g_applying_clip  = 0;

static int      g_connected      = 0;
static int      g_active_port    = 0;
static uint32_t g_host_caps      = 0;
static char     g_host_info[128] = { 0 };
static char     g_os_info[64]    = { 0 };

/* Outbound clipboard pending (UI -> worker). */
static char    *g_pending_clip     = NULL;
static uint32_t g_pending_clip_len = 0;
static uint32_t g_last_host_crc    = 0;
static uint32_t g_last_host_len    = 0;
static int      g_has_last_host    = 0;
static uint32_t g_next_clip_id     = 1;

/* Outbound file send queue (UI -> worker). */
static char     g_send_queue[SEND_QUEUE_MAX][MAX_PATH];
static int      g_send_head    = 0;
static int      g_send_tail    = 0;
static int      g_send_count   = 0;
static uint32_t g_next_file_id = 1;

/* Outbound active app report (UI -> worker). */
static int  g_pending_app        = 0;
static char g_pending_exe[64]    = { 0 };
static char g_pending_title[128] = { 0 };
static char g_last_exe[64]       = { 0 };
static char g_last_title[128]    = { 0 };

/* Worker RX parser + incoming clipboard + incoming inbox file. */
static gb_rx_parser_t g_rx;
static uint8_t       *g_rx_clip_buf      = NULL;
static uint32_t       g_rx_clip_cap      = 0;
static uint32_t       g_rx_clip_id       = 0;
static uint32_t       g_rx_clip_total    = 0;
static uint32_t       g_rx_clip_got      = 0;
static uint32_t       g_rx_clip_want_crc = 0;
static uint16_t       g_rx_clip_next_seq = 0;
static int            g_rx_clip_active   = 0;

static HANDLE   g_rx_file          = INVALID_HANDLE_VALUE;
static int      g_rx_file_active   = 0;
static uint32_t g_rx_file_id       = 0;
static uint32_t g_rx_file_total    = 0;
static uint32_t g_rx_file_got      = 0;
static uint32_t g_rx_file_crc      = 0;
static uint16_t g_rx_file_next_seq = 0;
static char     g_rx_file_name[GB_MAX_FILENAME + 1];
static char     g_rx_file_part[MAX_PATH];
static char     g_rx_file_final[MAX_PATH];

/* ---- Logging & UI Helpers ----------------------------------------------- */

static void
post_log(const char *msg)
{
    if (!g_hwnd || !msg)
        return;
    size_t len = s_len(msg);
    char  *cp  = (char *) mem_alloc(len + 1);
    if (!cp)
        return;
    memcpy(cp, msg, len + 1);
    if (!PostMessageA(g_hwnd, WM_APP_LOG_LINE, 0, (LPARAM) cp))
        mem_free(cp);
}

static void
append_log_ui(const char *msg)
{
    if (!g_edit_log || !msg)
        return;
    int len = GetWindowTextLengthA(g_edit_log);
    if (len > 24000) {
        SetWindowTextA(g_edit_log, "");
        len = 0;
    }
    SendMessageA(g_edit_log, EM_SETSEL, (WPARAM) len, (LPARAM) len);
    SendMessageA(g_edit_log, EM_REPLACESEL, FALSE, (LPARAM) msg);
    SendMessageA(g_edit_log, EM_REPLACESEL, FALSE, (LPARAM) "\r\n");
}

static void
update_tray_and_status(void)
{
    char tip[64];
    char lbl[192];

    EnterCriticalSection(&g_lock);
    const int conn = g_connected;
    const int port = g_active_port;
    char      hinfo[128];
    s_copy(hinfo, sizeof(hinfo), g_host_info);
    LeaveCriticalSection(&g_lock);

    if (conn) {
        wsprintfA(tip, "86Box Guest Bridge (COM%d)", port);
        wsprintfA(lbl, "Connected on COM%d (%s) - Drop files here to send to host outbox",
                  port, hinfo[0] ? hinfo : "86Box");
    } else {
        s_copy(tip, sizeof(tip), "86Box Guest Bridge (Searching...)");
        s_copy(lbl, sizeof(lbl), "Searching COM1-COM4 for 86Box Guest Bridge...");
    }

    NOTIFYICONDATAA nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_hwnd;
    nid.uID              = 1;
    nid.uFlags           = NIF_ICON | NIF_TIP;
    nid.hIcon            = conn ? g_icon_conn : g_icon_disc;
    s_copy(nid.szTip, sizeof(nid.szTip), tip);
    Shell_NotifyIconA(NIM_MODIFY, &nid);

    if (g_lbl_status)
        SetWindowTextA(g_lbl_status, lbl);
}

/* Create a crisp 16x16 tray icon programmatically (no .rc compiler required). */
static HICON
make_status_icon(int connected)
{
    uint8_t and_mask[16 * 4];
    uint8_t xor_bits[16 * 16 * 4];
    memset(and_mask, 0, sizeof(and_mask));

    const uint8_t bg_r = connected ? 0x1e : 0x6b;
    const uint8_t bg_g = connected ? 0x9e : 0x72;
    const uint8_t bg_b = connected ? 0x52 : 0x80;
    const uint8_t br_r = connected ? 0x0f : 0x37;
    const uint8_t br_g = connected ? 0x5c : 0x41;
    const uint8_t br_b = connected ? 0x2e : 0x51;

    /* Simple 16x16 rounded square with white up/down bridge arrows. */
    static const uint16_t glyph[16] = {
        0x0000, 0x0000, 0x0000, 0x0800,
        0x1c00, 0x3e00, 0x0820, 0x0820,
        0x0820, 0x0820, 0x007c, 0x0038,
        0x0010, 0x0000, 0x0000, 0x0000
    };

    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            const int     inv_y = 15 - y;
            uint8_t      *px    = &xor_bits[(inv_y * 16 + x) * 4];
            const int     corner = ((x == 0 || x == 15) && (y == 0 || y == 15));
            const int     border = (x == 0 || x == 15 || y == 0 || y == 15);
            const int     fg     = (glyph[y] & (1u << (15 - x))) != 0;

            if (corner) {
                and_mask[inv_y * 4 + (x >> 3)] |= (uint8_t) (0x80u >> (x & 7));
                px[0] = px[1] = px[2] = px[3] = 0;
            } else if (fg) {
                px[0] = 0xff;
                px[1] = 0xff;
                px[2] = 0xff;
                px[3] = 0xff;
            } else if (border) {
                px[0] = br_b;
                px[1] = br_g;
                px[2] = br_r;
                px[3] = 0xff;
            } else {
                px[0] = bg_b;
                px[1] = bg_g;
                px[2] = bg_r;
                px[3] = 0xff;
            }
        }
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = 16;
    bmi.bmiHeader.biHeight      = 16;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC     hdc   = GetDC(NULL);
    void   *bits  = NULL;
    HBITMAP hCol  = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (hCol && bits)
        memcpy(bits, xor_bits, sizeof(xor_bits));
    HBITMAP hMask = CreateBitmap(16, 16, 1, 1, and_mask);
    ReleaseDC(NULL, hdc);

    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    ii.fIcon    = TRUE;
    ii.hbmColor = hCol;
    ii.hbmMask  = hMask;
    HICON hi    = CreateIconIndirect(&ii);

    if (hCol)
        DeleteObject(hCol);
    if (hMask)
        DeleteObject(hMask);
    return hi ? hi : LoadIconA(NULL, IDI_APPLICATION);
}

/* ---- UTF-8 <-> ANSI Conversion (Win95/98/2000/XP safe) ------------------ */

static char *
ansi_to_utf8(const char *ansi, size_t *out_len)
{
    if (!ansi)
        return NULL;
    int wlen = MultiByteToWideChar(CP_ACP, 0, ansi, -1, NULL, 0);
    if (wlen <= 0)
        return NULL;
    WCHAR *wbuf = (WCHAR *) mem_alloc((size_t) wlen * sizeof(WCHAR));
    if (!wbuf)
        return NULL;
    MultiByteToWideChar(CP_ACP, 0, ansi, -1, wbuf, wlen);

    int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (ulen <= 0) {
        /* Fallback for bare Win95 without CP_UTF8: pass ASCII/ANSI bytes directly. */
        mem_free(wbuf);
        size_t alen = s_len(ansi);
        char  *cp   = (char *) mem_alloc(alen + 1);
        if (!cp)
            return NULL;
        memcpy(cp, ansi, alen + 1);
        if (out_len)
            *out_len = alen;
        return cp;
    }

    char *ubuf = (char *) mem_alloc((size_t) ulen);
    if (ubuf) {
        WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, ubuf, ulen, NULL, NULL);
        if (out_len)
            *out_len = (ulen > 0) ? (size_t) (ulen - 1) : 0;
    }
    mem_free(wbuf);
    return ubuf;
}

static char *
utf8_to_ansi(const char *utf8, size_t len)
{
    if (!utf8)
        return NULL;
    if (len == 0) {
        char *empty = (char *) mem_alloc(1);
        return empty;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int) len, NULL, 0);
    if (wlen <= 0) {
        char *cp = (char *) mem_alloc(len + 1);
        if (cp) {
            memcpy(cp, utf8, len);
            cp[len] = '\0';
        }
        return cp;
    }

    WCHAR *wbuf = (WCHAR *) mem_alloc((size_t) (wlen + 1) * sizeof(WCHAR));
    if (!wbuf)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, (int) len, wbuf, wlen);
    wbuf[wlen] = 0;

    int alen = WideCharToMultiByte(CP_ACP, 0, wbuf, wlen, NULL, 0, NULL, NULL);
    if (alen <= 0) {
        mem_free(wbuf);
        char *cp = (char *) mem_alloc(len + 1);
        if (cp) {
            memcpy(cp, utf8, len);
            cp[len] = '\0';
        }
        return cp;
    }

    char *abuf = (char *) mem_alloc((size_t) alen + 1);
    if (abuf) {
        WideCharToMultiByte(CP_ACP, 0, wbuf, wlen, abuf, alen, NULL, NULL);
        abuf[alen] = '\0';
    }
    mem_free(wbuf);
    return abuf;
}

/* ---- OS Detection ------------------------------------------------------- */

static void
detect_os_info(char *out, size_t cap)
{
    OSVERSIONINFOA ov;
    memset(&ov, 0, sizeof(ov));
    ov.dwOSVersionInfoSize = sizeof(ov);
    if (!GetVersionExA(&ov)) {
        s_copy(out, cap, "Windows");
        return;
    }
    if (ov.dwPlatformId == VER_PLATFORM_WIN32_WINDOWS) {
        if ((ov.dwMajorVersion == 4) && (ov.dwMinorVersion == 0))
            s_copy(out, cap, "Windows 95");
        else if ((ov.dwMajorVersion == 4) && (ov.dwMinorVersion == 10))
            s_copy(out, cap, (ov.dwBuildNumber >= 2222) ? "Windows 98 SE" : "Windows 98");
        else if ((ov.dwMajorVersion == 4) && (ov.dwMinorVersion == 90))
            s_copy(out, cap, "Windows Me");
        else
            s_copy(out, cap, "Windows 9x");
    } else if (ov.dwPlatformId == VER_PLATFORM_WIN32_NT) {
        if ((ov.dwMajorVersion == 5) && (ov.dwMinorVersion == 0))
            s_copy(out, cap, "Windows 2000");
        else if ((ov.dwMajorVersion == 5) && (ov.dwMinorVersion == 1))
            s_copy(out, cap, "Windows XP");
        else if ((ov.dwMajorVersion == 5) && (ov.dwMinorVersion == 2))
            s_copy(out, cap, "Windows Server 2003");
        else if (ov.dwMajorVersion == 4)
            s_copy(out, cap, "Windows NT 4.0");
        else
            wsprintfA(out, "Windows NT %lu.%lu", ov.dwMajorVersion, ov.dwMinorVersion);
    } else {
        s_copy(out, cap, "Windows");
    }
}

/* ---- Serial COM Helpers ------------------------------------------------- */

static HANDLE
open_com_port(int port_num)
{
    char path[32];
    wsprintfA(path, "\\\\.\\COM%d", port_num);

    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    SetupComm(h, 8192, 8192);

    DCB dcb;
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }

    dcb.BaudRate        = CBR_115200;
    dcb.ByteSize        = 8;
    dcb.Parity          = NOPARITY;
    dcb.StopBits        = ONESTOPBIT;
    dcb.fBinary         = TRUE;
    dcb.fParity         = FALSE;
    dcb.fOutxCtsFlow    = FALSE;
    dcb.fOutxDsrFlow    = FALSE;
    dcb.fDtrControl     = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX           = FALSE;
    dcb.fInX            = FALSE;
    dcb.fNull           = FALSE;
    dcb.fRtsControl     = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError   = FALSE;

    if (!SetCommState(h, &dcb)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }

    COMMTIMEOUTS ct;
    memset(&ct, 0, sizeof(ct));
    ct.ReadIntervalTimeout         = 15;
    ct.ReadTotalTimeoutMultiplier  = 0;
    ct.ReadTotalTimeoutConstant    = 25;
    ct.WriteTotalTimeoutMultiplier = 1;
    ct.WriteTotalTimeoutConstant   = 2000;
    SetCommTimeouts(h, &ct);

    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);
    return h;
}

static int
com_write_all(HANDLE h, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while ((off < len) && g_running) {
        DWORD written = 0;
        if (!WriteFile(h, buf + off, (DWORD) (len - off), &written, NULL))
            return 0;
        if (written == 0)
            return 0;
        off += (size_t) written;
    }
    return off == len;
}

static int
com_send_frame(HANDLE h, uint8_t msg_type, uint16_t seq, const uint8_t *payload, uint16_t payload_len)
{
    uint8_t      frame[GB_MAX_FRAME];
    const size_t n = gb_frame_encode(frame, msg_type, seq, payload, payload_len);
    if (!n)
        return 0;
    return com_write_all(h, frame, n);
}

static void
com_send_file_ack(HANDLE h, uint32_t file_id, uint16_t ack_seq, uint8_t status)
{
    uint8_t p[8];
    gb_put_u32(&p[0], file_id);
    gb_put_u16(&p[4], ack_seq);
    p[6] = status;
    p[7] = 0;
    com_send_frame(h, GB_MSG_FILE_ACK, ack_seq, p, 8);
}

/* ---- Guest Filename Sanitizer (Host -> Guest Inbox) --------------------- */

static int
sanitize_inbox_name(const char *in, size_t in_len, char *out, size_t out_sz)
{
    if (!in || !in_len || !out || (out_sz < 4))
        return 0;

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
    while ((w > 0) && ((out[w - 1] == ' ') || (out[w - 1] == '.')))
        w--;
    out[w] = '\0';

    if ((w == 0) || !s_cmp(out, ".") || !s_cmp(out, ".."))
        return 0;
    return 1;
}

static void
rx_file_abort(void)
{
    if (g_rx_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_rx_file);
        g_rx_file = INVALID_HANDLE_VALUE;
    }
    if (g_rx_file_part[0]) {
        DeleteFileA(g_rx_file_part);
        g_rx_file_part[0] = '\0';
    }
    g_rx_file_active = 0;
}

/* ---- Incoming Frame Dispatch (Host -> Guest) ---------------------------- */

typedef struct ack_wait_t {
    int      waiting;
    uint32_t file_id;
    uint16_t want_seq;
    int      got;
    uint8_t  status;
} ack_wait_t;

static void
deliver_clip_to_ui(const uint8_t *utf8, uint32_t len, uint32_t crc)
{
    EnterCriticalSection(&g_lock);
    g_last_host_crc = crc;
    g_last_host_len = len;
    g_has_last_host = 1;
    LeaveCriticalSection(&g_lock);

    char *ansi = utf8_to_ansi((const char *) utf8, (size_t) len);
    if (!ansi)
        return;
    if (!PostMessageA(g_hwnd, WM_APP_SET_CLIP, (WPARAM) len, (LPARAM) ansi))
        mem_free(ansi);
}

static void
handle_host_frame(HANDLE h, uint8_t msg_type, uint16_t seq,
                  const uint8_t *payload, uint16_t len,
                  ack_wait_t *ack_wait, int *got_pong)
{
    switch (msg_type) {
        case GB_MSG_PING:
            com_send_frame(h, GB_MSG_PONG, seq, payload, len);
            break;

        case GB_MSG_PONG:
            if (got_pong)
                *got_pong = 1;
            break;

        case GB_MSG_FILE_ACK:
            if (ack_wait && ack_wait->waiting && (len >= 7)) {
                const uint32_t fid     = gb_get_u32(&payload[0]);
                const uint16_t ack_seq = gb_get_u16(&payload[4]);
                const uint8_t  status  = payload[6];
                if ((fid == ack_wait->file_id) && ((ack_seq == ack_wait->want_seq) || (status != GB_STATUS_OK))) {
                    ack_wait->got    = 1;
                    ack_wait->status = status;
                }
            }
            break;

        case GB_MSG_CLIP_TEXT:
            if (g_opt_clip_sync && (len >= 4)) {
                const uint32_t tlen = (uint32_t) (len - 4u);
                const uint32_t crc  = gb_crc32(&payload[4], tlen);
                deliver_clip_to_ui(&payload[4], tlen, crc);
            }
            break;

        case GB_MSG_CLIP_BEGIN:
            if (g_opt_clip_sync && (len >= 12)) {
                const uint32_t cid   = gb_get_u32(&payload[0]);
                const uint32_t total = gb_get_u32(&payload[4]);
                const uint32_t crc   = gb_get_u32(&payload[8]);
                if (total <= GB_MAX_CLIP_BYTES) {
                    if (total + 1u > g_rx_clip_cap) {
                        uint8_t *nb = (uint8_t *) mem_realloc(g_rx_clip_buf, total + 1u);
                        if (!nb) {
                            g_rx_clip_active = 0;
                            break;
                        }
                        g_rx_clip_buf = nb;
                        g_rx_clip_cap = total + 1u;
                    }
                    g_rx_clip_id       = cid;
                    g_rx_clip_total    = total;
                    g_rx_clip_got      = 0;
                    g_rx_clip_want_crc = crc;
                    g_rx_clip_next_seq = 0;
                    g_rx_clip_active   = 1;
                }
            }
            break;

        case GB_MSG_CLIP_DATA:
            if (g_rx_clip_active && (len >= 4)) {
                const uint32_t cid  = gb_get_u32(&payload[0]);
                const uint32_t dlen = (uint32_t) (len - 4u);
                if ((cid == g_rx_clip_id) && (seq == g_rx_clip_next_seq)
                    && (g_rx_clip_got + dlen <= g_rx_clip_total)) {
                    memcpy(g_rx_clip_buf + g_rx_clip_got, &payload[4], dlen);
                    g_rx_clip_got += dlen;
                    g_rx_clip_next_seq++;
                } else {
                    g_rx_clip_active = 0;
                }
            }
            break;

        case GB_MSG_CLIP_END:
            if (g_rx_clip_active && (len >= 8)) {
                const uint32_t cid = gb_get_u32(&payload[0]);
                const uint32_t crc = gb_get_u32(&payload[4]);
                if ((cid == g_rx_clip_id) && (g_rx_clip_got == g_rx_clip_total)) {
                    const uint32_t got_crc = gb_crc32(g_rx_clip_buf, g_rx_clip_got);
                    if ((got_crc == crc) && (got_crc == g_rx_clip_want_crc)) {
                        g_rx_clip_buf[g_rx_clip_got] = 0;
                        deliver_clip_to_ui(g_rx_clip_buf, g_rx_clip_got, got_crc);
                    }
                }
                g_rx_clip_active = 0;
            }
            break;

        case GB_MSG_FILE_BEGIN:
            if (len < 9)
                break;
            {
                const uint32_t fid   = gb_get_u32(&payload[0]);
                const uint32_t total = gb_get_u32(&payload[4]);
                if (total > GB_MAX_FILE_BYTES) {
                    com_send_file_ack(h, fid, 0, GB_STATUS_TOO_LARGE);
                    break;
                }

                char *ansi_name = utf8_to_ansi((const char *) &payload[8], (size_t) (len - 8u));
                char  safe[GB_MAX_FILENAME + 1];
                int   ok_name = ansi_name ? sanitize_inbox_name(ansi_name, s_len(ansi_name), safe, sizeof(safe)) : 0;
                mem_free(ansi_name);
                if (!ok_name) {
                    com_send_file_ack(h, fid, 0, GB_STATUS_BAD_NAME);
                    break;
                }

                rx_file_abort();
                CreateDirectoryA(INBOX_DIR, NULL);

                s_copy(g_rx_file_name, sizeof(g_rx_file_name), safe);
                wsprintfA(g_rx_file_final, "%s\\%s", INBOX_DIR, safe);
                wsprintfA(g_rx_file_part, "%s\\%s.part", INBOX_DIR, safe);

                g_rx_file = CreateFileA(g_rx_file_part, GENERIC_WRITE, 0, NULL,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (g_rx_file == INVALID_HANDLE_VALUE) {
                    g_rx_file_part[0] = '\0';
                    com_send_file_ack(h, fid, 0, GB_STATUS_IO_ERR);
                    break;
                }

                g_rx_file_active   = 1;
                g_rx_file_id       = fid;
                g_rx_file_total    = total;
                g_rx_file_got      = 0;
                g_rx_file_crc      = 0;
                g_rx_file_next_seq = 0;
                com_send_file_ack(h, fid, 0, GB_STATUS_OK);
                break;
            }

        case GB_MSG_FILE_DATA:
            if (len < 4)
                break;
            {
                const uint32_t fid  = gb_get_u32(&payload[0]);
                const uint32_t dlen = (uint32_t) (len - 4u);
                if (!g_rx_file_active || (fid != g_rx_file_id) || (seq != g_rx_file_next_seq)) {
                    com_send_file_ack(h, fid, seq, GB_STATUS_SEQ_ERR);
                    break;
                }
                if (g_rx_file_got + dlen > g_rx_file_total) {
                    rx_file_abort();
                    com_send_file_ack(h, fid, seq, GB_STATUS_TOO_LARGE);
                    break;
                }
                DWORD wr = 0;
                if ((dlen > 0) && (!WriteFile(g_rx_file, &payload[4], dlen, &wr, NULL) || (wr != dlen))) {
                    rx_file_abort();
                    com_send_file_ack(h, fid, seq, GB_STATUS_IO_ERR);
                    break;
                }
                g_rx_file_crc = gb_crc32_update(g_rx_file_crc, &payload[4], dlen);
                g_rx_file_got += dlen;
                g_rx_file_next_seq++;
                com_send_file_ack(h, fid, seq, GB_STATUS_OK);
                break;
            }

        case GB_MSG_FILE_END:
            if (len < 8)
                break;
            {
                const uint32_t fid      = gb_get_u32(&payload[0]);
                const uint32_t want_crc = gb_get_u32(&payload[4]);
                if (!g_rx_file_active || (fid != g_rx_file_id)) {
                    com_send_file_ack(h, fid, 0xffffu, GB_STATUS_SEQ_ERR);
                    break;
                }
                if ((g_rx_file_got != g_rx_file_total) || (g_rx_file_crc != want_crc)) {
                    rx_file_abort();
                    com_send_file_ack(h, fid, 0xffffu, GB_STATUS_CRC_ERR);
                    break;
                }

                CloseHandle(g_rx_file);
                g_rx_file        = INVALID_HANDLE_VALUE;
                g_rx_file_active = 0;

                /* Win98-compatible atomic replace (MoveFileExA is NT-only). */
                DeleteFileA(g_rx_file_final);
                if (!MoveFileA(g_rx_file_part, g_rx_file_final)) {
                    DeleteFileA(g_rx_file_part);
                    g_rx_file_part[0] = '\0';
                    com_send_file_ack(h, fid, 0xffffu, GB_STATUS_IO_ERR);
                    break;
                }
                g_rx_file_part[0] = '\0';
                com_send_file_ack(h, fid, 0xffffu, GB_STATUS_OK);

                char logbuf[320];
                wsprintfA(logbuf, "Received %s (%lu bytes) -> %s",
                          g_rx_file_name, (unsigned long) g_rx_file_total, INBOX_DIR);
                post_log(logbuf);
                break;
            }

        default:
            break;
    }
}

/* Read & dispatch incoming bytes from COM port until timeout or condition met. */
static int
pump_rx(HANDLE h, ack_wait_t *ack_wait, int *got_pong, DWORD max_wait_ms)
{
    uint8_t buf[512];
    DWORD   start = GetTickCount();

    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, sizeof(buf), &got, NULL))
            return 0;
        for (DWORD i = 0; i < got; i++) {
            if (gb_rx_feed(&g_rx, buf[i])) {
                handle_host_frame(h, g_rx.msg_type, g_rx.seq,
                                  &g_rx.buf[GB_HDR_SIZE], g_rx.payload_len,
                                  ack_wait, got_pong);
            }
        }
        if (ack_wait && ack_wait->waiting && ack_wait->got)
            return 1;
        if (got_pong && *got_pong)
            return 1;
        if (max_wait_ms == 0)
            return 1;
        if ((GetTickCount() - start) >= max_wait_ms)
            return 1;
        if (!g_running)
            return 0;
    }
}

/* ---- Outbound Operations (Worker Thread) -------------------------------- */

static int
send_clipboard_to_host(HANDLE h, const char *utf8, uint32_t len)
{
    if (!utf8 || (len == 0))
        return 1;
    if (len > GB_MAX_CLIP_BYTES)
        len = GB_MAX_CLIP_BYTES;

    const uint32_t cid = g_next_clip_id++;
    if (len <= (GB_MAX_PAYLOAD - 4u)) {
        uint8_t p[GB_MAX_PAYLOAD];
        gb_put_u32(&p[0], cid);
        memcpy(&p[4], utf8, len);
        return com_send_frame(h, GB_MSG_CLIP_TEXT, 0, p, (uint16_t) (4u + len));
    }

    const uint32_t crc = gb_crc32((const uint8_t *) utf8, len);
    uint8_t        hdr[12];
    gb_put_u32(&hdr[0], cid);
    gb_put_u32(&hdr[4], len);
    gb_put_u32(&hdr[8], crc);
    if (!com_send_frame(h, GB_MSG_CLIP_BEGIN, 0, hdr, 12))
        return 0;

    uint16_t seq = 0;
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > GB_CLIP_CHUNK_BYTES)
            chunk = GB_CLIP_CHUNK_BYTES;
        uint8_t p[4 + GB_CLIP_CHUNK_BYTES];
        gb_put_u32(&p[0], cid);
        memcpy(&p[4], utf8 + off, chunk);
        if (!com_send_frame(h, GB_MSG_CLIP_DATA, seq++, p, (uint16_t) (4u + chunk)))
            return 0;
        off += chunk;
    }

    uint8_t endp[8];
    gb_put_u32(&endp[0], cid);
    gb_put_u32(&endp[4], crc);
    return com_send_frame(h, GB_MSG_CLIP_END, seq, endp, 8);
}

static int
send_file_to_host(HANDLE h, const char *full_path)
{
    HANDLE f = CreateFileA(full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        char msg[320];
        wsprintfA(msg, "Send failed: cannot open %s", full_path);
        post_log(msg);
        return 1; /* non-fatal COM error */
    }

    DWORD size_hi = 0;
    DWORD size_lo = GetFileSize(f, &size_hi);
    if ((size_lo == INVALID_FILE_SIZE) || (size_hi != 0) || (size_lo > GB_MAX_FILE_BYTES)) {
        CloseHandle(f);
        post_log("Send failed: file exceeds 64 MB limit");
        return 1;
    }

    /* Resolve true long filename (Win98 Explorer SendTo/shortcuts pass 8.3 short paths). */
    char             real_name[MAX_PATH];
    WIN32_FIND_DATAA wfd;
    HANDLE           hFind = FindFirstFileA(full_path, &wfd);
    if (hFind != INVALID_HANDLE_VALUE) {
        s_copy(real_name, sizeof(real_name), wfd.cFileName);
        FindClose(hFind);
    } else {
        const char *pbase = full_path;
        for (const char *p = full_path; *p; p++) {
            if ((*p == '\\') || (*p == '/') || (*p == ':'))
                pbase = p + 1;
        }
        s_copy(real_name, sizeof(real_name), pbase);
    }
    const char *base = real_name;

    size_t ulen      = 0;
    char  *utf8_name = ansi_to_utf8(base, &ulen);
    if (!utf8_name || (ulen == 0)) {
        mem_free(utf8_name);
        CloseHandle(f);
        return 1;
    }
    if (ulen > GB_MAX_FILENAME)
        ulen = GB_MAX_FILENAME;

    const uint32_t fid = g_next_file_id++;
    uint8_t        beg[8 + GB_MAX_FILENAME];
    gb_put_u32(&beg[0], fid);
    gb_put_u32(&beg[4], (uint32_t) size_lo);
    memcpy(&beg[8], utf8_name, ulen);
    mem_free(utf8_name);

    char logbuf[320];
    wsprintfA(logbuf, "Sending %s (%lu bytes)...", base, (unsigned long) size_lo);
    post_log(logbuf);

    if (!com_send_frame(h, GB_MSG_FILE_BEGIN, 0, beg, (uint16_t) (8u + ulen))) {
        CloseHandle(f);
        return 0;
    }

    ack_wait_t aw;
    memset(&aw, 0, sizeof(aw));
    aw.waiting  = 1;
    aw.file_id  = fid;
    aw.want_seq = 0;
    if (!pump_rx(h, &aw, NULL, 4000) || !aw.got || (aw.status != GB_STATUS_OK)) {
        CloseHandle(f);
        wsprintfA(logbuf, "Send %s rejected/timed out (status=%u)", base, aw.got ? aw.status : 255);
        post_log(logbuf);
        return aw.got ? 1 : 0;
    }

    uint32_t sent = 0;
    uint32_t crc  = 0;
    uint16_t seq  = 0;
    uint8_t  chunk_pay[4 + GB_FILE_CHUNK_BYTES];

    while (sent < size_lo) {
        DWORD want = size_lo - sent;
        if (want > GB_FILE_CHUNK_BYTES)
            want = GB_FILE_CHUNK_BYTES;
        DWORD got = 0;
        if (!ReadFile(f, &chunk_pay[4], want, &got, NULL) || (got == 0)) {
            CloseHandle(f);
            post_log("Send failed: disk read error");
            return 1;
        }
        gb_put_u32(&chunk_pay[0], fid);
        crc = gb_crc32_update(crc, &chunk_pay[4], got);
        if (!com_send_frame(h, GB_MSG_FILE_DATA, seq, chunk_pay, (uint16_t) (4u + got))) {
            CloseHandle(f);
            return 0;
        }

        memset(&aw, 0, sizeof(aw));
        aw.waiting  = 1;
        aw.file_id  = fid;
        aw.want_seq = seq;
        if (!pump_rx(h, &aw, NULL, 4000) || !aw.got || (aw.status != GB_STATUS_OK)) {
            CloseHandle(f);
            wsprintfA(logbuf, "Send %s aborted at chunk %u", base, (unsigned) seq);
            post_log(logbuf);
            return aw.got ? 1 : 0;
        }

        sent += (uint32_t) got;
        seq++;
    }

    CloseHandle(f);

    uint8_t endp[8];
    gb_put_u32(&endp[0], fid);
    gb_put_u32(&endp[4], crc);
    if (!com_send_frame(h, GB_MSG_FILE_END, 0xffffu, endp, 8))
        return 0;

    memset(&aw, 0, sizeof(aw));
    aw.waiting  = 1;
    aw.file_id  = fid;
    aw.want_seq = 0xffffu;
    if (!pump_rx(h, &aw, NULL, 4000) || !aw.got || (aw.status != GB_STATUS_OK)) {
        wsprintfA(logbuf, "Send %s finalize failed (status=%u)", base, aw.got ? aw.status : 255);
        post_log(logbuf);
        return aw.got ? 1 : 0;
    }

    wsprintfA(logbuf, "Sent %s (%lu bytes) -> Host Outbox OK!", base, (unsigned long) size_lo);
    post_log(logbuf);
    return 1;
}

static int
send_app_active(HANDLE h, const char *exe, const char *title)
{
    size_t elen = 0;
    size_t tlen = 0;
    char  *uexe = ansi_to_utf8(exe ? exe : "", &elen);
    char  *utit = ansi_to_utf8(title ? title : "", &tlen);

    if (elen > 60)
        elen = 60;
    if (tlen > 120)
        tlen = 120;

    uint8_t p[4 + 60 + 120];
    p[0] = 0;
    p[1] = (uint8_t) elen;
    p[2] = (uint8_t) tlen;
    p[3] = 0;
    if (uexe && elen)
        memcpy(&p[4], uexe, elen);
    if (utit && tlen)
        memcpy(&p[4 + elen], utit, tlen);

    mem_free(uexe);
    mem_free(utit);
    return com_send_frame(h, GB_MSG_APP_ACTIVE, 0, p, (uint16_t) (4u + elen + tlen));
}

/* ---- Background COM Discovery & Bridge Worker Thread -------------------- */

static int
probe_port(int port_num, HANDLE *out_h)
{
    HANDLE h = open_com_port(port_num);
    if (h == INVALID_HANDLE_VALUE)
        return 0;

    gb_rx_reset(&g_rx);

    uint8_t  hello[96];
    uint32_t caps = GB_CAP_CLIPBOARD | GB_CAP_FILE_OUTBOX | GB_CAP_FILE_INBOX | GB_CAP_APP_PRESENCE;
    size_t   olen = s_len(g_os_info);
    if (olen > (sizeof(hello) - 4u))
        olen = sizeof(hello) - 4u;
    gb_put_u32(&hello[0], caps);
    memcpy(&hello[4], g_os_info, olen);

    if (!com_send_frame(h, GB_MSG_HELLO, 1, hello, (uint16_t) (4u + olen))) {
        CloseHandle(h);
        return 0;
    }

    uint8_t buf[256];
    DWORD   start = GetTickCount();
    while (g_running && ((GetTickCount() - start) < 400)) {
        DWORD got = 0;
        if (!ReadFile(h, buf, sizeof(buf), &got, NULL))
            break;
        for (DWORD i = 0; i < got; i++) {
            if (gb_rx_feed(&g_rx, buf[i]) && (g_rx.msg_type == GB_MSG_HELLO_ACK)) {
                uint32_t hcaps = (g_rx.payload_len >= 4) ? gb_get_u32(&g_rx.buf[GB_HDR_SIZE]) : 0;
                char     hinfo[128];
                hinfo[0] = '\0';
                if (g_rx.payload_len > 4) {
                    size_t hl = (size_t) (g_rx.payload_len - 4u);
                    if (hl >= sizeof(hinfo))
                        hl = sizeof(hinfo) - 1u;
                    memcpy(hinfo, &g_rx.buf[GB_HDR_SIZE + 4u], hl);
                    hinfo[hl] = '\0';
                }
                EnterCriticalSection(&g_lock);
                g_connected   = 1;
                g_active_port = port_num;
                g_host_caps   = hcaps;
                s_copy(g_host_info, sizeof(g_host_info), hinfo);
                LeaveCriticalSection(&g_lock);
                *out_h = h;
                return 1;
            }
        }
    }

    CloseHandle(h);
    return 0;
}

static DWORD WINAPI
worker_thread_proc(LPVOID unused)
{
    (void) unused;

    while (g_running) {
        HANDLE h = INVALID_HANDLE_VALUE;
        int    p_start = g_force_port ? g_force_port : 1;
        int    p_end   = g_force_port ? g_force_port : 4;

        for (int p = p_start; (p <= p_end) && g_running; p++) {
            if (probe_port(p, &h))
                break;
        }

        if (h == INVALID_HANDLE_VALUE) {
            for (int i = 0; (i < 20) && g_running; i++)
                Sleep(100);
            continue;
        }

        PostMessageA(g_hwnd, WM_APP_STATUS_UPD, 0, 0);
        {
            char msg[160];
            wsprintfA(msg, "Connected to 86Box Guest Bridge on COM%d (%s)", g_active_port, g_host_info);
            post_log(msg);
        }

        /* Force immediate active-app report on connect. */
        EnterCriticalSection(&g_lock);
        g_last_exe[0]   = '\0';
        g_last_title[0] = '\0';
        LeaveCriticalSection(&g_lock);

        DWORD last_ping = GetTickCount();

        while (g_running) {
            /* 1. Drain any incoming host frames (clipboard / inbox file / pings). */
            if (!pump_rx(h, NULL, NULL, 0))
                break;

            /* 2. Outbound clipboard? */
            char    *clip_buf = NULL;
            uint32_t clip_len = 0;
            EnterCriticalSection(&g_lock);
            if (g_pending_clip) {
                clip_buf           = g_pending_clip;
                clip_len           = g_pending_clip_len;
                g_pending_clip     = NULL;
                g_pending_clip_len = 0;
            }
            LeaveCriticalSection(&g_lock);

            if (clip_buf) {
                const int ok = send_clipboard_to_host(h, clip_buf, clip_len);
                if (ok) {
                    char msg[128];
                    wsprintfA(msg, "Clipboard synced -> host (%lu bytes)", (unsigned long) clip_len);
                    post_log(msg);
                }
                mem_free(clip_buf);
                if (!ok)
                    break;
            }

            /* 3. Outbound file? */
            char send_path[MAX_PATH];
            send_path[0] = '\0';
            EnterCriticalSection(&g_lock);
            if (g_send_count > 0) {
                s_copy(send_path, sizeof(send_path), g_send_queue[g_send_tail]);
                g_send_tail = (g_send_tail + 1) % SEND_QUEUE_MAX;
                g_send_count--;
            }
            LeaveCriticalSection(&g_lock);

            if (send_path[0]) {
                if (!send_file_to_host(h, send_path))
                    break;
                last_ping = GetTickCount();
            }

            /* 4. Outbound active app for Discord Rich Presence? */
            int  do_app = 0;
            char exe_cp[64];
            char tit_cp[128];
            EnterCriticalSection(&g_lock);
            if (g_pending_app) {
                do_app        = 1;
                g_pending_app = 0;
                s_copy(exe_cp, sizeof(exe_cp), g_pending_exe);
                s_copy(tit_cp, sizeof(tit_cp), g_pending_title);
            }
            LeaveCriticalSection(&g_lock);

            if (do_app) {
                if (!send_app_active(h, exe_cp, tit_cp))
                    break;
            }

            /* 5. Periodic liveness ping every 15 seconds. */
            if ((GetTickCount() - last_ping) >= 15000) {
                uint8_t tok[4];
                gb_put_u32(tok, last_ping);
                if (!com_send_frame(h, GB_MSG_PING, 0, tok, 4))
                    break;
                int got_pong = 0;
                if (!pump_rx(h, NULL, &got_pong, 2500) || !got_pong) {
                    post_log("Connection lost (host ping timeout); reconnecting...");
                    break;
                }
                last_ping = GetTickCount();
            }
        }

        rx_file_abort();
        CloseHandle(h);

        EnterCriticalSection(&g_lock);
        g_connected   = 0;
        g_active_port = 0;
        LeaveCriticalSection(&g_lock);
        PostMessageA(g_hwnd, WM_APP_STATUS_UPD, 0, 0);
    }

    return 0;
}

/* ---- Queue Helpers (UI Thread -> Worker) -------------------------------- */

static void
queue_send_file(const char *path)
{
    if (!path || !path[0])
        return;
    const DWORD attr = GetFileAttributesA(path);
    if ((attr == INVALID_FILE_ATTRIBUTES) || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return;

    EnterCriticalSection(&g_lock);
    if (g_send_count < SEND_QUEUE_MAX) {
        s_copy(g_send_queue[g_send_head], MAX_PATH, path);
        g_send_head = (g_send_head + 1) % SEND_QUEUE_MAX;
        g_send_count++;
    }
    LeaveCriticalSection(&g_lock);
}

static void
capture_and_queue_clipboard(int force_send)
{
    if (!g_opt_clip_sync || g_applying_clip)
        return;
    if (!IsClipboardFormatAvailable(CF_TEXT))
        return;
    if (!OpenClipboard(g_hwnd))
        return;

    HANDLE hData = GetClipboardData(CF_TEXT);
    if (hData) {
        const char *text = (const char *) GlobalLock(hData);
        if (text && text[0]) {
            size_t ulen = 0;
            char  *utf8 = ansi_to_utf8(text, &ulen);
            if (utf8 && (ulen > 0)) {
                if (ulen > GB_MAX_CLIP_BYTES)
                    ulen = GB_MAX_CLIP_BYTES;
                const uint32_t crc = gb_crc32((const uint8_t *) utf8, ulen);

                EnterCriticalSection(&g_lock);
                int is_echo = !force_send && g_has_last_host
                              && (g_last_host_len == (uint32_t) ulen)
                              && (g_last_host_crc == crc);
                if (is_echo) {
                    g_has_last_host = 0;
                    mem_free(utf8);
                } else {
                    mem_free(g_pending_clip);
                    g_pending_clip     = utf8;
                    g_pending_clip_len = (uint32_t) ulen;
                }
                LeaveCriticalSection(&g_lock);
            } else {
                mem_free(utf8);
            }
        }
        GlobalUnlock(hData);
    }

    CloseClipboard();
}

static void
poll_foreground_app(void)
{
    if (!g_opt_app_report)
        return;

    EnterCriticalSection(&g_lock);
    const int conn = g_connected;
    LeaveCriticalSection(&g_lock);
    if (!conn)
        return;

    HWND fg = GetForegroundWindow();
    char exe[64];
    char title[128];
    exe[0]   = '\0';
    title[0] = '\0';

    if (fg) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid)
            get_process_exe_name(pid, exe, sizeof(exe));
        GetWindowTextA(fg, title, (int) sizeof(title));
    }

    EnterCriticalSection(&g_lock);
    if ((s_icmp(exe, g_last_exe) != 0) || (s_cmp(title, g_last_title) != 0)) {
        s_copy(g_last_exe, sizeof(g_last_exe), exe);
        s_copy(g_last_title, sizeof(g_last_title), title);
        s_copy(g_pending_exe, sizeof(g_pending_exe), exe);
        s_copy(g_pending_title, sizeof(g_pending_title), title);
        g_pending_app = 1;
    }
    LeaveCriticalSection(&g_lock);
}

/* ---- Explorer "Send To" & Startup Integration --------------------------- */

static int
install_sendto_shortcut(void)
{
    char sendto_dir[MAX_PATH];
    sendto_dir[0] = '\0';

    HKEY hk = NULL;
    if (RegOpenKeyExA(HKEY_CURRENT_USER,
                      "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders",
                      0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD sz   = sizeof(sendto_dir);
        RegQueryValueExA(hk, "SendTo", NULL, &type, (LPBYTE) sendto_dir, &sz);
        RegCloseKey(hk);
    }
    if (!sendto_dir[0]) {
        GetWindowsDirectoryA(sendto_dir, sizeof(sendto_dir));
        s_cat(sendto_dir, sizeof(sendto_dir), "\\SendTo");
    }

    char self_exe[MAX_PATH];
    GetModuleFileNameA(NULL, self_exe, sizeof(self_exe));

    char lnk_path[MAX_PATH];
    wsprintfA(lnk_path, "%s\\86Box Host Outbox.lnk", sendto_dir);

    int ok = 0;
    if (SUCCEEDED(CoInitialize(NULL))) {
        IShellLinkA *psl = NULL;
        if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                       &IID_IShellLinkA, (void **) &psl))) {
            IShellLinkA_SetPath(psl, self_exe);
            IShellLinkA_SetDescription(psl, "Send file directly to 86Box host outbox");

            IPersistFile *ppf = NULL;
            if (SUCCEEDED(IShellLinkA_QueryInterface(psl, &IID_IPersistFile, (void **) &ppf))) {
                WCHAR wlnk[MAX_PATH];
                if (MultiByteToWideChar(CP_ACP, 0, lnk_path, -1, wlnk, MAX_PATH) > 0) {
                    if (SUCCEEDED(IPersistFile_Save(ppf, wlnk, TRUE)))
                        ok = 1;
                }
                IPersistFile_Release(ppf);
            }
            IShellLinkA_Release(psl);
        }
        CoUninitialize();
    }

    if (ok) {
        char msg[320];
        wsprintfA(msg, "Installed Send To shortcut: %s", lnk_path);
        post_log(msg);
        MessageBoxA(g_hwnd,
                    "Installed \"86Box Host Outbox\" in your Send To menu!\r\n\r\n"
                    "Right-click any file in Explorer -> Send To -> 86Box Host Outbox.",
                    "86Box Guest Bridge", MB_OK | MB_ICONINFORMATION);
    } else {
        MessageBoxA(g_hwnd, "Could not create Send To shortcut.",
                    "86Box Guest Bridge", MB_OK | MB_ICONERROR);
    }
    return ok;
}

static int
is_autostart_enabled(void)
{
    HKEY hk = NULL;
    if (RegOpenKeyExA(HKEY_CURRENT_USER,
                      "Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_READ, &hk) != ERROR_SUCCESS)
        return 0;
    DWORD sz = 0;
    LONG  rc = RegQueryValueExA(hk, "86BoxGuest", NULL, NULL, NULL, &sz);
    RegCloseKey(hk);
    return (rc == ERROR_SUCCESS) && (sz > 1);
}

static void
toggle_autostart(void)
{
    HKEY hk = NULL;
    if (RegCreateKeyExA(HKEY_CURRENT_USER,
                        "Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, NULL, 0, KEY_WRITE | KEY_READ, NULL, &hk, NULL) != ERROR_SUCCESS)
        return;

    if (is_autostart_enabled()) {
        RegDeleteValueA(hk, "86BoxGuest");
        post_log("Disabled Start with Windows.");
    } else {
        char self_exe[MAX_PATH];
        char cmd[MAX_PATH + 16];
        GetModuleFileNameA(NULL, self_exe, sizeof(self_exe));
        wsprintfA(cmd, "\"%s\" --minimized", self_exe);
        RegSetValueExA(hk, "86BoxGuest", 0, REG_SZ, (const BYTE *) cmd, (DWORD) (s_len(cmd) + 1));
        post_log("Enabled Start with Windows.");
    }
    RegCloseKey(hk);
}

static void
prompt_send_files(void)
{
    char *buf = (char *) mem_alloc(8192);
    if (!buf)
        return;

    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = g_hwnd;
    ofn.lpstrFilter = "All Files (*.*)\0*.*\0Text & Logs (*.txt;*.log)\0*.txt;*.log\0\0";
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = 8192;
    ofn.lpstrTitle  = "Send File(s) to 86Box Host Outbox";
    ofn.Flags       = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_HIDEREADONLY;

    if (GetOpenFileNameA(&ofn)) {
        const char *p = buf;
        const size_t first_len = s_len(p);
        if (p[first_len + 1] == '\0') {
            queue_send_file(p);
        } else {
            /* Multi-select: dir\0file1\0file2\0\0 */
            const char *dir = p;
            p += first_len + 1;
            while (*p) {
                char full[MAX_PATH];
                wsprintfA(full, "%s\\%s", dir, p);
                queue_send_file(full);
                p += s_len(p) + 1;
            }
        }
    }

    mem_free(buf);
}

static void
show_tray_menu(void)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu)
        return;

    AppendMenuA(hMenu, MF_STRING, IDM_OPEN_DROP, "Open Drop Window...");
    AppendMenuA(hMenu, MF_STRING, IDM_SEND_FILE, "Send File to Host Outbox...");
    AppendMenuA(hMenu, MF_STRING, IDM_OPEN_INBOX, "Open Inbox Folder (C:\\86Box_Inbox)");
    AppendMenuA(hMenu, MF_STRING, IDM_SYNC_CLIP, "Push Guest Clipboard Now");
    AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(hMenu, MF_STRING | (g_opt_clip_sync ? MF_CHECKED : 0),
                IDM_TOGGLE_CLIP, "Two-Way Clipboard Sync");
    AppendMenuA(hMenu, MF_STRING | (g_opt_app_report ? MF_CHECKED : 0),
                IDM_TOGGLE_APP, "Report Active Game to Discord");
    AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(hMenu, MF_STRING, IDM_INSTALL_SENDTO, "Install \"Send To -> 86Box Host\"");
    AppendMenuA(hMenu, MF_STRING | (is_autostart_enabled() ? MF_CHECKED : 0),
                IDM_TOGGLE_AUTOSTART, "Start with Windows");
    AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(hMenu, MF_STRING, IDM_EXIT, "Exit 86Box Guest Bridge");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_hwnd, NULL);
    PostMessageA(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

/* ---- Main Window Procedure ---------------------------------------------- */

static LRESULT CALLBACK
wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
        case WM_CREATE:
            {
                HFONT hFont = (HFONT) GetStockObject(DEFAULT_GUI_FONT);
                g_lbl_status = CreateWindowExA(0, "STATIC", "Searching COM1-COM4 for 86Box Guest Bridge...",
                                               WS_CHILD | WS_VISIBLE, 10, 10, 400, 20,
                                               hwnd, (HMENU) IDC_STATUS_LABEL, g_hinst, NULL);
                HWND b1 = CreateWindowExA(0, "BUTTON", "Send File...",
                                          WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 10, 36, 115, 26,
                                          hwnd, (HMENU) IDC_BTN_SEND, g_hinst, NULL);
                HWND b2 = CreateWindowExA(0, "BUTTON", "Open Inbox",
                                          WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 133, 36, 115, 26,
                                          hwnd, (HMENU) IDC_BTN_INBOX, g_hinst, NULL);
                HWND b3 = CreateWindowExA(0, "BUTTON", "Push Clipboard",
                                          WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 256, 36, 125, 26,
                                          hwnd, (HMENU) IDC_BTN_CLIP, g_hinst, NULL);
                g_edit_log = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE
                                             | ES_AUTOVSCROLL | ES_READONLY,
                                             10, 70, 400, 130,
                                             hwnd, (HMENU) IDC_LOG_EDIT, g_hinst, NULL);
                SendMessageA(g_lbl_status, WM_SETFONT, (WPARAM) hFont, TRUE);
                SendMessageA(b1, WM_SETFONT, (WPARAM) hFont, TRUE);
                SendMessageA(b2, WM_SETFONT, (WPARAM) hFont, TRUE);
                SendMessageA(b3, WM_SETFONT, (WPARAM) hFont, TRUE);
                SendMessageA(g_edit_log, WM_SETFONT, (WPARAM) hFont, TRUE);

                DragAcceptFiles(hwnd, TRUE);
                g_next_cb_viewer = SetClipboardViewer(hwnd);
                SetTimer(hwnd, TIMER_APP_WATCH, 1500, NULL);
                return 0;
            }

        case WM_SIZE:
            {
                const int w = LOWORD(lp);
                const int h = HIWORD(lp);
                if (g_lbl_status && (w > 24))
                    MoveWindow(g_lbl_status, 10, 10, w - 20, 20, TRUE);
                if (g_edit_log && (w > 24) && (h > 84))
                    MoveWindow(g_edit_log, 10, 70, w - 20, h - 80, TRUE);
                return 0;
            }

        case WM_CLOSE:
            /* Minimize/hide to tray instead of exiting. */
            ShowWindow(hwnd, SW_HIDE);
            return 0;

        case WM_TRAYICON:
            if (lp == WM_RBUTTONUP) {
                show_tray_menu();
            } else if (lp == WM_LBUTTONDBLCLK) {
                ShowWindow(hwnd, SW_SHOW);
                SetForegroundWindow(hwnd);
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDM_OPEN_DROP:
                    ShowWindow(hwnd, SW_SHOW);
                    SetForegroundWindow(hwnd);
                    break;
                case IDM_SEND_FILE:
                case IDC_BTN_SEND:
                    prompt_send_files();
                    break;
                case IDM_OPEN_INBOX:
                case IDC_BTN_INBOX:
                    CreateDirectoryA(INBOX_DIR, NULL);
                    ShellExecuteA(hwnd, "open", INBOX_DIR, NULL, NULL, SW_SHOWNORMAL);
                    break;
                case IDM_SYNC_CLIP:
                case IDC_BTN_CLIP:
                    capture_and_queue_clipboard(1);
                    break;
                case IDM_TOGGLE_CLIP:
                    g_opt_clip_sync = !g_opt_clip_sync;
                    append_log_ui(g_opt_clip_sync ? "Clipboard sync ON" : "Clipboard sync OFF");
                    break;
                case IDM_TOGGLE_APP:
                    g_opt_app_report = !g_opt_app_report;
                    if (!g_opt_app_report) {
                        EnterCriticalSection(&g_lock);
                        g_pending_exe[0]   = '\0';
                        g_pending_title[0] = '\0';
                        g_pending_app      = 1;
                        LeaveCriticalSection(&g_lock);
                    }
                    append_log_ui(g_opt_app_report ? "Discord app reporting ON" : "Discord app reporting OFF");
                    break;
                case IDM_INSTALL_SENDTO:
                    install_sendto_shortcut();
                    break;
                case IDM_TOGGLE_AUTOSTART:
                    toggle_autostart();
                    break;
                case IDM_EXIT:
                    DestroyWindow(hwnd);
                    break;
                default:
                    break;
            }
            return 0;

        case WM_DROPFILES:
            {
                HDROP hDrop = (HDROP) wp;
                UINT  cnt   = DragQueryFileA(hDrop, 0xffffffffu, NULL, 0);
                for (UINT i = 0; i < cnt; i++) {
                    char path[MAX_PATH];
                    if (DragQueryFileA(hDrop, i, path, sizeof(path)))
                        queue_send_file(path);
                }
                DragFinish(hDrop);
                return 0;
            }

        case WM_COPYDATA:
            {
                const COPYDATASTRUCT *cds = (const COPYDATASTRUCT *) lp;
                if (cds && (cds->dwData == COPYDATA_SEND_FILE) && cds->lpData && (cds->cbData > 0)) {
                    char path[MAX_PATH];
                    size_t n = (cds->cbData < MAX_PATH) ? cds->cbData : (MAX_PATH - 1);
                    memcpy(path, cds->lpData, n);
                    path[n] = '\0';
                    queue_send_file(path);
                    return TRUE;
                }
                return FALSE;
            }

        case WM_CHANGECBCHAIN:
            if ((HWND) wp == g_next_cb_viewer)
                g_next_cb_viewer = (HWND) lp;
            else if (g_next_cb_viewer)
                SendMessageA(g_next_cb_viewer, msg, wp, lp);
            return 0;

        case WM_DRAWCLIPBOARD:
            capture_and_queue_clipboard(0);
            if (g_next_cb_viewer)
                SendMessageA(g_next_cb_viewer, msg, wp, lp);
            return 0;

        case WM_APP_SET_CLIP:
            {
                char  *ansi = (char *) lp;
                size_t len  = ansi ? s_len(ansi) : 0;
                if (ansi && OpenClipboard(hwnd)) {
                    g_applying_clip = 1;
                    EmptyClipboard();
                    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, len + 1);
                    if (hMem) {
                        void *dst = GlobalLock(hMem);
                        if (dst) {
                            memcpy(dst, ansi, len + 1);
                            GlobalUnlock(hMem);
                            SetClipboardData(CF_TEXT, hMem);
                        } else {
                            GlobalFree(hMem);
                        }
                    }
                    CloseClipboard();
                    g_applying_clip = 0;

                    char logbuf[128];
                    wsprintfA(logbuf, "Clipboard synced <- host (%lu bytes)", (unsigned long) wp);
                    append_log_ui(logbuf);
                }
                mem_free(ansi);
                return 0;
            }

        case WM_APP_STATUS_UPD:
            update_tray_and_status();
            return 0;

        case WM_APP_LOG_LINE:
            {
                char *txt = (char *) lp;
                if (txt) {
                    append_log_ui(txt);
                    mem_free(txt);
                }
                return 0;
            }

        case WM_TIMER:
            if (wp == TIMER_APP_WATCH)
                poll_foreground_app();
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_APP_WATCH);
            ChangeClipboardChain(hwnd, g_next_cb_viewer);
            {
                NOTIFYICONDATAA nid;
                memset(&nid, 0, sizeof(nid));
                nid.cbSize = sizeof(nid);
                nid.hWnd   = hwnd;
                nid.uID    = 1;
                Shell_NotifyIconA(NIM_DELETE, &nid);
            }
            InterlockedExchange(&g_running, 0);
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

/* ---- Minimal Command-Line Tokenizer ------------------------------------- */

static int
parse_cmdline(const char *cmd, char args[][MAX_PATH], int max_args)
{
    int argc = 0;
    const char *p = cmd;

    while (*p && (argc < max_args)) {
        while ((*p == ' ') || (*p == '\t'))
            p++;
        if (!*p)
            break;

        int in_quote = 0;
        size_t w     = 0;
        while (*p) {
            if (*p == '"') {
                in_quote = !in_quote;
                p++;
                continue;
            }
            if (!in_quote && ((*p == ' ') || (*p == '\t')))
                break;
            if (w + 1 < MAX_PATH)
                args[argc][w++] = *p;
            p++;
        }
        args[argc][w] = '\0';
        argc++;
    }
    return argc;
}

/* ---- Entry Point (-Wl,-e,_guest_entry) ---------------------------------- */

void
guest_entry(void)
{
    g_hinst = GetModuleHandleA(NULL);
    resolve_toolhelp();
    detect_os_info(g_os_info, sizeof(g_os_info));

    static char argv[16][MAX_PATH];
    int         argc       = parse_cmdline(GetCommandLineA(), argv, 16);
    int         show_win   = 0;
    int         minimized  = 0;
    char        cli_files[16][MAX_PATH];
    int         cli_nfiles = 0;

    for (int i = 1; i < argc; i++) {
        if (!s_icmp(argv[i], "--show")) {
            show_win = 1;
        } else if (!s_icmp(argv[i], "--minimized")) {
            minimized = 1;
        } else if (!s_icmp(argv[i], "--port") && (i + 1 < argc)) {
            const char *pv = argv[++i];
            if ((pv[0] == 'C' || pv[0] == 'c') && (pv[1] == 'O' || pv[1] == 'o') && (pv[2] == 'M' || pv[2] == 'm'))
                pv += 3;
            if ((pv[0] >= '1') && (pv[0] <= '4'))
                g_force_port = pv[0] - '0';
        } else if (!s_icmp(argv[i], "--send")) {
            /* Next arguments are file paths. */
        } else if (argv[i][0] != '-') {
            if (cli_nfiles < 16)
                s_copy(cli_files[cli_nfiles++], MAX_PATH, argv[i]);
        }
    }

    /* Single-instance check: if already running, forward any files via WM_COPYDATA. */
    HANDLE hMutex = CreateMutexA(NULL, TRUE, APP_MUTEX_NAME);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowA(APP_WND_CLASS, NULL);
        if (existing) {
            if (cli_nfiles > 0) {
                for (int i = 0; i < cli_nfiles; i++) {
                    COPYDATASTRUCT cds;
                    cds.dwData = COPYDATA_SEND_FILE;
                    cds.cbData = (DWORD) (s_len(cli_files[i]) + 1);
                    cds.lpData = cli_files[i];
                    SendMessageA(existing, WM_COPYDATA, 0, (LPARAM) &cds);
                }
            } else {
                ShowWindow(existing, SW_SHOW);
                SetForegroundWindow(existing);
            }
        }
        if (hMutex)
            CloseHandle(hMutex);
        ExitProcess(0);
    }

    InitializeCriticalSection(&g_lock);
    g_icon_conn = make_status_icon(1);
    g_icon_disc = make_status_icon(0);

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = g_hinst;
    wc.hIcon         = g_icon_conn;
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH) (COLOR_BTNFACE + 1);
    wc.lpszClassName = APP_WND_CLASS;
    RegisterClassA(&wc);

    g_hwnd = CreateWindowExA(WS_EX_ACCEPTFILES, APP_WND_CLASS, "86Box Guest Bridge",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME,
                             CW_USEDEFAULT, CW_USEDEFAULT, 440, 250,
                             NULL, NULL, g_hinst, NULL);

    NOTIFYICONDATAA nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_hwnd;
    nid.uID              = 1;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon            = g_icon_disc;
    s_copy(nid.szTip, sizeof(nid.szTip), "86Box Guest Bridge (Searching...)");
    Shell_NotifyIconA(NIM_ADD, &nid);

    /* Show the drop window on first interactive launch (hide when --minimized or launched with files). */
    if (show_win || (!minimized && (cli_nfiles == 0))) {
        ShowWindow(g_hwnd, SW_SHOWNORMAL);
        UpdateWindow(g_hwnd);
    }

    for (int i = 0; i < cli_nfiles; i++)
        queue_send_file(cli_files[i]);

    DWORD tid       = 0;
    g_worker_thread = CreateThread(NULL, 0, worker_thread_proc, NULL, 0, &tid);

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    InterlockedExchange(&g_running, 0);
    if (g_worker_thread) {
        WaitForSingleObject(g_worker_thread, 2500);
        CloseHandle(g_worker_thread);
    }

    mem_free(g_pending_clip);
    mem_free(g_rx_clip_buf);
    if (g_icon_conn)
        DestroyIcon(g_icon_conn);
    if (g_icon_disc)
        DestroyIcon(g_icon_disc);
    DeleteCriticalSection(&g_lock);
    if (hMutex)
        CloseHandle(hMutex);

    ExitProcess(0);
}
