/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Standalone 86Box-hub executable:
 *          - Default mode: Layer-2 virtual Ethernet hub with optional
 *            UPnP/NAT-PMP + STUN auto-NAT and UDP hole-punching /
 *            zero-knowledge encrypted relay support.
 *          - --relay mode: Stateless zero-knowledge Rendezvous + Relay
 *            server listening on both UDP and HTTP/WebSocket (ready for
 *            Docker + Tailscale Funnel TLS termination).
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <windows.h>
#    include <shellapi.h>
#    include <iphlpapi.h>
#else
#    include <errno.h>
#    include <unistd.h>
#    include <arpa/inet.h>
#    include <ifaddrs.h>
#    include <net/if.h>
#    include <netinet/in.h>
#endif

#include <86box/net_hub.h>

static volatile sig_atomic_t g_stop = 0;

static void
on_signal(int sig)
{
    (void) sig;
    g_stop = 1;
}

#ifdef _WIN32
#    define WM_HUB_TRAY_ICON   (WM_APP + 1)
#    define WM_HUB_TRAY_UPDATE (WM_APP + 2)
#    define WM_HUB_TRAY_QUIT   (WM_APP + 3)

#    define ID_TRAY_HEADER     1001
#    define ID_TRAY_STATUS     1002
#    define ID_TRAY_COPY_INV   1003
#    define ID_TRAY_KEEP       1004
#    define ID_TRAY_EXIT       1005

static CRITICAL_SECTION g_tray_cs;
static int              g_tray_cs_init        = 0;
static volatile HWND    g_tray_hwnd           = NULL;
static HANDLE           g_tray_thread         = NULL;
static HANDLE           g_tray_ready_evt      = NULL;
static UINT             g_msg_taskbar_created = 0;
static NOTIFYICONDATAW  g_tray_nid;
static int              g_tray_nid_added      = 0;
static HICON            g_tray_icon           = NULL;
static volatile LONG    g_keep_after_owner    = 0;
static int              g_has_owner_pid       = 0;

static uint16_t         g_tray_port           = 0;
static uint8_t          g_tray_max_peers      = 0;
static int              g_tray_peers          = 0;
static char             g_tray_invite[640]    = "";
static char             g_tray_status[160]    = "";

static void
hub_tray_build_tip(wchar_t *out, size_t out_chars)
{
    uint16_t port;
    uint8_t  max_p;
    int      peers;
    char     st[160];

    EnterCriticalSection(&g_tray_cs);
    port  = g_tray_port;
    max_p = g_tray_max_peers;
    peers = g_tray_peers;
    snprintf(st, sizeof(st), "%s", g_tray_status);
    LeaveCriticalSection(&g_tray_cs);

    if (st[0] != '\0')
        _snwprintf(out, out_chars, L"86Box Virtual Hub (:%u) \x2014 %d/%u peers\n%hs",
                   (unsigned) port, peers, (unsigned) max_p, st);
    else
        _snwprintf(out, out_chars, L"86Box Virtual Hub (:%u) \x2014 %d/%u peers",
                   (unsigned) port, peers, (unsigned) max_p);
    out[out_chars - 1] = L'\0';
}

static void
hub_tray_add_icon(HWND hwnd)
{
    memset(&g_tray_nid, 0, sizeof(g_tray_nid));
    g_tray_nid.cbSize           = sizeof(g_tray_nid);
    g_tray_nid.hWnd             = hwnd;
    g_tray_nid.uID              = 1;
    g_tray_nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_tray_nid.uCallbackMessage = WM_HUB_TRAY_ICON;
    g_tray_nid.hIcon            = g_tray_icon;
    hub_tray_build_tip(g_tray_nid.szTip, sizeof(g_tray_nid.szTip) / sizeof(g_tray_nid.szTip[0]));
    if (Shell_NotifyIconW(NIM_ADD, &g_tray_nid))
        g_tray_nid_added = 1;
}

static void
hub_tray_update_tip(void)
{
    if (!g_tray_nid_added)
        return;
    g_tray_nid.uFlags = NIF_TIP;
    hub_tray_build_tip(g_tray_nid.szTip, sizeof(g_tray_nid.szTip) / sizeof(g_tray_nid.szTip[0]));
    Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid);
}

static void
hub_tray_show_balloon(const wchar_t *title, const wchar_t *body)
{
    if (!g_tray_nid_added)
        return;
    g_tray_nid.uFlags      = NIF_INFO;
    g_tray_nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    _snwprintf(g_tray_nid.szInfoTitle, sizeof(g_tray_nid.szInfoTitle) / sizeof(g_tray_nid.szInfoTitle[0]), L"%ls", title);
    g_tray_nid.szInfoTitle[(sizeof(g_tray_nid.szInfoTitle) / sizeof(g_tray_nid.szInfoTitle[0])) - 1] = L'\0';
    _snwprintf(g_tray_nid.szInfo, sizeof(g_tray_nid.szInfo) / sizeof(g_tray_nid.szInfo[0]), L"%ls", body);
    g_tray_nid.szInfo[(sizeof(g_tray_nid.szInfo) / sizeof(g_tray_nid.szInfo[0])) - 1] = L'\0';
    Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid);
}

static void
hub_tray_copy_invite(HWND hwnd)
{
    char inv[640];
    EnterCriticalSection(&g_tray_cs);
    snprintf(inv, sizeof(inv), "%s", g_tray_invite);
    LeaveCriticalSection(&g_tray_cs);

    if (inv[0] == '\0')
        return;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, inv, -1, NULL, 0);
    if (wlen <= 0)
        return;

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (size_t) wlen * sizeof(WCHAR));
    if (!hMem)
        return;

    WCHAR *dst = (WCHAR *) GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, inv, -1, dst, wlen);
    GlobalUnlock(hMem);

    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, hMem))
            GlobalFree(hMem);
        CloseClipboard();
        hub_tray_show_balloon(L"86Box Virtual Hub", L"Keyed invite copied to clipboard.");
    } else {
        GlobalFree(hMem);
    }
}

static void
hub_tray_show_menu(HWND hwnd)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu)
        return;

    uint16_t port;
    uint8_t  max_p;
    int      peers;
    char     st[160];
    int      has_inv;

    EnterCriticalSection(&g_tray_cs);
    port    = g_tray_port;
    max_p   = g_tray_max_peers;
    peers   = g_tray_peers;
    has_inv = (g_tray_invite[0] != '\0');
    snprintf(st, sizeof(st), "%s", g_tray_status);
    LeaveCriticalSection(&g_tray_cs);

    wchar_t hdr[128];
    _snwprintf(hdr, 128, L"86Box Virtual Hub \x2014 UDP :%u (%d/%u peers)",
               (unsigned) port, peers, (unsigned) max_p);
    hdr[127] = L'\0';
    AppendMenuW(hMenu, MF_STRING | MF_DISABLED | MF_GRAYED, ID_TRAY_HEADER, hdr);

    if (st[0] != '\0') {
        wchar_t sub[192];
        _snwprintf(sub, 192, L"%hs", st);
        sub[191] = L'\0';
        AppendMenuW(hMenu, MF_STRING | MF_DISABLED | MF_GRAYED, ID_TRAY_STATUS, sub);
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING | (has_inv ? 0u : (MF_DISABLED | MF_GRAYED)),
                ID_TRAY_COPY_INV, L"Copy Keyed Invite");

    if (g_has_owner_pid) {
        UINT chk = InterlockedCompareExchange(&g_keep_after_owner, 0, 0) ? MF_CHECKED : MF_UNCHECKED;
        AppendMenuW(hMenu, MF_STRING | chk, ID_TRAY_KEEP, L"Keep Running After 86Box Closes");
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit Virtual Hub");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT) TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                     pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);

    if (cmd == ID_TRAY_COPY_INV) {
        hub_tray_copy_invite(hwnd);
    } else if (cmd == ID_TRAY_KEEP) {
        LONG cur = InterlockedCompareExchange(&g_keep_after_owner, 0, 0);
        InterlockedExchange(&g_keep_after_owner, cur ? 0 : 1);
    } else if (cmd == ID_TRAY_EXIT) {
        g_stop = 1;
        PostMessageW(hwnd, WM_HUB_TRAY_QUIT, 0, 0);
    }
}

static LRESULT CALLBACK
hub_tray_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (g_msg_taskbar_created && msg == g_msg_taskbar_created) {
        g_tray_nid_added = 0;
        hub_tray_add_icon(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_HUB_TRAY_ICON:
            if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP || lParam == WM_CONTEXTMENU)
                hub_tray_show_menu(hwnd);
            return 0;

        case WM_HUB_TRAY_UPDATE:
            hub_tray_update_tip();
            return 0;

        case WM_CLOSE:
            g_stop = 1;
            /* fall through */
        case WM_HUB_TRAY_QUIT:
            if (g_tray_nid_added) {
                Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
                g_tray_nid_added = 0;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wParam) {
                g_stop = 1;
                if (g_tray_nid_added) {
                    Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
                    g_tray_nid_added = 0;
                }
            }
            return 0;

        case WM_DESTROY:
            if (g_tray_nid_added) {
                Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
                g_tray_nid_added = 0;
            }
            g_tray_hwnd = NULL;
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static DWORD WINAPI
hub_tray_thread_fn(LPVOID param)
{
    (void) param;
    HINSTANCE hInst = GetModuleHandleW(NULL);

    g_msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = hub_tray_wndproc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"86BoxVirtualHubTrayWnd";
    RegisterClassExW(&wc);

    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    g_tray_icon = (HICON) LoadImageW(hInst, MAKEINTRESOURCEW(10), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    if (!g_tray_icon)
        g_tray_icon = LoadIconW(NULL, MAKEINTRESOURCEW(32512)); /* IDI_APPLICATION */

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"86Box Virtual Hub",
                                WS_OVERLAPPED, 0, 0, 0, 0,
                                NULL, NULL, hInst, NULL);
    g_tray_hwnd = hwnd;
    if (hwnd)
        hub_tray_add_icon(hwnd);

    if (g_tray_ready_evt)
        SetEvent(g_tray_ready_evt);

    if (hwnd) {
        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (g_tray_icon) {
        DestroyIcon(g_tray_icon);
        g_tray_icon = NULL;
    }
    UnregisterClassW(wc.lpszClassName, hInst);
    return 0;
}

static void
hub_tray_start(uint16_t port, uint8_t max_peers, const char *invite_str,
               const char *status_line, int has_owner_pid)
{
    InitializeCriticalSection(&g_tray_cs);
    g_tray_cs_init   = 1;
    g_has_owner_pid  = has_owner_pid;
    g_tray_port      = port;
    g_tray_max_peers = max_peers;
    g_tray_peers     = 0;
    snprintf(g_tray_invite, sizeof(g_tray_invite), "%s", invite_str ? invite_str : "");
    snprintf(g_tray_status, sizeof(g_tray_status), "%s", status_line ? status_line : "");

    g_tray_ready_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_tray_thread    = CreateThread(NULL, 0, hub_tray_thread_fn, NULL, 0, NULL);
    if (g_tray_thread && g_tray_ready_evt)
        WaitForSingleObject(g_tray_ready_evt, 2000);
    if (g_tray_ready_evt) {
        CloseHandle(g_tray_ready_evt);
        g_tray_ready_evt = NULL;
    }
}

static void
hub_tray_set_state(int peers, const char *status_line, const char *invite_str)
{
    if (!g_tray_cs_init)
        return;
    EnterCriticalSection(&g_tray_cs);
    g_tray_peers = peers;
    if (status_line)
        snprintf(g_tray_status, sizeof(g_tray_status), "%s", status_line);
    if (invite_str)
        snprintf(g_tray_invite, sizeof(g_tray_invite), "%s", invite_str);
    LeaveCriticalSection(&g_tray_cs);

    HWND hwnd = g_tray_hwnd;
    if (hwnd)
        PostMessageW(hwnd, WM_HUB_TRAY_UPDATE, 0, 0);
}

static void
hub_tray_stop(void)
{
    HWND hwnd = g_tray_hwnd;
    if (hwnd)
        PostMessageW(hwnd, WM_HUB_TRAY_QUIT, 0, 0);
    if (g_tray_thread) {
        WaitForSingleObject(g_tray_thread, 2000);
        CloseHandle(g_tray_thread);
        g_tray_thread = NULL;
    }
    if (g_tray_cs_init) {
        DeleteCriticalSection(&g_tray_cs);
        g_tray_cs_init = 0;
    }
}
#endif

static void
fmt_ipv4(uint32_t ip_host, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%u.%u.%u.%u",
             (unsigned) ((ip_host >> 24) & 0xffu),
             (unsigned) ((ip_host >> 16) & 0xffu),
             (unsigned) ((ip_host >> 8) & 0xffu),
             (unsigned) (ip_host & 0xffu));
}

static void
detect_default_advertise_ip(char *out, size_t out_sz)
{
    char lan_ip[64] = "";
    char ts_ip[64]  = "";

#ifdef _WIN32
    ULONG            sz = 16384;
    IP_ADAPTER_INFO *ai = (IP_ADAPTER_INFO *) malloc(sz);
    if (ai && GetAdaptersInfo(ai, &sz) == ERROR_BUFFER_OVERFLOW) {
        free(ai);
        ai = (IP_ADAPTER_INFO *) malloc(sz);
    }
    if (ai && GetAdaptersInfo(ai, &sz) == NO_ERROR) {
        for (IP_ADAPTER_INFO *a = ai; a; a = a->Next) {
            const char *ip = a->IpAddressList.IpAddress.String;
            if (!ip || strcmp(ip, "0.0.0.0") == 0 || strncmp(ip, "127.", 4) == 0 || strncmp(ip, "169.254.", 8) == 0)
                continue;
            struct in_addr in;
            if (inet_pton(AF_INET, ip, &in) == 1) {
                uint32_t h = ntohl(in.s_addr);
                /* Tailscale / CGNAT range 100.64.0.0/10 */
                if ((h & 0xffc00000u) == 0x64400000u) {
                    if (ts_ip[0] == '\0')
                        snprintf(ts_ip, sizeof(ts_ip), "%s", ip);
                } else if (lan_ip[0] == '\0') {
                    snprintf(lan_ip, sizeof(lan_ip), "%s", ip);
                }
            }
        }
    }
    free(ai);
#else
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *ifp = ifs; ifp; ifp = ifp->ifa_next) {
            if (!ifp->ifa_addr || ifp->ifa_addr->sa_family != AF_INET || !(ifp->ifa_flags & IFF_UP))
                continue;
            const struct sockaddr_in *sin = (const struct sockaddr_in *) ifp->ifa_addr;
            uint32_t                  h   = ntohl(sin->sin_addr.s_addr);
            if ((h >> 24) == 127u || (h >> 16) == 0xa9feu)
                continue;
            char buf[64];
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                if ((h & 0xffc00000u) == 0x64400000u) {
                    if (ts_ip[0] == '\0')
                        snprintf(ts_ip, sizeof(ts_ip), "%s", buf);
                } else if (lan_ip[0] == '\0') {
                    snprintf(lan_ip, sizeof(lan_ip), "%s", buf);
                }
            }
        }
        freeifaddrs(ifs);
    }
#endif

    if (ts_ip[0] != '\0')
        snprintf(out, out_sz, "%s", ts_ip);
    else if (lan_ip[0] != '\0')
        snprintf(out, out_sz, "%s", lan_ip);
    else
        snprintf(out, out_sz, "127.0.0.1");
}

static void
write_status_error(const char *path, const char *err)
{
    if (!path || path[0] == '\0' || !err)
        return;

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp)
        return;
    fprintf(fp, "error=%s\n", err);
    fclose(fp);
    remove(path);
    rename(tmp_path, path);
}

static void
write_status_file(const char *path, const net_hub_server_t *srv, const hub_server_cfg_t *cfg,
                  const char *advertise_host, uint16_t advertise_port, const char *invite_str)
{
    if (!path || path[0] == '\0')
        return;

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp)
        return;

    uint8_t rid[HUB_ROOM_ID_LEN];
    char    rid_hex[HUB_ROOM_ID_LEN * 2 + 1];
    net_hub_server_room_id(srv, rid);
    net_hub_room_id_to_hex(rid, rid_hex);

    const hub_nat_state_t *nat = net_hub_server_nat(srv);
    fprintf(fp, "invite=%s\n", invite_str);
    fprintf(fp, "host=%s\n", advertise_host);
    fprintf(fp, "port=%u\n", (unsigned) advertise_port);
    fprintf(fp, "room_id=%s\n", rid_hex);
    fprintf(fp, "relay=%s\n", cfg->relay_url);
    fprintf(fp, "relay_ready=%d\n", net_hub_server_relay_registered(srv));
    fprintf(fp, "nat=%s\n", (nat && nat->summary[0]) ? nat->summary : "Direct");
    fclose(fp);

    remove(path);
    rename(tmp_path, path);
}

static void
print_usage(const char *prog)
{
    printf("86Box Virtual Layer-2 Ethernet Hub & Relay (v%u)\n"
           "Hub Mode Usage: %s [options]\n"
           "  --port <1-65535>     UDP listen port (default: %u)\n"
           "  --bind <ip>          Local bind IP (default: 0.0.0.0)\n"
           "  --advertise <host>   Host/IP embedded in invite string (default: auto)\n"
           "  --max-peers <1-8>    Maximum simultaneous peers (default: %u)\n"
           "  --secret <key>       Room key (default: randomly generated)\n"
           "  --admin-key <key>    Admin key for Lock/Kick/Shutdown commands\n"
           "  --encrypt            Enable ChaCha20-Poly1305 AEAD payload encryption\n"
           "  --auto-nat           Auto-map UDP port via NAT-PMP/UPnP + STUN (forces --encrypt)\n"
           "  --relay-url <url>    Rendezvous/Relay URL (wss://..., ws://..., or udp://host:port)\n"
           "  --room-id <16hex>    Explicit 64-bit room ID for relay mode (default: random)\n"
           "  --status-file <path> Write discovered invite & NAT status for GUI integration\n"
           "  --owner-pid <pid>    Automatically shut down when owner process exits\n"
           "  --tray               Show Windows system tray icon with status & Exit menu\n"
           "  --no-dhcp            Disable built-in private-LAN Virtual DHCP server\n"
           "  --quiet              Suppress join/leave log lines\n\n"
           "Relay Server Mode Usage: %s --relay [options]\n"
           "  --relay              Run as zero-knowledge Rendezvous + Encrypted Relay server\n"
           "  --port <0-65535>     UDP relay port (default: %u, 0 to disable)\n"
           "  --ws-port <0-65535>  HTTP/WebSocket port for Tailscale Funnel (default: %u, 0 to disable)\n"
           "  --bind <ip>          Local bind IP (default: 0.0.0.0)\n"
           "  --max-rooms <1-64>   Maximum simultaneous rooms (default: 64)\n"
           "  --quiet              Suppress registration log lines\n"
           "  --help               Show this help\n",
           HUB_PROTO_VERSION, prog, HUB_DEFAULT_PORT, HUB_MAX_PEERS,
           prog, HUB_RELAY_UDP_PORT, HUB_RELAY_WS_PORT);
}

static int
run_relay_mode(int argc, char **argv)
{
    hub_relay_cfg_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.udp_port  = (uint16_t) HUB_RELAY_UDP_PORT;
    rcfg.ws_port   = (uint16_t) HUB_RELAY_WS_PORT;
    rcfg.max_rooms = 64u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--relay") == 0) {
            continue;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p >= 0 && p <= 65535)
                rcfg.udp_port = (uint16_t) p;
        } else if (strcmp(argv[i], "--ws-port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p >= 0 && p <= 65535)
                rcfg.ws_port = (uint16_t) p;
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            snprintf(rcfg.bind_addr, sizeof(rcfg.bind_addr), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--max-rooms") == 0 && i + 1 < argc) {
            int m = atoi(argv[++i]);
            if (m >= 1 && m <= 64)
                rcfg.max_rooms = (uint16_t) m;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            rcfg.quiet = 1;
        } else {
            fprintf(stderr, "Unknown relay option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    char             errbuf[256] = "";
    net_hub_relay_t *rly         = net_hub_relay_create(&rcfg, errbuf, sizeof(errbuf));
    if (!rly) {
        fprintf(stderr, "[relay] Failed to start: %s\n", errbuf);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (!rcfg.quiet) {
        printf("============================================================\n");
        printf("86Box Zero-Knowledge Rendezvous & Encrypted Relay Server\n");
        printf("  Bind      : %s\n", rcfg.bind_addr[0] ? rcfg.bind_addr : "0.0.0.0");
        if (net_hub_relay_udp_port(rly))
            printf("  UDP port  : %u (direct UDP rendezvous + relay)\n", (unsigned) net_hub_relay_udp_port(rly));
        if (net_hub_relay_ws_port(rly))
            printf("  WS  port  : %u (HTTP /health + RFC 6455 WebSocket for Tailscale Funnel)\n", (unsigned) net_hub_relay_ws_port(rly));
        printf("  Max rooms : %u (zero-knowledge: sees only room_id + AEAD ciphertext)\n", (unsigned) rcfg.max_rooms);
        printf("============================================================\n");
        fflush(stdout);
    }

    while (!g_stop)
        net_hub_relay_poll(rly, 25);

    net_hub_relay_destroy(rly);
    return 0;
}

int
main(int argc, char **argv)
{
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }
#endif

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--help") == 0) || (strcmp(argv[i], "-h") == 0)) {
            print_usage(argv[0]);
#ifdef _WIN32
            WSACleanup();
#endif
            return 0;
        }
        if (strcmp(argv[i], "--relay") == 0) {
            int rc = run_relay_mode(argc, argv);
#ifdef _WIN32
            WSACleanup();
#endif
            return rc;
        }
    }

    hub_server_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port         = (uint16_t) HUB_DEFAULT_PORT;
    cfg.max_peers    = (uint8_t) HUB_MAX_PEERS;
    cfg.dhcp_enabled = 1;

    char          advertise[HUB_HOST_MAX] = "";
    char          status_file[512]        = "";
    unsigned long owner_pid               = 0;
    int           use_tray                = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p > 0 && p <= 65535)
                cfg.port = (uint16_t) p;
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            snprintf(cfg.bind_addr, sizeof(cfg.bind_addr), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--advertise") == 0 && i + 1 < argc) {
            snprintf(advertise, sizeof(advertise), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--max-peers") == 0 && i + 1 < argc) {
            int m = atoi(argv[++i]);
            if (m >= 1 && m <= (int) HUB_MAX_PEERS)
                cfg.max_peers = (uint8_t) m;
        } else if (strcmp(argv[i], "--secret") == 0 && i + 1 < argc) {
            snprintf(cfg.room_key, sizeof(cfg.room_key), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--admin-key") == 0 && i + 1 < argc) {
            snprintf(cfg.admin_key, sizeof(cfg.admin_key), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--encrypt") == 0) {
            cfg.encrypt = 1;
        } else if (strcmp(argv[i], "--auto-nat") == 0) {
            cfg.auto_nat = 1;
            cfg.encrypt  = 1; /* Always encrypt over public internet */
        } else if (strcmp(argv[i], "--relay-url") == 0 && i + 1 < argc) {
            snprintf(cfg.relay_url, sizeof(cfg.relay_url), "%s", argv[++i]);
            if (cfg.relay_url[0] != '\0')
                cfg.encrypt = 1; /* Always encrypt over relay / internet */
        } else if (strcmp(argv[i], "--room-id") == 0 && i + 1 < argc) {
            if (net_hub_hex_to_room_id(argv[++i], cfg.room_id))
                cfg.has_room_id = 1;
        } else if (strcmp(argv[i], "--status-file") == 0 && i + 1 < argc) {
            snprintf(status_file, sizeof(status_file), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--owner-pid") == 0 && i + 1 < argc) {
            owner_pid = strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--tray") == 0) {
            use_tray = 1;
        } else if (strcmp(argv[i], "--no-dhcp") == 0) {
            cfg.dhcp_enabled = 0;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            cfg.quiet = 1;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cfg.room_key[0] == '\0')
        net_hub_generate_key(cfg.room_key, sizeof(cfg.room_key));

    char              errbuf[256] = "";
    net_hub_server_t *srv         = net_hub_server_create(&cfg, errbuf, sizeof(errbuf));
    if (!srv) {
        fprintf(stderr, "[hub] Failed to start: %s\n", errbuf);
        write_status_error(status_file, errbuf[0] ? errbuf : "Could not bind UDP port");
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* Wait briefly (up to 1.5s) for relay registration so initial invite & status file are complete */
    if (cfg.relay_url[0] != '\0') {
        for (int i = 0; i < 60 && !g_stop && !net_hub_server_relay_registered(srv); i++)
            net_hub_server_poll(srv, 25);
    }

    uint16_t adv_port = net_hub_server_port(srv);
    if (advertise[0] == '\0') {
        uint32_t pub_ip = net_hub_server_public_ip(srv);
        if (cfg.relay_url[0] != '\0') {
            /* In On-Demand relay mode, ONLY embed a real discovered WAN IP — never fall
               back to a host-only Tailscale/LAN IP that breaks non-Tailscale clients! */
            if (pub_ip != 0u) {
                fmt_ipv4(pub_ip, advertise, sizeof(advertise));
                adv_port = net_hub_server_public_port(srv);
            }
        } else if (cfg.auto_nat) {
            if (pub_ip != 0u) {
                fmt_ipv4(pub_ip, advertise, sizeof(advertise));
                adv_port = net_hub_server_public_port(srv);
            } else {
                const hub_nat_state_t *nat = net_hub_server_nat(srv);
                if (nat && nat->lan_ip != 0u)
                    fmt_ipv4(nat->lan_ip, advertise, sizeof(advertise));
                else
                    detect_default_advertise_ip(advertise, sizeof(advertise));
            }
        } else {
            detect_default_advertise_ip(advertise, sizeof(advertise));
        }
    }

    hub_invite_t inv;
    memset(&inv, 0, sizeof(inv));
    snprintf(inv.host, sizeof(inv.host), "%s", advertise);
    inv.port  = adv_port;
    inv.flags = (uint8_t) ((cfg.encrypt ? HUB_FLAG_ENCRYPT : 0u)
                           | (cfg.dhcp_enabled ? HUB_FLAG_DHCP : 0u)
                           | (cfg.relay_url[0] ? HUB_FLAG_RELAY : 0u));
    snprintf(inv.key, sizeof(inv.key), "%s", cfg.room_key);
    if (cfg.relay_url[0] != '\0') {
        snprintf(inv.relay, sizeof(inv.relay), "%s", cfg.relay_url);
        net_hub_server_room_id(srv, inv.room_id);
    }

    char invite_str[640] = "";
    net_hub_invite_encode(&inv, invite_str, sizeof(invite_str));
    write_status_file(status_file, srv, &cfg, advertise, adv_port, invite_str);

#ifdef _WIN32
    HANDLE hOwner = NULL;
    if (owner_pid > 0) {
        hOwner = OpenProcess(SYNCHRONIZE, FALSE, (DWORD) owner_pid);
        if (!hOwner && GetLastError() == ERROR_INVALID_PARAMETER)
            g_stop = 1; /* Owner process already exited before startup finished */
    }
    char tray_line[160] = "";
    if (use_tray && !g_stop) {
        const hub_nat_state_t *nat = net_hub_server_nat(srv);
        if (cfg.relay_url[0]) {
            snprintf(tray_line, sizeof(tray_line), "On-Demand (%s)",
                     net_hub_server_relay_registered(srv) ? "Relay ready" : "Relay connecting...");
        } else if (nat && nat->summary[0]) {
            snprintf(tray_line, sizeof(tray_line), "NAT: %s", nat->summary);
        } else {
            snprintf(tray_line, sizeof(tray_line), "Direct LAN / Tailscale");
        }
        hub_tray_start(net_hub_server_port(srv), cfg.max_peers, invite_str, tray_line, owner_pid > 0);
    }
#else
    (void) use_tray;
    int owner_poll_div = 0;
#endif

    if (!cfg.quiet) {
        const hub_nat_state_t *nat = net_hub_server_nat(srv);
        printf("============================================================\n");
        printf("86Box Virtual Hub listening on UDP %s:%u\n",
               cfg.bind_addr[0] ? cfg.bind_addr : "0.0.0.0",
               (unsigned) net_hub_server_port(srv));
        printf("  Max peers : %u\n", (unsigned) cfg.max_peers);
        printf("  Security  : %s\n", cfg.encrypt ? "ChaCha20-Poly1305 AEAD (Encrypted + Auth)" : "SHA3-256 Auth-only (for Tailscale/VPN)");
        printf("  DHCP      : %s\n", cfg.dhcp_enabled ? "192.168.86.10-249/24 (Private LAN, MTU 1200)" : "Disabled");
        if (nat && nat->summary[0])
            printf("  NAT       : %s\n", nat->summary);
        if (cfg.relay_url[0])
            printf("  Relay     : %s (%s)\n", cfg.relay_url,
                   net_hub_server_relay_registered(srv) ? "registered" : "connecting");
        printf("  Room key  : %s\n", cfg.room_key);
        printf("  Invite    : %s\n", invite_str);
        printf("============================================================\n");
        fflush(stdout);
    }

    int last_rly_ready = net_hub_server_relay_registered(srv);
    int last_peers     = -1;
    while (!g_stop && !net_hub_server_should_stop(srv)) {
        net_hub_server_poll(srv, 50);

#ifdef _WIN32
        if (hOwner && !InterlockedCompareExchange(&g_keep_after_owner, 0, 0)
            && WaitForSingleObject(hOwner, 0) == WAIT_OBJECT_0) {
            g_stop = 1;
            break;
        }
#else
        if (owner_pid > 0 && (++owner_poll_div >= 10)) {
            owner_poll_div = 0;
            if (kill((pid_t) owner_pid, 0) != 0 && errno == ESRCH) {
                g_stop = 1;
                break;
            }
        }
#endif

        int cur_rly   = net_hub_server_relay_registered(srv);
        int cur_peers = net_hub_server_peer_count(srv);
        if (status_file[0] && cur_rly != last_rly_ready) {
            write_status_file(status_file, srv, &cfg, advertise, adv_port, invite_str);
        }
#ifdef _WIN32
        if (use_tray && (cur_rly != last_rly_ready || cur_peers != last_peers)) {
            if (cfg.relay_url[0]) {
                snprintf(tray_line, sizeof(tray_line), "On-Demand (%s)",
                         cur_rly ? "Relay ready" : "Relay connecting...");
            }
            hub_tray_set_state(cur_peers, tray_line, NULL);
        }
#else
        (void) cur_peers;
        (void) last_peers;
#endif
        last_rly_ready = cur_rly;
        last_peers     = cur_peers;
    }

#ifdef _WIN32
    if (use_tray)
        hub_tray_stop();
    if (hOwner)
        CloseHandle(hOwner);
#endif
    if (status_file[0])
        remove(status_file);
    net_hub_server_destroy(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
