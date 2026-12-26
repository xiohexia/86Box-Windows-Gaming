/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Standalone 86Box-hub executable (headless Layer-2 virtual
 *          Ethernet hub for remote multiplayer over Tailscale/WireGuard/UDP).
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
#    include <iphlpapi.h>
#else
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
print_usage(const char *prog)
{
    printf("86Box Virtual Layer-2 Ethernet Hub (v%u)\n"
           "Usage: %s [options]\n"
           "  --port <1-65535>     UDP listen port (default: %u)\n"
           "  --bind <ip>          Local bind IP (default: 0.0.0.0)\n"
           "  --advertise <host>   Host/IP embedded in invite string (default: auto Tailscale/LAN)\n"
           "  --max-peers <1-8>    Maximum simultaneous peers (default: %u)\n"
           "  --secret <key>       Room key (default: randomly generated)\n"
           "  --admin-key <key>    Admin key for Lock/Kick/Shutdown commands\n"
           "  --encrypt            Enable ChaCha20-Poly1305 AEAD payload encryption\n"
           "  --no-dhcp            Disable built-in private-LAN Virtual DHCP server\n"
           "  --quiet              Suppress join/leave log lines\n"
           "  --help               Show this help\n",
           HUB_PROTO_VERSION, prog, HUB_DEFAULT_PORT, HUB_MAX_PEERS);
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

    hub_server_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port         = (uint16_t) HUB_DEFAULT_PORT;
    cfg.max_peers    = (uint8_t) HUB_MAX_PEERS;
    cfg.dhcp_enabled = 1;

    char advertise[HUB_HOST_MAX] = "";

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--help") == 0) || (strcmp(argv[i], "-h") == 0)) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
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
    if (advertise[0] == '\0')
        detect_default_advertise_ip(advertise, sizeof(advertise));

    char              errbuf[256] = "";
    net_hub_server_t *srv         = net_hub_server_create(&cfg, errbuf, sizeof(errbuf));
    if (!srv) {
        fprintf(stderr, "[hub] Failed to start: %s\n", errbuf);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (!cfg.quiet) {
        hub_invite_t inv;
        memset(&inv, 0, sizeof(inv));
        snprintf(inv.host, sizeof(inv.host), "%s", advertise);
        inv.port  = net_hub_server_port(srv);
        inv.flags = (uint8_t) ((cfg.encrypt ? HUB_FLAG_ENCRYPT : 0u) | (cfg.dhcp_enabled ? HUB_FLAG_DHCP : 0u));
        snprintf(inv.key, sizeof(inv.key), "%s", cfg.room_key);

        char invite_str[512] = "";
        net_hub_invite_encode(&inv, invite_str, sizeof(invite_str));

        printf("============================================================\n");
        printf("86Box Virtual Hub listening on UDP %s:%u\n",
               cfg.bind_addr[0] ? cfg.bind_addr : "0.0.0.0",
               (unsigned) net_hub_server_port(srv));
        printf("  Max peers : %u\n", (unsigned) cfg.max_peers);
        printf("  Security  : %s\n", cfg.encrypt ? "ChaCha20-Poly1305 AEAD (Encrypted + Auth)" : "SHA3-256 Auth-only (for Tailscale/VPN)");
        printf("  DHCP      : %s\n", cfg.dhcp_enabled ? "192.168.86.10-50/24 (Private LAN, MTU 1200)" : "Disabled");
        printf("  Room key  : %s\n", cfg.room_key);
        printf("  Invite    : %s\n", invite_str);
        printf("============================================================\n");
        fflush(stdout);
    }

    while (!g_stop && !net_hub_server_should_stop(srv))
        net_hub_server_poll(srv, 50);

    net_hub_server_destroy(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
