/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Standalone Virtual Layer-2 Ethernet Hub core:
 *          - Challenge-response authenticated UDP sessions (SHA3-256)
 *          - Optional ChaCha20-Poly1305 AEAD payload encryption
 *          - Learning Layer-2 switch (unicast + broadcast/multicast flood)
 *          - Built-in private-LAN Virtual DHCP (192.168.86.10-50, MTU 1200)
 *          - Duplicate-MAC conflict detection, RTT tracking, admin controls
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <windows.h>
typedef SOCKET hub_sock_t;
#    define HUB_INVALID_SOCK INVALID_SOCKET
#    define hub_close_sock(s) closesocket(s)
#else
#    include <errno.h>
#    include <poll.h>
#    include <time.h>
#    include <unistd.h>
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
typedef int hub_sock_t;
#    define HUB_INVALID_SOCK (-1)
#    define hub_close_sock(s) close(s)
#endif

#include <86box/net_hub.h>

#define HUB_PENDING_MAX      16u
#define HUB_PENDING_TTL_MS   5000ULL
#define HUB_PEER_TIMEOUT_MS  15000ULL
#define HUB_STATUS_PERIOD_MS 1000ULL
#define HUB_LEASE_POOL_START 10u
#define HUB_LEASE_POOL_COUNT 41u /* 192.168.86.10 .. 192.168.86.50 */
#define HUB_SUBNET_PREFIX    0xc0a85600u /* 192.168.86.0 */
#define HUB_SERVER_IP        0xc0a85601u /* 192.168.86.1 */

static const uint8_t hub_server_mac[6] = { 0x02, 0x86, 0x48, 0x55, 0x42, 0x01 };

typedef struct hub_pending_t {
    int                used;
    struct sockaddr_in addr;
    uint8_t            cnonce[HUB_NONCE_LEN];
    uint8_t            hnonce[HUB_NONCE_LEN];
    uint8_t            guest_mac[6];
    char               nick[HUB_NICK_MAX];
    uint64_t           created_ms;
} hub_pending_t;

typedef struct hub_peer_t {
    int                active;
    uint8_t            peer_id; /* 1..HUB_MAX_PEERS */
    uint8_t            is_admin;
    struct sockaddr_in addr;
    uint8_t            k_c2h[32];
    uint8_t            k_h2c[32];
    hub_replay_t       rx_replay;
    uint64_t           tx_seq;
    uint8_t            mac[6];
    uint8_t            extra_macs[4][6];
    uint8_t            extra_mac_cnt;
    uint32_t           dhcp_ip;
    uint16_t           rtt_ms;
    char               nick[HUB_NICK_MAX];
    uint64_t           last_seen_ms;
} hub_peer_t;

typedef struct hub_lease_t {
    int      used;
    uint8_t  mac[6];
    uint32_t ip; /* host byte order */
    uint64_t last_ms;
} hub_lease_t;

struct net_hub_server_t {
    hub_sock_t       sock;
    hub_server_cfg_t cfg;
    uint16_t         bound_port;
    uint8_t          locked;
    int              stop_requested;
    hub_pending_t    pending[HUB_PENDING_MAX];
    hub_peer_t       peers[HUB_MAX_PEERS];
    hub_lease_t      leases[HUB_LEASE_POOL_COUNT];
    uint64_t         last_status_ms;
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static uint64_t
hub_now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq = { { 0, 0 } };
    LARGE_INTEGER        now;
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t) ((now.QuadPart * 1000LL) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000ULL + (uint64_t) (ts.tv_nsec / 1000000L);
#endif
}

static inline uint16_t
rd16_be(const uint8_t *p)
{
    return (uint16_t) (((uint16_t) p[0] << 8) | (uint16_t) p[1]);
}

static inline void
wr16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) (v & 0xffu);
}

static inline uint32_t
rd32_be(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static inline void
wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) ((v >> 16) & 0xffu);
    p[2] = (uint8_t) ((v >> 8) & 0xffu);
    p[3] = (uint8_t) (v & 0xffu);
}

static inline uint16_t
rd16_le(const uint8_t *p)
{
    return (uint16_t) ((uint16_t) p[0] | ((uint16_t) p[1] << 8));
}

static inline void
wr16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) (v >> 8);
}

static inline void
wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) ((v >> 8) & 0xffu);
    p[2] = (uint8_t) ((v >> 16) & 0xffu);
    p[3] = (uint8_t) (v >> 24);
}

static int
mac_is_zero(const uint8_t mac[6])
{
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static int
sockaddr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static uint8_t
hub_current_flags(const net_hub_server_t *srv)
{
    uint8_t f = 0;
    if (srv->cfg.encrypt)
        f |= HUB_FLAG_ENCRYPT;
    if (srv->cfg.dhcp_enabled)
        f |= HUB_FLAG_DHCP;
    if (srv->locked)
        f |= HUB_FLAG_LOCKED;
    return f;
}

static void
hub_send_raw(net_hub_server_t *srv, const struct sockaddr_in *dst, const uint8_t *buf, size_t len)
{
    sendto(srv->sock, (const char *) buf, (int) len, 0,
           (const struct sockaddr *) dst, (socklen_t) sizeof(*dst));
}

static void
hub_send_reject(net_hub_server_t *srv, const struct sockaddr_in *dst, uint8_t reason)
{
    uint8_t pkt[4] = { (uint8_t) HUB_MSG_REJECT, reason, 0, 0 };
    hub_send_raw(srv, dst, pkt, sizeof(pkt));
}

static void
hub_send_sealed(net_hub_server_t *srv, hub_peer_t *peer, uint8_t msg_type,
                const uint8_t *payload, size_t payload_len)
{
    uint8_t out[HUB_MAX_PACKET];
    uint64_t seq = ++peer->tx_seq;
    int      n   = net_hub_seal_packet(peer->k_h2c, msg_type, peer->peer_id,
                                       hub_current_flags(srv), seq, srv->cfg.encrypt,
                                       payload, payload_len, out, sizeof(out));
    if (n > 0)
        hub_send_raw(srv, &peer->addr, out, (size_t) n);
}

static void
hub_broadcast_status(net_hub_server_t *srv)
{
    uint8_t active_idx[HUB_MAX_PEERS];
    uint8_t count = 0;
    for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
        if (srv->peers[i].active)
            active_idx[count++] = i;
    }

    /* Check duplicate MACs across active peers */
    uint8_t conflict[HUB_MAX_PEERS] = { 0 };
    for (uint8_t a = 0; a < count; a++) {
        const hub_peer_t *pa = &srv->peers[active_idx[a]];
        if (mac_is_zero(pa->mac))
            continue;
        for (uint8_t b = a + 1u; b < count; b++) {
            const hub_peer_t *pb = &srv->peers[active_idx[b]];
            if (memcmp(pa->mac, pb->mac, 6) == 0) {
                conflict[a] = 1;
                conflict[b] = 1;
            }
        }
    }

    /* Wire layout: [hub_flags(1), peer_count(1), max_peers(1), reserved(1), N * 40B peer entries] */
    uint8_t buf[4 + HUB_MAX_PEERS * 40];
    buf[0] = hub_current_flags(srv);
    buf[1] = count;
    buf[2] = srv->cfg.max_peers;
    buf[3] = 0;

    for (uint8_t r = 0; r < count; r++) {
        const hub_peer_t *p = &srv->peers[active_idx[r]];
        uint8_t          *e = buf + 4 + (size_t) r * 40u;
        memset(e, 0, 40u);
        e[0] = p->peer_id;
        e[1] = (uint8_t) ((p->is_admin ? HUB_PEER_ADMIN : 0u)
                          | (conflict[r] ? HUB_PEER_MAC_CONFLICT : 0u));
        wr16_le(e + 2, p->rtt_ms);
        memcpy(e + 4, p->mac, 6);
        wr32_le(e + 12, p->dhcp_ip);
        memcpy(e + 16, p->nick, HUB_NICK_MAX);
    }

    size_t total = 4u + (size_t) count * 40u;
    for (uint8_t r = 0; r < count; r++) {
        hub_peer_t *dst = &srv->peers[active_idx[r]];
        /* Mark HUB_PEER_SELF on recipient's own entry */
        uint8_t *self_flags = buf + 4 + (size_t) r * 40u + 1;
        *self_flags |= HUB_PEER_SELF;
        hub_send_sealed(srv, dst, HUB_MSG_STATUS, buf, total);
        *self_flags &= (uint8_t) ~HUB_PEER_SELF;
    }
}

/* ------------------------------------------------------------------ */
/* Built-in Private-LAN Virtual DHCP Server (RFC 2131)                 */
/* ------------------------------------------------------------------ */
static uint16_t
ip_checksum(const uint8_t *data, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
        sum += rd16_be(data + i);
    if (len & 1u)
        sum += (uint32_t) data[len - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t) (~sum & 0xffffu);
}

static uint32_t
hub_dhcp_alloc_ip(net_hub_server_t *srv, const uint8_t mac[6], uint32_t req_ip, uint64_t now_ms)
{
    /* 1. Existing lease for this MAC */
    for (uint32_t i = 0; i < HUB_LEASE_POOL_COUNT; i++) {
        if (srv->leases[i].used && memcmp(srv->leases[i].mac, mac, 6) == 0) {
            srv->leases[i].last_ms = now_ms;
            return srv->leases[i].ip;
        }
    }
    /* 2. Requested IP if in pool and free */
    if (req_ip >= (HUB_SUBNET_PREFIX + HUB_LEASE_POOL_START)
        && req_ip < (HUB_SUBNET_PREFIX + HUB_LEASE_POOL_START + HUB_LEASE_POOL_COUNT)) {
        uint32_t idx = req_ip - (HUB_SUBNET_PREFIX + HUB_LEASE_POOL_START);
        if (!srv->leases[idx].used) {
            srv->leases[idx].used    = 1;
            srv->leases[idx].ip      = req_ip;
            srv->leases[idx].last_ms = now_ms;
            memcpy(srv->leases[idx].mac, mac, 6);
            return req_ip;
        }
    }
    /* 3. First free slot */
    for (uint32_t i = 0; i < HUB_LEASE_POOL_COUNT; i++) {
        if (!srv->leases[i].used) {
            srv->leases[i].used    = 1;
            srv->leases[i].ip      = HUB_SUBNET_PREFIX + HUB_LEASE_POOL_START + i;
            srv->leases[i].last_ms = now_ms;
            memcpy(srv->leases[i].mac, mac, 6);
            return srv->leases[i].ip;
        }
    }
    /* 4. Evict oldest unused lease */
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < HUB_LEASE_POOL_COUNT; i++) {
        if (srv->leases[i].last_ms < srv->leases[oldest].last_ms)
            oldest = i;
    }
    srv->leases[oldest].used    = 1;
    srv->leases[oldest].last_ms = now_ms;
    memcpy(srv->leases[oldest].mac, mac, 6);
    return srv->leases[oldest].ip;
}

static void
hub_dhcp_release_ip(net_hub_server_t *srv, const uint8_t mac[6])
{
    for (uint32_t i = 0; i < HUB_LEASE_POOL_COUNT; i++) {
        if (srv->leases[i].used && memcmp(srv->leases[i].mac, mac, 6) == 0) {
            srv->leases[i].used = 0;
            return;
        }
    }
}

static int
hub_try_handle_dhcp(net_hub_server_t *srv, hub_peer_t *sender,
                    const uint8_t *eth, size_t eth_len, uint64_t now_ms)
{
    /* Eth(14) + IPv4(>=20) + UDP(8) + BOOTP(240) */
    if (eth_len < 14u + 20u + 8u + 240u)
        return 0;
    if (rd16_be(eth + 12) != 0x0800u)
        return 0;

    const uint8_t *ip = eth + 14;
    if ((ip[0] >> 4) != 4u)
        return 0;
    size_t ihl = (size_t) (ip[0] & 0x0fu) * 4u;
    if (ihl < 20u || eth_len < 14u + ihl + 8u + 240u)
        return 0;
    if (ip[9] != 17u) /* UDP */
        return 0;

    const uint8_t *udp   = ip + ihl;
    uint16_t       sport = rd16_be(udp + 0);
    uint16_t       dport = rd16_be(udp + 2);
    if (sport != 68u || dport != 67u)
        return 0;

    const uint8_t *bootp     = udp + 8;
    size_t         bootp_len = eth_len - (14u + ihl + 8u);
    if (bootp_len < 240u || bootp[0] != 1u || bootp[1] != 1u || bootp[2] != 6u)
        return 0;
    if (bootp[236] != 99u || bootp[237] != 130u || bootp[238] != 83u || bootp[239] != 99u)
        return 0;

    /* Parse DHCP options */
    uint8_t  msg_type = 0;
    uint32_t req_ip   = 0;
    size_t   pos      = 240u;
    while (pos < bootp_len) {
        uint8_t opt = bootp[pos++];
        if (opt == 0u)
            continue;
        if (opt == 255u)
            break;
        if (pos >= bootp_len)
            break;
        uint8_t olen = bootp[pos++];
        if (pos + olen > bootp_len)
            break;
        if (opt == 53u && olen == 1u)
            msg_type = bootp[pos];
        else if (opt == 50u && olen == 4u)
            req_ip = rd32_be(bootp + pos);
        pos += olen;
    }

    const uint8_t *chaddr = bootp + 28;
    if (msg_type == 7u) { /* DHCPRELEASE */
        hub_dhcp_release_ip(srv, chaddr);
        sender->dhcp_ip = 0;
        hub_broadcast_status(srv);
        return 1;
    }
    if (msg_type != 1u && msg_type != 3u) /* Only DISCOVER (1) & REQUEST (3) */
        return 1;

    uint32_t yiaddr = hub_dhcp_alloc_ip(srv, chaddr, req_ip, now_ms);
    uint8_t  reply_type = (msg_type == 1u) ? 2u : 5u; /* OFFER or ACK */

    uint8_t  frame[600];
    memset(frame, 0, sizeof(frame));

    uint16_t bflags    = rd16_be(bootp + 10);
    int      broadcast = !!(bflags & 0x8000u) || (rd32_be(bootp + 12) == 0u);

    /* Ethernet header (14 bytes) */
    if (broadcast)
        memset(frame + 0, 0xff, 6);
    else
        memcpy(frame + 0, chaddr, 6);
    memcpy(frame + 6, hub_server_mac, 6);
    wr16_be(frame + 12, 0x0800u);

    /* BOOTP + DHCP payload (starts at 14 + 20 + 8 = 42) */
    uint8_t *rb = frame + 42;
    rb[0]       = 2u; /* BOOTREPLY */
    rb[1]       = 1u; /* Ethernet */
    rb[2]       = 6u; /* HLEN */
    memcpy(rb + 4, bootp + 4, 4);   /* xid */
    wr16_be(rb + 10, bflags);       /* flags */
    wr32_be(rb + 16, yiaddr);       /* yiaddr */
    wr32_be(rb + 20, HUB_SERVER_IP); /* siaddr */
    memcpy(rb + 28, chaddr, 16);    /* chaddr */
    rb[236] = 99u;
    rb[237] = 130u;
    rb[238] = 83u;
    rb[239] = 99u;

    size_t o = 240u;
    /* Option 53: DHCP Message Type */
    rb[o++] = 53u; rb[o++] = 1u; rb[o++] = reply_type;
    /* Option 54: Server Identifier (192.168.86.1) */
    rb[o++] = 54u; rb[o++] = 4u; wr32_be(rb + o, HUB_SERVER_IP); o += 4u;
    /* Option 51: Lease Time (3600s) */
    rb[o++] = 51u; rb[o++] = 4u; wr32_be(rb + o, 3600u); o += 4u;
    /* Option 1: Subnet Mask (255.255.255.0) */
    rb[o++] = 1u;  rb[o++] = 4u; wr32_be(rb + o, 0xffffff00u); o += 4u;
    /* Option 26: Interface MTU (1200 for clean Tailscale/WireGuard framing) */
    rb[o++] = 26u; rb[o++] = 2u; wr16_be(rb + o, (uint16_t) HUB_DHCP_MTU); o += 2u;
    /* Intentionally NO Option 3 (Router) or Option 6 (DNS) -> isolated private LAN */
    rb[o++] = 255u;

    /* Pad BOOTP to standard 300 bytes */
    if (o < 300u)
        o = 300u;

    uint16_t udp_len = (uint16_t) (8u + o);
    uint16_t ip_len  = (uint16_t) (20u + udp_len);

    /* IPv4 header (starts at 14) */
    uint8_t *rip = frame + 14;
    rip[0]       = 0x45u;
    rip[1]       = 0u;
    wr16_be(rip + 2, ip_len);
    wr16_be(rip + 4, 0x8601u);
    wr16_be(rip + 6, 0u);
    rip[8]       = 64u;
    rip[9]       = 17u; /* UDP */
    wr32_be(rip + 12, HUB_SERVER_IP);
    wr32_be(rip + 16, broadcast ? 0xffffffffu : yiaddr);
    wr16_be(rip + 10, ip_checksum(rip, 20u));

    /* UDP header (starts at 34) */
    uint8_t *rudp = frame + 34;
    wr16_be(rudp + 0, 67u);
    wr16_be(rudp + 2, 68u);
    wr16_be(rudp + 4, udp_len);
    wr16_be(rudp + 6, 0u); /* UDP checksum optional in IPv4 */

    hub_send_sealed(srv, sender, HUB_MSG_FRAME, frame, 14u + ip_len);

    if (reply_type == 5u) { /* ACK */
        sender->dhcp_ip = yiaddr;
        if (!srv->cfg.quiet) {
            printf("[hub] DHCP ACK peer #%u (%s) -> %u.%u.%u.%u (MTU %u)\n",
                   sender->peer_id, sender->nick,
                   (yiaddr >> 24) & 0xffu, (yiaddr >> 16) & 0xffu,
                   (yiaddr >> 8) & 0xffu, yiaddr & 0xffu, HUB_DHCP_MTU);
            fflush(stdout);
        }
        hub_broadcast_status(srv);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Layer-2 MAC Learning & Frame Forwarding                             */
/* ------------------------------------------------------------------ */
static void
hub_peer_learn_mac(hub_peer_t *peer, const uint8_t mac[6])
{
    if ((mac[0] & 1u) || mac_is_zero(mac))
        return;
    if (mac_is_zero(peer->mac)) {
        memcpy(peer->mac, mac, 6);
        return;
    }
    if (memcmp(peer->mac, mac, 6) == 0)
        return;
    for (uint8_t i = 0; i < peer->extra_mac_cnt; i++) {
        if (memcmp(peer->extra_macs[i], mac, 6) == 0)
            return;
    }
    if (peer->extra_mac_cnt < 4u) {
        memcpy(peer->extra_macs[peer->extra_mac_cnt++], mac, 6);
    } else {
        memmove(peer->extra_macs[0], peer->extra_macs[1], 3 * 6);
        memcpy(peer->extra_macs[3], mac, 6);
    }
}

static int
hub_peer_has_mac(const hub_peer_t *peer, const uint8_t mac[6])
{
    if (memcmp(peer->mac, mac, 6) == 0)
        return 1;
    for (uint8_t i = 0; i < peer->extra_mac_cnt; i++) {
        if (memcmp(peer->extra_macs[i], mac, 6) == 0)
            return 1;
    }
    return 0;
}

static void
hub_forward_frame(net_hub_server_t *srv, hub_peer_t *sender,
                  const uint8_t *eth, size_t eth_len, uint64_t now_ms)
{
    if (eth_len < 14u || eth_len > HUB_MAX_ETH_FRAME)
        return;

    const uint8_t *dst_mac = eth + 0;
    const uint8_t *src_mac = eth + 6;

    hub_peer_learn_mac(sender, src_mac);

    if (srv->cfg.dhcp_enabled && hub_try_handle_dhcp(srv, sender, eth, eth_len, now_ms))
        return;

    /* Unicast lookup first; flood if broadcast/multicast or unknown destination */
    if (!(dst_mac[0] & 1u)) {
        int delivered = 0;
        for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
            hub_peer_t *p = &srv->peers[i];
            if (!p->active || p == sender)
                continue;
            if (hub_peer_has_mac(p, dst_mac)) {
                hub_send_sealed(srv, p, HUB_MSG_FRAME, eth, eth_len);
                delivered = 1;
            }
        }
        if (delivered)
            return;
    }

    for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
        hub_peer_t *p = &srv->peers[i];
        if (!p->active || p == sender)
            continue;
        hub_send_sealed(srv, p, HUB_MSG_FRAME, eth, eth_len);
    }
}

/* ------------------------------------------------------------------ */
/* Handshake & Control Message Handlers                                */
/* ------------------------------------------------------------------ */
static void
hub_handle_hello(net_hub_server_t *srv, const struct sockaddr_in *from,
                 const uint8_t *buf, size_t len, uint64_t now_ms)
{
    /* [type(1), ver(1), flags(1), res(1), cnonce(16), mac(6), nick(24)] = 50 bytes */
    if (len < 50u)
        return;
    if (buf[1] != (uint8_t) HUB_PROTO_VERSION) {
        hub_send_reject(srv, from, HUB_REJECT_BAD_VERSION);
        return;
    }

    /* Check if this endpoint is already connected (reconnect allowed even if locked/full) */
    int existing_slot = -1;
    for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
        if (srv->peers[i].active && sockaddr_eq(&srv->peers[i].addr, from)) {
            existing_slot = (int) i;
            break;
        }
    }

    if (existing_slot < 0) {
        if (srv->locked) {
            hub_send_reject(srv, from, HUB_REJECT_ROOM_LOCKED);
            return;
        }
        int free_slot = -1;
        for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
            if (!srv->peers[i].active) {
                free_slot = (int) i;
                break;
            }
        }
        if (free_slot < 0) {
            hub_send_reject(srv, from, HUB_REJECT_ROOM_FULL);
            return;
        }
    }

    /* Allocate or reuse pending slot */
    int slot = -1;
    uint64_t oldest_ms = UINT64_MAX;
    int      oldest    = 0;
    for (uint32_t i = 0; i < HUB_PENDING_MAX; i++) {
        if (srv->pending[i].used && sockaddr_eq(&srv->pending[i].addr, from)) {
            slot = (int) i;
            break;
        }
        if (!srv->pending[i].used && slot < 0)
            slot = (int) i;
        if (srv->pending[i].created_ms < oldest_ms) {
            oldest_ms = srv->pending[i].created_ms;
            oldest    = (int) i;
        }
    }
    if (slot < 0)
        slot = oldest;

    hub_pending_t *pend = &srv->pending[slot];
    memset(pend, 0, sizeof(*pend));
    pend->used       = 1;
    pend->addr       = *from;
    pend->created_ms = now_ms;
    memcpy(pend->cnonce, buf + 4, HUB_NONCE_LEN);
    net_hub_random_bytes(pend->hnonce, HUB_NONCE_LEN);
    memcpy(pend->guest_mac, buf + 20, 6);
    memcpy(pend->nick, buf + 26, HUB_NICK_MAX - 1);
    pend->nick[HUB_NICK_MAX - 1] = '\0';
    if (pend->nick[0] == '\0')
        snprintf(pend->nick, sizeof(pend->nick), "Player");

    /* Send CHALLENGE: [type(1), ver(1), hub_flags(1), max_peers(1), hnonce(16), cnonce(16)] = 36 bytes */
    uint8_t ch[36];
    ch[0] = (uint8_t) HUB_MSG_CHALLENGE;
    ch[1] = (uint8_t) HUB_PROTO_VERSION;
    ch[2] = hub_current_flags(srv);
    ch[3] = srv->cfg.max_peers;
    memcpy(ch + 4, pend->hnonce, HUB_NONCE_LEN);
    memcpy(ch + 20, pend->cnonce, HUB_NONCE_LEN);
    hub_send_raw(srv, from, ch, sizeof(ch));
}

static void
hub_handle_auth(net_hub_server_t *srv, const struct sockaddr_in *from,
                const uint8_t *buf, size_t len, uint64_t now_ms)
{
    /* [type(1), flags(1), res(2), cnonce(16), proof(32), admin_proof(32)] = 84 bytes */
    if (len < 84u)
        return;

    hub_pending_t *pend = NULL;
    for (uint32_t i = 0; i < HUB_PENDING_MAX; i++) {
        if (srv->pending[i].used
            && sockaddr_eq(&srv->pending[i].addr, from)
            && memcmp(srv->pending[i].cnonce, buf + 4, HUB_NONCE_LEN) == 0
            && (now_ms - srv->pending[i].created_ms) <= HUB_PENDING_TTL_MS) {
            pend = &srv->pending[i];
            break;
        }
    }
    if (!pend) {
        hub_send_reject(srv, from, HUB_REJECT_BAD_AUTH);
        return;
    }

    uint8_t expected[32];
    net_hub_compute_auth_proof("86hub-auth-v1", srv->cfg.room_key,
                               pend->cnonce, pend->hnonce,
                               pend->guest_mac, 6, expected);
    if (!net_hub_ct_eq(expected, buf + 20, 32)) {
        pend->used = 0;
        hub_send_reject(srv, from, HUB_REJECT_BAD_AUTH);
        return;
    }

    uint8_t is_admin = 0;
    if (srv->cfg.admin_key[0] != '\0') {
        uint8_t exp_admin[32];
        net_hub_compute_auth_proof("86hub-admin-v1", srv->cfg.admin_key,
                                   pend->cnonce, pend->hnonce, NULL, 0, exp_admin);
        if (net_hub_ct_eq(exp_admin, buf + 52, 32))
            is_admin = 1;
    }

    /* Find existing slot for this endpoint or allocate a free slot */
    int slot = -1;
    for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
        if (srv->peers[i].active && sockaddr_eq(&srv->peers[i].addr, from)) {
            slot = (int) i;
            break;
        }
    }
    if (slot < 0) {
        if (srv->locked && !is_admin) {
            pend->used = 0;
            hub_send_reject(srv, from, HUB_REJECT_ROOM_LOCKED);
            return;
        }
        for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
            if (!srv->peers[i].active) {
                slot = (int) i;
                break;
            }
        }
    }
    if (slot < 0) {
        pend->used = 0;
        hub_send_reject(srv, from, HUB_REJECT_ROOM_FULL);
        return;
    }

    hub_peer_t *peer = &srv->peers[slot];
    memset(peer, 0, sizeof(*peer));
    peer->active       = 1;
    peer->peer_id      = (uint8_t) (slot + 1);
    peer->is_admin     = is_admin;
    peer->addr         = *from;
    peer->last_seen_ms = now_ms;
    memcpy(peer->mac, pend->guest_mac, 6);
    memcpy(peer->nick, pend->nick, sizeof(peer->nick));
    peer->nick[sizeof(peer->nick) - 1] = '\0';
    net_hub_derive_session_keys(srv->cfg.room_key, pend->cnonce, pend->hnonce,
                                peer->k_c2h, peer->k_h2c);

    /* Preserve any existing DHCP lease IP for this MAC */
    for (uint32_t i = 0; i < HUB_LEASE_POOL_COUNT; i++) {
        if (srv->leases[i].used && memcmp(srv->leases[i].mac, peer->mac, 6) == 0) {
            peer->dhcp_ip = srv->leases[i].ip;
            break;
        }
    }
    pend->used = 0;

    /* Send WELCOME: [type(1), peer_id(1), hub_flags(1), is_admin(1), max_peers(1), res(3), dhcp_ip(4)] = 12 bytes */
    uint8_t w[12];
    memset(w, 0, sizeof(w));
    w[0] = (uint8_t) HUB_MSG_WELCOME;
    w[1] = peer->peer_id;
    w[2] = hub_current_flags(srv);
    w[3] = peer->is_admin;
    w[4] = srv->cfg.max_peers;
    wr32_le(w + 8, peer->dhcp_ip);
    hub_send_raw(srv, from, w, sizeof(w));

    if (!srv->cfg.quiet) {
        char ipstr[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &from->sin_addr, ipstr, sizeof(ipstr));
        printf("[hub] Peer #%u '%s' joined from %s:%u (MAC %02X:%02X:%02X:%02X:%02X:%02X%s)\n",
               peer->peer_id, peer->nick, ipstr, ntohs(from->sin_port),
               peer->mac[0], peer->mac[1], peer->mac[2],
               peer->mac[3], peer->mac[4], peer->mac[5],
               peer->is_admin ? ", ADMIN" : "");
        fflush(stdout);
    }

    hub_broadcast_status(srv);
    srv->last_status_ms = now_ms;
}

static void
hub_handle_admin(net_hub_server_t *srv, hub_peer_t *sender, const uint8_t *payload, size_t plen)
{
    if (!sender->is_admin || plen < 4u)
        return;

    uint8_t cmd    = payload[0];
    uint8_t target = payload[1];

    switch (cmd) {
        case HUB_ADMIN_LOCK:
            srv->locked = 1;
            if (!srv->cfg.quiet) {
                printf("[hub] Room LOCKED by peer #%u (%s)\n", sender->peer_id, sender->nick);
                fflush(stdout);
            }
            hub_broadcast_status(srv);
            break;

        case HUB_ADMIN_UNLOCK:
            srv->locked = 0;
            if (!srv->cfg.quiet) {
                printf("[hub] Room UNLOCKED by peer #%u (%s)\n", sender->peer_id, sender->nick);
                fflush(stdout);
            }
            hub_broadcast_status(srv);
            break;

        case HUB_ADMIN_KICK:
            if (target >= 1u && target <= srv->cfg.max_peers) {
                hub_peer_t *tp = &srv->peers[target - 1u];
                if (tp->active && tp != sender) {
                    if (!srv->cfg.quiet) {
                        printf("[hub] Peer #%u (%s) KICKED by #%u (%s)\n",
                               tp->peer_id, tp->nick, sender->peer_id, sender->nick);
                        fflush(stdout);
                    }
                    hub_send_reject(srv, &tp->addr, HUB_REJECT_KICKED);
                    tp->active = 0;
                    hub_broadcast_status(srv);
                }
            }
            break;

        case HUB_ADMIN_SHUTDOWN:
            if (!srv->cfg.quiet) {
                printf("[hub] Shutdown requested by admin peer #%u (%s)\n", sender->peer_id, sender->nick);
                fflush(stdout);
            }
            srv->stop_requested = 1;
            break;

        default:
            break;
    }
}

static void
hub_handle_authenticated(net_hub_server_t *srv, const struct sockaddr_in *from,
                         const uint8_t *buf, size_t len, uint64_t now_ms)
{
    if (len < HUB_HDR_LEN + HUB_TAG_LEN)
        return;
    uint8_t pid = buf[1];
    if (pid < 1u || pid > srv->cfg.max_peers)
        return;
    hub_peer_t *peer = &srv->peers[pid - 1u];
    if (!peer->active)
        return;

    uint8_t  mtype  = 0;
    uint8_t  rpid   = 0;
    uint8_t  wflags = 0;
    uint64_t seq    = 0;
    uint8_t  payload[HUB_MAX_ETH_FRAME + 64u];

    int plen = net_hub_open_packet(peer->k_c2h, srv->cfg.encrypt, buf, len,
                                   &mtype, &rpid, &wflags, &seq, payload, sizeof(payload));
    if (plen < 0 || rpid != pid)
        return;
    if (!net_hub_replay_check(&peer->rx_replay, seq))
        return;
    net_hub_replay_accept(&peer->rx_replay, seq);

    /* Allow seamless peer roaming (e.g. NAT port change) once packet is authenticated */
    peer->addr         = *from;
    peer->last_seen_ms = now_ms;

    switch (mtype) {
        case HUB_MSG_FRAME:
            hub_forward_frame(srv, peer, payload, (size_t) plen, now_ms);
            break;

        case HUB_MSG_PING:
            if (plen >= 10) {
                /* Payload: [client_ts_us(8), last_measured_rtt_ms(2)] */
                peer->rtt_ms = rd16_le(payload + 8);
                hub_send_sealed(srv, peer, HUB_MSG_PONG, payload, 8u);
            } else if (plen >= 8) {
                hub_send_sealed(srv, peer, HUB_MSG_PONG, payload, 8u);
            }
            break;

        case HUB_MSG_ADMIN:
            hub_handle_admin(srv, peer, payload, (size_t) plen);
            break;

        case HUB_MSG_LEAVE:
            if (!srv->cfg.quiet) {
                printf("[hub] Peer #%u '%s' left\n", peer->peer_id, peer->nick);
                fflush(stdout);
            }
            peer->active = 0;
            hub_broadcast_status(srv);
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Public Hub Lifecycle & Poll Loop                                    */
/* ------------------------------------------------------------------ */
net_hub_server_t *
net_hub_server_create(const hub_server_cfg_t *cfg, char *errbuf, size_t errbuf_sz)
{
    if (!cfg)
        return NULL;

    net_hub_server_t *srv = (net_hub_server_t *) calloc(1, sizeof(net_hub_server_t));
    if (!srv)
        return NULL;
    srv->sock = HUB_INVALID_SOCK;
    srv->cfg  = *cfg;
    if (srv->cfg.max_peers < 1u || srv->cfg.max_peers > HUB_MAX_PEERS)
        srv->cfg.max_peers = HUB_MAX_PEERS;
    if (srv->cfg.port == 0u)
        srv->cfg.port = (uint16_t) HUB_DEFAULT_PORT;

    srv->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (srv->sock == HUB_INVALID_SOCK) {
        if (errbuf && errbuf_sz > 0)
            snprintf(errbuf, errbuf_sz, "Could not create UDP socket");
        free(srv);
        return NULL;
    }

    int opt = 1;
    setsockopt(srv->sock, SOL_SOCKET, SO_REUSEADDR, (const char *) &opt, sizeof(opt));

    int buf_sz = 1024 * 1024;
    setsockopt(srv->sock, SOL_SOCKET, SO_RCVBUF, (const char *) &buf_sz, sizeof(buf_sz));
    setsockopt(srv->sock, SOL_SOCKET, SO_SNDBUF, (const char *) &buf_sz, sizeof(buf_sz));

    struct sockaddr_in bind_sa;
    memset(&bind_sa, 0, sizeof(bind_sa));
    bind_sa.sin_family = AF_INET;
    bind_sa.sin_port   = htons(srv->cfg.port);
    if (srv->cfg.bind_addr[0] != '\0' && strcmp(srv->cfg.bind_addr, "0.0.0.0") != 0) {
        if (inet_pton(AF_INET, srv->cfg.bind_addr, &bind_sa.sin_addr) != 1)
            bind_sa.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        bind_sa.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (bind(srv->sock, (struct sockaddr *) &bind_sa, sizeof(bind_sa)) != 0) {
        if (errbuf && errbuf_sz > 0)
            snprintf(errbuf, errbuf_sz, "Could not bind UDP port %u", (unsigned) srv->cfg.port);
        hub_close_sock(srv->sock);
        free(srv);
        return NULL;
    }

    struct sockaddr_in actual;
    socklen_t          alen = sizeof(actual);
    if (getsockname(srv->sock, (struct sockaddr *) &actual, &alen) == 0)
        srv->bound_port = ntohs(actual.sin_port);
    else
        srv->bound_port = srv->cfg.port;

    srv->last_status_ms = hub_now_ms();
    return srv;
}

void
net_hub_server_destroy(net_hub_server_t *srv)
{
    if (!srv)
        return;
    if (srv->sock != HUB_INVALID_SOCK)
        hub_close_sock(srv->sock);
    free(srv);
}

int
net_hub_server_should_stop(const net_hub_server_t *srv)
{
    return srv ? srv->stop_requested : 1;
}

void
net_hub_server_request_stop(net_hub_server_t *srv)
{
    if (srv)
        srv->stop_requested = 1;
}

uint16_t
net_hub_server_port(const net_hub_server_t *srv)
{
    return srv ? srv->bound_port : 0u;
}

int
net_hub_server_poll(net_hub_server_t *srv, int timeout_ms)
{
    if (!srv || srv->stop_requested)
        return -1;

#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(srv->sock, &rfds);
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int ready  = select(0, &rfds, NULL, NULL, (timeout_ms >= 0) ? &tv : NULL);
#else
    struct pollfd pfd;
    pfd.fd      = srv->sock;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    int ready   = poll(&pfd, 1, timeout_ms);
#endif

    uint64_t now_ms = hub_now_ms();

    if (ready > 0) {
        /* Drain up to 64 waiting datagrams in a burst */
        for (int burst = 0; burst < 64; burst++) {
            uint8_t            buf[HUB_MAX_PACKET];
            struct sockaddr_in from;
            socklen_t          flen = sizeof(from);
            int                n    = (int) recvfrom(srv->sock, (char *) buf, (int) sizeof(buf), 0,
                                                     (struct sockaddr *) &from, &flen);
            if (n <= 0)
                break;

            switch (buf[0]) {
                case HUB_MSG_HELLO:
                    hub_handle_hello(srv, &from, buf, (size_t) n, now_ms);
                    break;
                case HUB_MSG_AUTH:
                    hub_handle_auth(srv, &from, buf, (size_t) n, now_ms);
                    break;
                case HUB_MSG_FRAME:
                case HUB_MSG_PING:
                case HUB_MSG_ADMIN:
                case HUB_MSG_LEAVE:
                    hub_handle_authenticated(srv, &from, buf, (size_t) n, now_ms);
                    break;
                default:
                    break;
            }

            /* Non-blocking peek for next datagram in burst */
#ifdef _WIN32
            fd_set pr;
            FD_ZERO(&pr);
            FD_SET(srv->sock, &pr);
            struct timeval ztv = { 0, 0 };
            if (select(0, &pr, NULL, NULL, &ztv) <= 0)
                break;
#else
            struct pollfd zp = { .fd = srv->sock, .events = POLLIN, .revents = 0 };
            if (poll(&zp, 1, 0) <= 0)
                break;
#endif
        }
    }

    /* Expire stale peers and broadcast periodic status */
    int changed = 0;
    for (uint8_t i = 0; i < srv->cfg.max_peers; i++) {
        if (srv->peers[i].active && (now_ms - srv->peers[i].last_seen_ms) > HUB_PEER_TIMEOUT_MS) {
            if (!srv->cfg.quiet) {
                printf("[hub] Peer #%u '%s' timed out\n", srv->peers[i].peer_id, srv->peers[i].nick);
                fflush(stdout);
            }
            srv->peers[i].active = 0;
            changed              = 1;
        }
    }
    if (changed || (now_ms - srv->last_status_ms) >= HUB_STATUS_PERIOD_MS) {
        hub_broadcast_status(srv);
        srv->last_status_ms = now_ms;
    }

    return 0;
}
