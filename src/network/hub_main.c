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

    char advertise[HUB_HOST_MAX] = "";
    char status_file[512]        = "";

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

    if (!cfg.quiet) {
        const hub_nat_state_t *nat = net_hub_server_nat(srv);
        printf("============================================================\n");
        printf("86Box Virtual Hub listening on UDP %s:%u\n",
               cfg.bind_addr[0] ? cfg.bind_addr : "0.0.0.0",
               (unsigned) net_hub_server_port(srv));
        printf("  Max peers : %u\n", (unsigned) cfg.max_peers);
        printf("  Security  : %s\n", cfg.encrypt ? "ChaCha20-Poly1305 AEAD (Encrypted + Auth)" : "SHA3-256 Auth-only (for Tailscale/VPN)");
        printf("  DHCP      : %s\n", cfg.dhcp_enabled ? "192.168.86.10-50/24 (Private LAN, MTU 1200)" : "Disabled");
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
    while (!g_stop && !net_hub_server_should_stop(srv)) {
        net_hub_server_poll(srv, 50);
        int cur_rly = net_hub_server_relay_registered(srv);
        if (status_file[0] && cur_rly != last_rly_ready) {
            last_rly_ready = cur_rly;
            write_status_file(status_file, srv, &cfg, advertise, adv_port, invite_str);
        }
    }

    if (status_file[0])
        remove(status_file);
    net_hub_server_destroy(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
