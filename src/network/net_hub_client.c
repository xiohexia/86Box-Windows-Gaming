/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Remote Switch (Virtual Hub) network driver for 86Box.
 *          Connects an emulated NIC to an external 86Box-hub instance
 *          over authenticated/encrypted unicast UDP (Tailscale/LAN/Internet).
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
typedef SOCKET hub_cli_sock_t;
#    define HUB_CLI_INVALID_SOCK INVALID_SOCKET
#    define hub_cli_close_sock(s) closesocket(s)
#else
#    include <errno.h>
#    include <netdb.h>
#    include <poll.h>
#    include <time.h>
#    include <unistd.h>
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
typedef int hub_cli_sock_t;
#    define HUB_CLI_INVALID_SOCK (-1)
#    define hub_cli_close_sock(s) close(s)
#endif

#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/network.h>
#include <86box/net_event.h>
#include <86box/net_hub.h>

#define HUB_CLI_TX_BATCH       NET_QUEUE_LEN
#define HUB_CLI_HELLO_MS       1500ULL
#define HUB_CLI_PING_MS        2000ULL
#define HUB_CLI_TIMEOUT_MS     12000ULL
#define HUB_CLI_RLY_FALLBACK_MS 450ULL
#define HUB_CLI_DIR_DROP_MS    4500ULL

enum {
    CLI_EVT_STOP = 0,
    CLI_EVT_TX,
    CLI_EVT_CTRL,
    CLI_EVT_RX,
    CLI_EVT_MAX
};

typedef struct hub_admin_req_t {
    int     pending;
    uint8_t cmd;
    uint8_t target;
} hub_admin_req_t;

typedef struct net_hub_client_t {
    int             card_num;
    netcard_t      *card;
    uint8_t         mac_addr[6];

    hub_cli_sock_t  sock;
#ifdef _WIN32
    HANDLE          sock_event;
#endif
    net_evt_t       tx_event;
    net_evt_t       ctrl_event;
    net_evt_t       stop_event;
    thread_t       *poll_tid;
    mutex_t        *lock;

    /* Configuration (protected by lock) */
    char            hostport[HUB_HOST_MAX];
    char            secret[256];
    char            admin_key[64];
    char            nick[HUB_NICK_MAX];
    char            relay_url[HUB_HOST_MAX];
    char            room_id_hex[HUB_ROOM_ID_LEN * 2 + 1];
    uint8_t         want_encrypt;
    int             reconfig_pending;
    int             replug_pending;
    hub_admin_req_t admin_req;

    /* Virtual Ethernet cable link-pulse state (owned by poll thread) */
    int             ever_connected;
    uint64_t        link_down_since_ms;
    uint64_t        link_up_at_ms;

    /* Connection, NAT hole-punching, relay & crypto state (owned by poll thread) */
    int                have_remote;
    struct sockaddr_in remote_addr;
    hub_relay_link_t  *relay;
    int                have_room_id;
    uint8_t            room_id[HUB_ROOM_ID_LEN];
    uint8_t            relay_cnonce[8];
    uint32_t           relay_session_id;
    uint64_t           last_rly_join_ms;
    uint32_t           self_lan_ip;
    uint16_t           self_lan_port;
    uint32_t           self_pub_ip;
    uint16_t           self_pub_port;
    uint32_t           host_pub_ip;
    uint16_t           host_pub_port;
    uint32_t           host_lan_ip;
    uint16_t           host_lan_port;
    int                punch_remaining;
    uint64_t           punch_next_ms;
    int                via_relay;
    uint8_t            transport_mode;
    uint64_t           connect_start_ms;
    uint64_t           last_direct_rx_ms;
    int                state;
    uint8_t            reject_reason;
    uint8_t            peer_id;
    uint8_t            is_admin;
    uint8_t            hub_flags;
    uint8_t            max_peers;
    uint8_t            use_encrypt;
    uint8_t            cnonce[HUB_NONCE_LEN];
    uint8_t            hnonce[HUB_NONCE_LEN];
    uint8_t            k_c2h[32];
    uint8_t            k_h2c[32];
    uint64_t           tx_seq;
    hub_replay_t       rx_replay;
    uint64_t           last_hello_ms;
    uint64_t           last_ping_ms;
    uint64_t           last_rx_ms;
    uint16_t           rtt_ms;
    uint32_t           dhcp_ip;
    uint64_t           tx_frames;
    uint64_t           rx_frames;

    /* Packet buffers */
    netpkt_t           pkt_rx;
    netpkt_t           pkt_tx_v[HUB_CLI_TX_BATCH];
    int                during_tx;
    int                recv_on_tx;

    /* Latest status snapshot for Qt UI (protected by lock) */
    hub_client_status_t status;
} net_hub_client_t;

static mutex_t          *g_hub_reg_lock = NULL;
static net_hub_client_t *g_hub_clients[NET_CONF_MAX];

static void
hub_reg_lock_acquire(void)
{
    if (!g_hub_reg_lock)
        g_hub_reg_lock = thread_create_mutex();
    thread_wait_mutex(g_hub_reg_lock);
}

static void
hub_reg_lock_release(void)
{
    if (g_hub_reg_lock)
        thread_release_mutex(g_hub_reg_lock);
}

static uint64_t
cli_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq = { { 0, 0 } };
    LARGE_INTEGER        now;
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t) ((now.QuadPart * 1000000LL) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) (ts.tv_nsec / 1000L);
#endif
}

static uint64_t
cli_now_ms(void)
{
    return cli_now_us() / 1000ULL;
}

static inline uint16_t
cli_rd16_le(const uint8_t *p)
{
    return (uint16_t) ((uint16_t) p[0] | ((uint16_t) p[1] << 8));
}

static inline uint32_t
cli_rd32_le(const uint8_t *p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static inline uint64_t
cli_rd64_le(const uint8_t *p)
{
    return (uint64_t) cli_rd32_le(p) | ((uint64_t) cli_rd32_le(p + 4) << 32);
}

static inline void
cli_wr16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) (v >> 8);
}

static inline uint16_t
cli_rd16_be(const uint8_t *p)
{
    return (uint16_t) (((uint16_t) p[0] << 8) | (uint16_t) p[1]);
}

static inline uint32_t
cli_rd32_be(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
        | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static inline void
cli_wr16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) (v & 0xffu);
}

static inline void
cli_wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) ((v >> 16) & 0xffu);
    p[2] = (uint8_t) ((v >> 8) & 0xffu);
    p[3] = (uint8_t) (v & 0xffu);
}

static inline void
cli_wr64_le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t) ((v >> (i * 8)) & 0xffu);
}

static void
cli_sync_status(net_hub_client_t *c, int clear_peers)
{
    thread_wait_mutex(c->lock);
    c->status.active          = 1;
    c->status.state           = c->state;
    c->status.reject_reason   = c->reject_reason;
    c->status.self_peer_id    = c->peer_id;
    c->status.is_admin        = c->is_admin;
    c->status.hub_flags       = c->hub_flags;
    c->status.max_peers       = c->max_peers;
    c->status.transport_mode  = c->transport_mode;
    c->status.relay_connected = (uint8_t) (c->relay && net_hub_relay_link_is_ready(c->relay));
    c->status.self_rtt_ms     = c->rtt_ms;
    c->status.self_dhcp_ip    = c->dhcp_ip;
    c->status.tx_frames       = c->tx_frames;
    c->status.rx_frames       = c->rx_frames;
    memcpy(c->status.self_mac, c->mac_addr, 6);
    snprintf(c->status.remote_host, sizeof(c->status.remote_host), "%s", c->hostport);
    snprintf(c->status.relay_url, sizeof(c->status.relay_url), "%s", c->relay_url);
    if (clear_peers)
        c->status.peer_count = 0;
    thread_release_mutex(c->lock);
}

static int
cli_resolve_remote(net_hub_client_t *c)
{
    char     host[HUB_HOST_MAX];
    uint16_t port = (uint16_t) HUB_DEFAULT_PORT;

    thread_wait_mutex(c->lock);
    net_hub_parse_hostport(c->hostport, host, sizeof(host), &port);
    thread_release_mutex(c->lock);

    c->have_remote = 0;
    if (host[0] == '\0')
        return 0;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned) port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
        return 0;

    memcpy(&c->remote_addr, res->ai_addr, sizeof(struct sockaddr_in));
    freeaddrinfo(res);
    c->have_remote = 1;
    return 1;
}

static void
cli_setup_relay(net_hub_client_t *c, uint64_t now_ms)
{
    if (c->relay) {
        net_hub_relay_link_destroy(c->relay);
        c->relay = NULL;
    }
    c->have_room_id     = 0;
    c->relay_session_id = 0u;
    c->via_relay        = 0;
    c->transport_mode   = HUB_XPORT_DIRECT;
    c->punch_remaining  = 0;
    c->host_pub_ip      = 0u;
    c->host_pub_port    = 0u;
    c->host_lan_ip      = 0u;
    c->host_lan_port    = 0u;
    c->connect_start_ms = now_ms;

    char rurl[HUB_HOST_MAX];
    char rhex[HUB_ROOM_ID_LEN * 2 + 1];
    thread_wait_mutex(c->lock);
    snprintf(rurl, sizeof(rurl), "%s", c->relay_url);
    snprintf(rhex, sizeof(rhex), "%s", c->room_id_hex);
    thread_release_mutex(c->lock);

    if (rurl[0] == '\0' || !net_hub_hex_to_room_id(rhex, c->room_id))
        return;

    c->have_room_id = 1;
    net_hub_random_bytes(c->relay_cnonce, sizeof(c->relay_cnonce));

    /* Discover local LAN IP and STUN public UDP endpoint for hole-punching */
    c->self_lan_ip = net_hub_detect_lan_ip();
    struct sockaddr_in lsa;
    socklen_t          llen = sizeof(lsa);
    if (getsockname(c->sock, (struct sockaddr *) &lsa, &llen) == 0)
        c->self_lan_port = ntohs(lsa.sin_port);

    c->self_pub_ip   = 0u;
    c->self_pub_port = 0u;
    if (!net_hub_stun_probe((intptr_t) c->sock, "stun.cloudflare.com", 3478u, 500,
                            &c->self_pub_ip, &c->self_pub_port)) {
        net_hub_stun_probe((intptr_t) c->sock, "stun.l.google.com", 19302u, 500,
                           &c->self_pub_ip, &c->self_pub_port);
    }

    c->relay            = net_hub_relay_link_create(rurl, (intptr_t) c->sock);
    c->last_rly_join_ms = 0ULL;
}

static void
cli_send_relay_join(net_hub_client_t *c, uint64_t now_ms)
{
    if (!c->relay || !c->have_room_id || !net_hub_relay_link_is_ready(c->relay))
        return;

    uint8_t j[32];
    memset(j, 0, sizeof(j));
    j[0] = (uint8_t) HUB_RLY_JOIN;
    j[1] = (uint8_t) HUB_PROTO_VERSION;
    memcpy(j + 4, c->room_id, HUB_ROOM_ID_LEN);
    memcpy(j + 12, c->relay_cnonce, 8u);
    cli_wr32_be(j + 20, c->self_pub_ip);
    cli_wr16_be(j + 24, c->self_pub_port);
    cli_wr32_be(j + 26, c->self_lan_ip);
    cli_wr16_be(j + 30, c->self_lan_port);
    net_hub_relay_link_send(c->relay, j, sizeof(j));
    c->last_rly_join_ms = now_ms;
}

static void
cli_send_punch_to(net_hub_client_t *c, uint32_t ip_host, uint16_t port_host, uint8_t mtype)
{
    if (ip_host == 0u || port_host == 0u || !c->have_room_id || c->relay_session_id == 0u)
        return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = htonl(ip_host);
    dst.sin_port        = htons(port_host);

    uint8_t pkt[16];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = mtype;
    pkt[1] = 1u; /* from client */
    memcpy(pkt + 4, c->room_id, HUB_ROOM_ID_LEN);
    cli_wr32_be(pkt + 12, c->relay_session_id);
    sendto(c->sock, (const char *) pkt, (int) sizeof(pkt), 0,
           (const struct sockaddr *) &dst, (socklen_t) sizeof(dst));
}

static void
cli_send_raw(net_hub_client_t *c, const uint8_t *buf, size_t len)
{
    if (c->via_relay) {
        if (!c->relay || !c->have_room_id || c->relay_session_id == 0u || len > HUB_MAX_PACKET)
            return;
        uint8_t wrap[HUB_MAX_RELAY_PACKET];
        wrap[0] = (uint8_t) HUB_RLY_DATA;
        wrap[1] = 0u; /* client -> host */
        wrap[2] = 0u;
        wrap[3] = 0u;
        memcpy(wrap + 4, c->room_id, HUB_ROOM_ID_LEN);
        cli_wr32_be(wrap + 12, c->relay_session_id);
        memcpy(wrap + HUB_RLY_DATA_HDR_LEN, buf, len);
        net_hub_relay_link_send(c->relay, wrap, HUB_RLY_DATA_HDR_LEN + len);
        return;
    }
    if (!c->have_remote)
        return;
    sendto(c->sock, (const char *) buf, (int) len, 0,
           (const struct sockaddr *) &c->remote_addr, (socklen_t) sizeof(c->remote_addr));
}

static void
cli_send_sealed(net_hub_client_t *c, uint8_t msg_type, const uint8_t *payload, size_t plen)
{
    if (c->state != HUB_STATE_CONNECTED)
        return;
    if (!c->via_relay && !c->have_remote)
        return;
    uint8_t  out[HUB_MAX_PACKET];
    uint64_t seq = ++c->tx_seq;
    int      n   = net_hub_seal_packet(c->k_c2h, msg_type, c->peer_id,
                                       c->use_encrypt ? HUB_FLAG_ENCRYPT : 0u,
                                       seq, c->use_encrypt, payload, plen, out, sizeof(out));
    if (n > 0)
        cli_send_raw(c, out, (size_t) n);
}

static void
cli_send_hello(net_hub_client_t *c, uint64_t now_ms)
{
    if (!c->via_relay && !c->have_remote) {
        if (!cli_resolve_remote(c)) {
            if (!(c->relay && c->relay_session_id != 0u))
                return;
            c->via_relay      = 1;
            c->transport_mode = HUB_XPORT_RELAYED;
        }
    }

    net_hub_random_bytes(c->cnonce, HUB_NONCE_LEN);

    uint8_t hello[50];
    memset(hello, 0, sizeof(hello));
    hello[0] = (uint8_t) HUB_MSG_HELLO;
    hello[1] = (uint8_t) HUB_PROTO_VERSION;
    memcpy(hello + 4, c->cnonce, HUB_NONCE_LEN);
    memcpy(hello + 20, c->mac_addr, 6);

    thread_wait_mutex(c->lock);
    hello[2] = c->want_encrypt ? HUB_FLAG_ENCRYPT : 0u;
    memcpy(hello + 26, c->nick, HUB_NICK_MAX - 1);
    thread_release_mutex(c->lock);

    cli_send_raw(c, hello, sizeof(hello));
    c->last_hello_ms = now_ms;
    if (c->state != HUB_STATE_CONNECTED) {
        c->state         = HUB_STATE_CONNECTING;
        c->reject_reason = 0;
        cli_sync_status(c, 1);
    }
}

static void
cli_send_ping(net_hub_client_t *c, uint64_t now_ms)
{
    uint8_t pl[10];
    cli_wr64_le(pl + 0, cli_now_us());
    cli_wr16_le(pl + 8, c->rtt_ms);
    cli_send_sealed(c, HUB_MSG_PING, pl, sizeof(pl));
    c->last_ping_ms = now_ms;
}

static void
cli_handle_challenge(net_hub_client_t *c, const uint8_t *buf, size_t len)
{
    /* [type(1), ver(1), hub_flags(1), max_peers(1), hnonce(16), cnonce(16)] = 36 bytes */
    if (len < 36u || buf[1] != (uint8_t) HUB_PROTO_VERSION)
        return;
    if (memcmp(buf + 20, c->cnonce, HUB_NONCE_LEN) != 0)
        return;

    c->hub_flags   = buf[2];
    c->max_peers   = buf[3];
    c->use_encrypt = !!(c->hub_flags & HUB_FLAG_ENCRYPT);
    memcpy(c->hnonce, buf + 4, HUB_NONCE_LEN);

    char secret[256];
    char admin_key[64];
    thread_wait_mutex(c->lock);
    snprintf(secret, sizeof(secret), "%s", c->secret);
    snprintf(admin_key, sizeof(admin_key), "%s", c->admin_key);
    thread_release_mutex(c->lock);

    /* AUTH: [type(1), flags(1), res(2), cnonce(16), proof(32), admin_proof(32)] = 84 bytes */
    uint8_t auth[84];
    memset(auth, 0, sizeof(auth));
    auth[0] = (uint8_t) HUB_MSG_AUTH;
    auth[1] = c->use_encrypt ? HUB_FLAG_ENCRYPT : 0u;
    memcpy(auth + 4, c->cnonce, HUB_NONCE_LEN);
    net_hub_compute_auth_proof("86hub-auth-v1", secret, c->cnonce, c->hnonce,
                               c->mac_addr, 6, auth + 20);
    if (admin_key[0] != '\0') {
        net_hub_compute_auth_proof("86hub-admin-v1", admin_key, c->cnonce, c->hnonce,
                                   NULL, 0, auth + 52);
    }

    net_hub_derive_session_keys(secret, c->cnonce, c->hnonce, c->k_c2h, c->k_h2c);
    cli_send_raw(c, auth, sizeof(auth));
}

static void
cli_set_hub_link_down(net_hub_client_t *c, int down, uint64_t now_ms)
{
    if (!c || !c->card)
        return;
    if (down) {
        if (!c->card->hub_link_down) {
            c->card->hub_link_down = 1;
            c->link_down_since_ms  = now_ms;
        }
    } else {
        c->card->hub_link_down = 0;
        c->link_up_at_ms       = 0ULL;
    }
}

static void
cli_handle_welcome(net_hub_client_t *c, const uint8_t *buf, size_t len, uint64_t now_ms)
{
    /* [type(1), peer_id(1), hub_flags(1), is_admin(1), max_peers(1), res(3), dhcp_ip(4)] = 12 bytes */
    if (len < 12u)
        return;
    c->peer_id           = buf[1];
    c->hub_flags         = buf[2];
    c->is_admin          = buf[3];
    c->max_peers         = buf[4];
    c->use_encrypt       = !!(c->hub_flags & HUB_FLAG_ENCRYPT);
    c->dhcp_ip           = cli_rd32_le(buf + 8);
    c->tx_seq            = 0;
    c->rx_replay.max_seq = 0;
    c->rx_replay.bitmap  = 0;
    c->state             = HUB_STATE_CONNECTED;
    c->reject_reason     = 0;
    c->last_rx_ms        = now_ms;

    /* Bring virtual cable up on connect so guest OS Media Sense (Win2000/XP)
       automatically triggers DHCP renewal. On live reconnects/room switches,
       ensure the cable stays down for at least 2.5s so the NIC driver's poll
       timer reliably observes Link Down -> Link Up. */
    if (!c->ever_connected) {
        c->ever_connected = 1;
        cli_set_hub_link_down(c, 0, now_ms);
    } else if (c->card->hub_link_down) {
        if ((now_ms - c->link_down_since_ms) >= 2500ULL)
            cli_set_hub_link_down(c, 0, now_ms);
        else
            c->link_up_at_ms = c->link_down_since_ms + 2500ULL;
    }
    cli_sync_status(c, 0);
    cli_send_ping(c, now_ms);
}

static void
cli_handle_reject(net_hub_client_t *c, const uint8_t *buf, size_t len)
{
    if (len < 2u)
        return;
    c->state         = HUB_STATE_REJECTED;
    c->reject_reason = buf[1];
    c->peer_id       = 0;
    c->is_admin      = 0;
    cli_set_hub_link_down(c, 1, cli_now_ms());
    cli_sync_status(c, 1);
}

static void
cli_handle_status(net_hub_client_t *c, const uint8_t *pl, size_t plen)
{
    if (plen < 4u)
        return;
    uint8_t hflags = pl[0];
    uint8_t pcnt   = pl[1];
    uint8_t mpeers = pl[2];
    if (pcnt > HUB_MAX_PEERS)
        pcnt = HUB_MAX_PEERS;
    if (plen < 4u + (size_t) pcnt * 40u)
        return;

    c->hub_flags = hflags;
    c->max_peers = mpeers;

    thread_wait_mutex(c->lock);
    c->status.hub_flags  = hflags;
    c->status.max_peers  = mpeers;
    c->status.peer_count = pcnt;
    for (uint8_t i = 0; i < pcnt; i++) {
        const uint8_t     *e = pl + 4u + (size_t) i * 40u;
        hub_peer_status_t *p = &c->status.peers[i];
        memset(p, 0, sizeof(*p));
        p->peer_id = e[0];
        p->flags   = e[1];
        p->rtt_ms  = cli_rd16_le(e + 2);
        memcpy(p->mac, e + 4, 6);
        p->dhcp_ip = cli_rd32_le(e + 12);
        memcpy(p->nick, e + 16, HUB_NICK_MAX - 1);
        p->nick[HUB_NICK_MAX - 1] = '\0';
        if (p->flags & HUB_PEER_SELF)
            c->dhcp_ip = p->dhcp_ip;
    }
    c->status.self_dhcp_ip = c->dhcp_ip;
    thread_release_mutex(c->lock);
}

static void
cli_handle_rx_packet(net_hub_client_t *c, const uint8_t *buf, size_t len, int from_relay, uint64_t now_ms)
{
    if (len < 2u)
        return;
    if (!from_relay)
        c->last_direct_rx_ms = now_ms;

    switch (buf[0]) {
        case HUB_MSG_CHALLENGE:
            cli_handle_challenge(c, buf, len);
            return;
        case HUB_MSG_WELCOME:
            cli_handle_welcome(c, buf, len, now_ms);
            return;
        case HUB_MSG_REJECT:
            cli_handle_reject(c, buf, len);
            return;
        default:
            break;
    }

    if (c->state != HUB_STATE_CONNECTED)
        return;

    uint8_t  mtype  = 0;
    uint8_t  pid    = 0;
    uint8_t  wflags = 0;
    uint64_t seq    = 0;
    uint8_t  payload[HUB_MAX_ETH_FRAME + 64u];

    int plen = net_hub_open_packet(c->k_h2c, c->use_encrypt, buf, len,
                                   &mtype, &pid, &wflags, &seq, payload, sizeof(payload));
    if (plen < 0 || pid != c->peer_id)
        return;
    if (!net_hub_replay_check(&c->rx_replay, seq))
        return;
    net_hub_replay_accept(&c->rx_replay, seq);
    c->last_rx_ms = now_ms;

    switch (mtype) {
        case HUB_MSG_FRAME:
            if (plen >= 14 && plen <= NET_MAX_FRAME
                && !c->card->hub_link_down
                && !(net_cards_conf[c->card->card_num].link_state & NET_LINK_DOWN)) {
                memcpy(c->pkt_rx.data, payload, (size_t) plen);
                c->pkt_rx.len = plen;
                c->rx_frames++;
                if (c->during_tx) {
                    network_rx_on_tx_put_pkt(c->card, &c->pkt_rx);
                    c->recv_on_tx = 1;
                } else {
                    network_rx_put_pkt(c->card, &c->pkt_rx);
                }
            }
            break;

        case HUB_MSG_PONG:
            if (plen >= 8) {
                uint64_t sent_us = cli_rd64_le(payload);
                uint64_t now_us  = cli_now_us();
                if (now_us >= sent_us) {
                    uint64_t diff_ms = (now_us - sent_us) / 1000ULL;
                    c->rtt_ms        = (diff_ms > 9999ULL) ? 9999u : (uint16_t) diff_ms;
                    cli_sync_status(c, 0);
                }
            }
            break;

        case HUB_MSG_STATUS:
            cli_handle_status(c, payload, (size_t) plen);
            break;

        default:
            break;
    }
}

static void
cli_handle_relay_msg(net_hub_client_t *c, const uint8_t *buf, size_t len, uint64_t now_ms)
{
    if (!c->have_room_id || len < 12u)
        return;
    if (memcmp(buf + 4, c->room_id, HUB_ROOM_ID_LEN) != 0)
        return;

    uint8_t mtype = buf[0];
    if (mtype == HUB_RLY_PEER_INFO && len >= 28u && buf[1] == 1u) {
        c->relay_session_id = cli_rd32_be(buf + 12);
        c->host_pub_ip      = cli_rd32_be(buf + 16);
        c->host_pub_port    = cli_rd16_be(buf + 20);
        c->host_lan_ip      = cli_rd32_be(buf + 22);
        c->host_lan_port    = cli_rd16_be(buf + 26);
        c->punch_remaining  = 15;
        c->punch_next_ms    = now_ms;
        return;
    }

    if (mtype == HUB_RLY_DATA && len > HUB_RLY_DATA_HDR_LEN && buf[1] == 1u) {
        uint32_t sid = cli_rd32_be(buf + 12);
        if (c->relay_session_id != 0u && sid != c->relay_session_id)
            return;
        cli_handle_rx_packet(c, buf + HUB_RLY_DATA_HDR_LEN, len - HUB_RLY_DATA_HDR_LEN, 1, now_ms);
    }
}

static void
cli_upgrade_direct(net_hub_client_t *c, const struct sockaddr_in *from, uint64_t now_ms)
{
    int was_relayed      = c->via_relay;
    c->remote_addr       = *from;
    c->have_remote       = 1;
    c->via_relay         = 0;
    c->transport_mode    = HUB_XPORT_P2P_PUNCHED;
    c->last_direct_rx_ms = now_ms;
    c->punch_remaining   = 0;
    if (c->state == HUB_STATE_CONNECTED) {
        if (was_relayed)
            cli_send_ping(c, now_ms);
        cli_sync_status(c, 0);
    } else {
        cli_send_hello(c, now_ms);
    }
}

static void
net_hub_client_in_available(void *priv)
{
    net_hub_client_t *c = (net_hub_client_t *) priv;
    net_event_set(&c->tx_event);
}

static void
net_hub_client_thread(void *priv)
{
    net_hub_client_t *c = (net_hub_client_t *) priv;

#ifdef _WIN32
    WSAEventSelect(c->sock, c->sock_event, FD_READ);
    HANDLE events[CLI_EVT_MAX];
    events[CLI_EVT_STOP] = net_event_get_handle(&c->stop_event);
    events[CLI_EVT_TX]   = net_event_get_handle(&c->tx_event);
    events[CLI_EVT_CTRL] = net_event_get_handle(&c->ctrl_event);
    events[CLI_EVT_RX]   = c->sock_event;
#else
    struct pollfd pfd[CLI_EVT_MAX];
    pfd[CLI_EVT_STOP].fd     = net_event_get_fd(&c->stop_event);
    pfd[CLI_EVT_STOP].events = POLLIN | POLLPRI;
    pfd[CLI_EVT_TX].fd       = net_event_get_fd(&c->tx_event);
    pfd[CLI_EVT_TX].events   = POLLIN | POLLPRI;
    pfd[CLI_EVT_CTRL].fd     = net_event_get_fd(&c->ctrl_event);
    pfd[CLI_EVT_CTRL].events = POLLIN | POLLPRI;
    pfd[CLI_EVT_RX].fd       = c->sock;
    pfd[CLI_EVT_RX].events   = POLLIN | POLLPRI;
#endif

    uint64_t init_ms = cli_now_ms();
    cli_set_hub_link_down(c, 1, init_ms);
    cli_setup_relay(c, init_ms);
    if (cli_resolve_remote(c))
        cli_send_hello(c, init_ms);
    else
        cli_sync_status(c, 1);

    int run = 1;
    while (run) {
        int do_tx   = 0;
        int do_ctrl = 0;
        int do_rx   = 0;

        int wait_ms = 250;
        if (c->punch_remaining > 0)
            wait_ms = 20;
        if (c->relay && net_hub_relay_link_scheme(c->relay) != HUB_RLY_SCHEME_UDP)
            wait_ms = (c->via_relay && c->state == HUB_STATE_CONNECTED) ? 5 : 20;

#ifdef _WIN32
        DWORD ret = WaitForMultipleObjects(CLI_EVT_MAX, events, FALSE, (DWORD) wait_ms);
        if (ret == WAIT_OBJECT_0 + CLI_EVT_STOP) {
            net_event_clear(&c->stop_event);
            run = 0;
        } else if (ret == WAIT_OBJECT_0 + CLI_EVT_TX) {
            net_event_clear(&c->tx_event);
            do_tx = 1;
        } else if (ret == WAIT_OBJECT_0 + CLI_EVT_CTRL) {
            net_event_clear(&c->ctrl_event);
            do_ctrl = 1;
        } else if (ret == WAIT_OBJECT_0 + CLI_EVT_RX) {
            WSANETWORKEVENTS ne;
            WSAEnumNetworkEvents(c->sock, c->sock_event, &ne);
            do_rx = 1;
        }
#else
        int pret = poll(pfd, CLI_EVT_MAX, wait_ms);
        if (pret > 0) {
            if (pfd[CLI_EVT_STOP].revents & POLLIN) {
                net_event_clear(&c->stop_event);
                run = 0;
            }
            if (pfd[CLI_EVT_TX].revents & POLLIN) {
                net_event_clear(&c->tx_event);
                do_tx = 1;
            }
            if (pfd[CLI_EVT_CTRL].revents & POLLIN) {
                net_event_clear(&c->ctrl_event);
                do_ctrl = 1;
            }
            if (pfd[CLI_EVT_RX].revents & POLLIN)
                do_rx = 1;
        }
#endif

        if (!run)
            break;

        uint64_t now_ms = cli_now_ms();

        if (do_ctrl) {
            int             reconf = 0;
            int             replug = 0;
            hub_admin_req_t areq   = { 0, 0, 0 };
            thread_wait_mutex(c->lock);
            reconf               = c->reconfig_pending;
            c->reconfig_pending  = 0;
            replug               = c->replug_pending;
            c->replug_pending    = 0;
            areq                 = c->admin_req;
            c->admin_req.pending = 0;
            thread_release_mutex(c->lock);

            if (reconf) {
                if (c->state == HUB_STATE_CONNECTED)
                    cli_send_sealed(c, HUB_MSG_LEAVE, NULL, 0);
                c->state         = HUB_STATE_DISCONNECTED;
                c->reject_reason = 0;
                c->peer_id       = 0;
                c->is_admin      = 0;
                c->dhcp_ip       = 0;
                c->rtt_ms        = 0;
                cli_set_hub_link_down(c, 1, now_ms);
                cli_setup_relay(c, now_ms);
                if (cli_resolve_remote(c))
                    cli_send_hello(c, now_ms);
                else
                    cli_sync_status(c, 1);
            } else if (replug && c->state == HUB_STATE_CONNECTED) {
                c->card->hub_link_down = 1;
                c->link_down_since_ms  = now_ms;
                c->link_up_at_ms       = now_ms + 2500ULL;
            }
            if (areq.pending && c->state == HUB_STATE_CONNECTED && c->is_admin) {
                uint8_t pl[4] = { areq.cmd, areq.target, 0, 0 };
                cli_send_sealed(c, HUB_MSG_ADMIN, pl, sizeof(pl));
            }
        }

        if (c->state == HUB_STATE_CONNECTED && c->link_up_at_ms != 0ULL && now_ms >= c->link_up_at_ms)
            cli_set_hub_link_down(c, 0, now_ms);

        if (do_tx) {
            c->during_tx = 1;
            int packets  = network_tx_popv(c->card, c->pkt_tx_v, HUB_CLI_TX_BATCH);
            if (!c->card->hub_link_down
                && !(net_cards_conf[c->card->card_num].link_state & NET_LINK_DOWN)
                && c->state == HUB_STATE_CONNECTED) {
                for (int i = 0; i < packets; i++) {
                    if (c->pkt_tx_v[i].len >= 14 && c->pkt_tx_v[i].len <= (int) HUB_MAX_ETH_FRAME) {
                        cli_send_sealed(c, HUB_MSG_FRAME,
                                        c->pkt_tx_v[i].data, (size_t) c->pkt_tx_v[i].len);
                        c->tx_frames++;
                    }
                }
            }
            c->during_tx = 0;

            if (c->recv_on_tx) {
                do {
                    packets = network_rx_on_tx_popv(c->card, c->pkt_tx_v, HUB_CLI_TX_BATCH);
                    if (!(net_cards_conf[c->card->card_num].link_state & NET_LINK_DOWN)) {
                        for (int i = 0; i < packets; i++)
                            network_rx_put_pkt(c->card, &c->pkt_tx_v[i]);
                    }
                } while (packets > 0);
                c->recv_on_tx = 0;
            }
        }

        if (do_rx) {
            for (int burst = 0; burst < 64; burst++) {
                uint8_t            buf[HUB_MAX_RELAY_PACKET];
                struct sockaddr_in from;
                socklen_t          flen = sizeof(from);
                int                n    = (int) recvfrom(c->sock, (char *) buf, (int) sizeof(buf), 0,
                                                         (struct sockaddr *) &from, &flen);
                if (n <= 0)
                    break;

                if (buf[0] == HUB_RLY_PUNCH && n >= 16 && c->have_room_id
                    && memcmp(buf + 4, c->room_id, HUB_ROOM_ID_LEN) == 0) {
                    /* Host punched directly through our NAT! Reply ACK and upgrade immediately! */
                    cli_send_punch_to(c, ntohl(from.sin_addr.s_addr), ntohs(from.sin_port),
                                      (uint8_t) HUB_RLY_PUNCH_ACK);
                    cli_upgrade_direct(c, &from, now_ms);
                } else if (buf[0] == HUB_RLY_PUNCH_ACK && n >= 16 && c->have_room_id
                           && memcmp(buf + 4, c->room_id, HUB_ROOM_ID_LEN) == 0) {
                    /* Bidirectional direct P2P confirmed! */
                    cli_upgrade_direct(c, &from, now_ms);
                } else if (buf[0] >= 0x80u && c->relay
                           && net_hub_relay_link_matches_udp(c->relay,
                                                             ntohl(from.sin_addr.s_addr),
                                                             ntohs(from.sin_port))) {
                    cli_handle_relay_msg(c, buf, (size_t) n, now_ms);
                } else {
                    cli_handle_rx_packet(c, buf, (size_t) n, 0, now_ms);
                }

#ifdef _WIN32
                fd_set pr;
                FD_ZERO(&pr);
                FD_SET(c->sock, &pr);
                struct timeval ztv = { 0, 0 };
                if (select(0, &pr, NULL, NULL, &ztv) <= 0)
                    break;
#else
                struct pollfd zp = { .fd = c->sock, .events = POLLIN, .revents = 0 };
                if (poll(&zp, 1, 0) <= 0)
                    break;
#endif
            }
        }

        /* Service relay connection (WS/WSS RX + periodic JOIN / hole-punching / fallback) */
        if (c->relay) {
            net_hub_relay_link_poll_connect(c->relay, now_ms);
            uint8_t rbuf[HUB_MAX_RELAY_PACKET];
            for (int burst = 0; burst < 64; burst++) {
                int rn = net_hub_relay_link_recv(c->relay, rbuf, sizeof(rbuf));
                if (rn <= 0)
                    break;
                cli_handle_relay_msg(c, rbuf, (size_t) rn, now_ms);
            }
            if (net_hub_relay_link_is_ready(c->relay)) {
                uint64_t jint = (c->relay_session_id == 0u) ? 1000ULL : 20000ULL;
                if (c->last_rly_join_ms == 0ULL || (now_ms - c->last_rly_join_ms) >= jint)
                    cli_send_relay_join(c, now_ms);
            }
        }

        /* Service outgoing UDP hole-punch bursts toward Host's pub & LAN endpoints */
        if (c->punch_remaining > 0 && now_ms >= c->punch_next_ms) {
            if (c->host_pub_ip != 0u && c->host_pub_port != 0u)
                cli_send_punch_to(c, c->host_pub_ip, c->host_pub_port, (uint8_t) HUB_RLY_PUNCH);
            if (c->host_lan_ip != 0u && c->host_lan_port != 0u
                && (c->host_lan_ip != c->host_pub_ip || c->host_lan_port != c->host_pub_port))
                cli_send_punch_to(c, c->host_lan_ip, c->host_lan_port, (uint8_t) HUB_RLY_PUNCH);
            c->punch_remaining--;
            c->punch_next_ms = now_ms + 100ULL;
        }

        /* Instant relay fallback if direct UDP hasn't connected within 450ms */
        if (c->state != HUB_STATE_CONNECTED && c->state != HUB_STATE_REJECTED
            && !c->via_relay && c->relay && c->relay_session_id != 0u
            && (now_ms - c->connect_start_ms) >= HUB_CLI_RLY_FALLBACK_MS) {
            c->via_relay      = 1;
            c->transport_mode = HUB_XPORT_RELAYED;
            cli_send_hello(c, now_ms);
        }

        /* Periodic keepalive / reconnect / direct-drop relay fallback */
        if (c->state == HUB_STATE_CONNECTED) {
            if (!c->via_relay && c->relay && c->relay_session_id != 0u
                && (now_ms - c->last_direct_rx_ms) >= HUB_CLI_DIR_DROP_MS) {
                /* Direct P2P path stalled (e.g. NAT rebind): fall back seamlessly to relay */
                c->via_relay      = 1;
                c->transport_mode = HUB_XPORT_RELAYED;
                cli_send_ping(c, now_ms);
                cli_sync_status(c, 0);
            } else if ((now_ms - c->last_rx_ms) > HUB_CLI_TIMEOUT_MS) {
                c->state    = HUB_STATE_CONNECTING;
                c->peer_id  = 0;
                c->is_admin = 0;
                cli_set_hub_link_down(c, 1, now_ms);
                cli_sync_status(c, 1);
                cli_send_hello(c, now_ms);
            } else if ((now_ms - c->last_ping_ms) >= HUB_CLI_PING_MS) {
                cli_send_ping(c, now_ms);
            }
        } else if (c->state == HUB_STATE_CONNECTING || c->state == HUB_STATE_DISCONNECTED) {
            if ((c->hostport[0] != '\0' || (c->via_relay && c->relay_session_id != 0u))
                && (now_ms - c->last_hello_ms) >= HUB_CLI_HELLO_MS)
                cli_send_hello(c, now_ms);
        }
    }

    if (c->state == HUB_STATE_CONNECTED)
        cli_send_sealed(c, HUB_MSG_LEAVE, NULL, 0);
    if (c->relay) {
        net_hub_relay_link_destroy(c->relay);
        c->relay = NULL;
    }
}

static void net_hub_client_close(void *priv);

static void *
net_hub_client_init(const netcard_t *card, const uint8_t *mac_addr, void *priv, char *netdrv_errbuf)
{
    const netcard_conf_t *conf = (const netcard_conf_t *) priv;
    net_hub_client_t     *c    = (net_hub_client_t *) calloc(1, sizeof(net_hub_client_t));
    if (!c)
        return NULL;

    c->sock     = HUB_CLI_INVALID_SOCK;
    c->card     = (netcard_t *) card;
    c->card_num = card->card_num;
    memcpy(c->mac_addr, mac_addr, 6);
    c->lock = thread_create_mutex();

    if (conf) {
        snprintf(c->hostport, sizeof(c->hostport), "%.*s", (int) (sizeof(c->hostport) - 1), conf->nrs_hostname);
        snprintf(c->secret, sizeof(c->secret), "%.*s", (int) (sizeof(c->secret) - 1), conf->secret);
        snprintf(c->admin_key, sizeof(c->admin_key), "%.*s", (int) (sizeof(c->admin_key) - 1), conf->nrs_admin_key);
        snprintf(c->nick, sizeof(c->nick), "%.*s", (int) (sizeof(c->nick) - 1), conf->nrs_nick[0] ? conf->nrs_nick : "Player");
        snprintf(c->relay_url, sizeof(c->relay_url), "%.*s", (int) (sizeof(c->relay_url) - 1), conf->nrs_relay);
        snprintf(c->room_id_hex, sizeof(c->room_id_hex), "%.*s", (int) (sizeof(c->room_id_hex) - 1), conf->nrs_room_id);
        c->want_encrypt = conf->nrs_encrypt ? 1u : 0u;
    } else {
        snprintf(c->nick, sizeof(c->nick), "Player");
    }

    c->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (c->sock == HUB_CLI_INVALID_SOCK) {
        snprintf(netdrv_errbuf, NET_DRV_ERRBUF_SIZE, "Could not create UDP socket for Remote Switch");
        net_hub_client_close(c);
        return NULL;
    }

    int buf_sz = 512 * 1024;
    setsockopt(c->sock, SOL_SOCKET, SO_RCVBUF, (const char *) &buf_sz, sizeof(buf_sz));
    setsockopt(c->sock, SOL_SOCKET, SO_SNDBUF, (const char *) &buf_sz, sizeof(buf_sz));

    /* Bind to ephemeral local port */
    struct sockaddr_in bind_sa;
    memset(&bind_sa, 0, sizeof(bind_sa));
    bind_sa.sin_family      = AF_INET;
    bind_sa.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_sa.sin_port        = 0;
    if (bind(c->sock, (struct sockaddr *) &bind_sa, sizeof(bind_sa)) != 0) {
        snprintf(netdrv_errbuf, NET_DRV_ERRBUF_SIZE, "Could not bind UDP socket for Remote Switch");
        net_hub_client_close(c);
        return NULL;
    }

    for (int i = 0; i < HUB_CLI_TX_BATCH; i++)
        c->pkt_tx_v[i].data = (uint8_t *) calloc(1, NET_MAX_FRAME);
    c->pkt_rx.data = (uint8_t *) calloc(1, NET_MAX_FRAME);

    net_event_init(&c->tx_event);
    net_event_init(&c->ctrl_event);
    net_event_init(&c->stop_event);
#ifdef _WIN32
    c->sock_event = CreateEvent(NULL, FALSE, FALSE, NULL);
#endif

    hub_reg_lock_acquire();
    if (c->card_num >= 0 && c->card_num < NET_CONF_MAX)
        g_hub_clients[c->card_num] = c;
    hub_reg_lock_release();

    c->poll_tid = thread_create_named(net_hub_client_thread, c, "net_hub_cli");
    return c;
}

static void
net_hub_client_close(void *priv)
{
    if (!priv)
        return;
    net_hub_client_t *c = (net_hub_client_t *) priv;

    hub_reg_lock_acquire();
    if (c->card_num >= 0 && c->card_num < NET_CONF_MAX && g_hub_clients[c->card_num] == c)
        g_hub_clients[c->card_num] = NULL;
    hub_reg_lock_release();

    if (c->poll_tid) {
        net_event_set(&c->stop_event);
        thread_wait(c->poll_tid);
        c->poll_tid = NULL;
    }
    if (c->card)
        c->card->hub_link_down = 0;

#ifdef _WIN32
    if (c->sock_event)
        CloseHandle(c->sock_event);
#endif
    if (c->sock != HUB_CLI_INVALID_SOCK)
        hub_cli_close_sock(c->sock);

    net_event_close(&c->tx_event);
    net_event_close(&c->ctrl_event);
    net_event_close(&c->stop_event);
    if (c->lock)
        thread_close_mutex(c->lock);

    for (int i = 0; i < HUB_CLI_TX_BATCH; i++)
        free(c->pkt_tx_v[i].data);
    free(c->pkt_rx.data);
    free(c);
}

const netdrv_t net_hub_client_drv = {
    .notify_in = &net_hub_client_in_available,
    .init      = &net_hub_client_init,
    .close     = &net_hub_client_close,
    .priv      = NULL
};

/* ------------------------------------------------------------------ */
/* Live UI Bridge API (called from Qt Virtual Hub dialog)              */
/* ------------------------------------------------------------------ */
int
net_hub_client_get_status(int card_num, hub_client_status_t *out)
{
    if (!out || card_num < 0 || card_num >= NET_CONF_MAX)
        return 0;
    memset(out, 0, sizeof(*out));

    hub_reg_lock_acquire();
    net_hub_client_t *c = g_hub_clients[card_num];
    if (c) {
        thread_wait_mutex(c->lock);
        *out = c->status;
        thread_release_mutex(c->lock);
    }
    hub_reg_lock_release();
    return out->active;
}

int
net_hub_client_send_admin(int card_num, uint8_t cmd, uint8_t target_peer_id)
{
    if (card_num < 0 || card_num >= NET_CONF_MAX)
        return 0;
    int ok = 0;
    hub_reg_lock_acquire();
    net_hub_client_t *c = g_hub_clients[card_num];
    if (c) {
        thread_wait_mutex(c->lock);
        c->admin_req.pending = 1;
        c->admin_req.cmd     = cmd;
        c->admin_req.target  = target_peer_id;
        thread_release_mutex(c->lock);
        net_event_set(&c->ctrl_event);
        ok = 1;
    }
    hub_reg_lock_release();
    return ok;
}

int
net_hub_client_replug_cable(int card_num)
{
    if (card_num < 0 || card_num >= NET_CONF_MAX)
        return 0;
    int ok = 0;
    hub_reg_lock_acquire();
    net_hub_client_t *c = g_hub_clients[card_num];
    if (c) {
        thread_wait_mutex(c->lock);
        c->replug_pending = 1;
        thread_release_mutex(c->lock);
        net_event_set(&c->ctrl_event);
        ok = 1;
    }
    hub_reg_lock_release();
    return ok;
}

int
net_hub_client_reconfigure_ex(int card_num, const char *hostport, const char *secret,
                              const char *admin_key, const char *nick, uint8_t encrypt,
                              const char *relay_url, const char *room_id_hex)
{
    if (card_num < 0 || card_num >= NET_CONF_MAX)
        return 0;

    /* Update persistent in-memory config so config_save() writes it cleanly */
    if (hostport)
        snprintf(net_cards_conf[card_num].nrs_hostname, sizeof(net_cards_conf[card_num].nrs_hostname), "%s", hostport);
    if (secret)
        snprintf(net_cards_conf[card_num].secret, sizeof(net_cards_conf[card_num].secret), "%s", secret);
    if (admin_key)
        snprintf(net_cards_conf[card_num].nrs_admin_key, sizeof(net_cards_conf[card_num].nrs_admin_key), "%s", admin_key);
    if (nick && nick[0] != '\0')
        snprintf(net_cards_conf[card_num].nrs_nick, sizeof(net_cards_conf[card_num].nrs_nick), "%s", nick);
    if (relay_url)
        snprintf(net_cards_conf[card_num].nrs_relay, sizeof(net_cards_conf[card_num].nrs_relay), "%s", relay_url);
    if (room_id_hex)
        snprintf(net_cards_conf[card_num].nrs_room_id, sizeof(net_cards_conf[card_num].nrs_room_id), "%s", room_id_hex);
    net_cards_conf[card_num].nrs_encrypt = encrypt ? 1u : 0u;

    int ok = 0;
    hub_reg_lock_acquire();
    net_hub_client_t *c = g_hub_clients[card_num];
    if (c) {
        thread_wait_mutex(c->lock);
        if (hostport)
            snprintf(c->hostport, sizeof(c->hostport), "%s", hostport);
        if (secret)
            snprintf(c->secret, sizeof(c->secret), "%s", secret);
        if (admin_key)
            snprintf(c->admin_key, sizeof(c->admin_key), "%s", admin_key);
        if (nick && nick[0] != '\0')
            snprintf(c->nick, sizeof(c->nick), "%s", nick);
        if (relay_url)
            snprintf(c->relay_url, sizeof(c->relay_url), "%s", relay_url);
        if (room_id_hex)
            snprintf(c->room_id_hex, sizeof(c->room_id_hex), "%s", room_id_hex);
        c->want_encrypt     = encrypt ? 1u : 0u;
        c->reconfig_pending = 1;
        thread_release_mutex(c->lock);
        net_event_set(&c->ctrl_event);
        ok = 1;
    }
    hub_reg_lock_release();
    return ok;
}

int
net_hub_client_reconfigure(int card_num, const char *hostport, const char *secret,
                           const char *admin_key, const char *nick, uint8_t encrypt)
{
    return net_hub_client_reconfigure_ex(card_num, hostport, secret, admin_key, nick, encrypt, "", "");
}
