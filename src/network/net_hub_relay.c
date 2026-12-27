/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Zero-knowledge Rendezvous (UDP hole-punch signaling) and
 *          Encrypted Relay Server supporting both raw UDP and RFC 6455
 *          WebSockets (designed for direct VPS or Tailscale Funnel TLS
 *          termination). Never sees room keys or plaintext LAN frames.
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <windows.h>
typedef SOCKET rly_sock_t;
#    define RLY_INVALID_SOCK INVALID_SOCKET
#    define rly_close_sock(s) closesocket(s)
#else
#    include <errno.h>
#    include <fcntl.h>
#    include <poll.h>
#    include <time.h>
#    include <unistd.h>
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <sys/socket.h>
typedef int rly_sock_t;
#    define RLY_INVALID_SOCK (-1)
#    define rly_close_sock(s) close(s)
#endif

#include <86box/net_hub.h>

#define RLY_MAX_ROOMS       64u
#define RLY_MAX_SESSIONS    256u
#define RLY_MAX_WS_CLIENTS  128u
#define RLY_ROOM_TTL_MS     60000ULL
#define RLY_SESS_TTL_MS     60000ULL
#define RLY_WS_RX_CAP       4096u

typedef struct rly_ep_t {
    int                is_ws;
    struct sockaddr_in udp_addr;
    int                ws_slot;
    uint32_t           ws_gen;
} rly_ep_t;

typedef struct rly_room_t {
    int      active;
    uint8_t  room_id[HUB_ROOM_ID_LEN];
    uint8_t  host_token[HUB_HOST_TOKEN_LEN];
    rly_ep_t host_ep;
    uint32_t host_pub_ip;   /* host byte order */
    uint16_t host_pub_port; /* host byte order */
    uint32_t host_lan_ip;
    uint16_t host_lan_port;
    uint64_t last_ms;
} rly_room_t;

typedef struct rly_session_t {
    int      active;
    uint32_t session_id;
    uint8_t  room_id[HUB_ROOM_ID_LEN];
    uint8_t  client_nonce[8];
    rly_ep_t client_ep;
    uint32_t client_pub_ip;
    uint16_t client_pub_port;
    uint32_t client_lan_ip;
    uint16_t client_lan_port;
    uint64_t last_ms;
} rly_session_t;

typedef struct rly_ws_client_t {
    int        active;
    int        upgraded;
    uint32_t   gen;
    rly_sock_t sock;
    uint32_t   peer_ip;   /* host byte order */
    uint16_t   peer_port; /* host byte order */
    uint64_t   last_ms;
    uint8_t    rx_buf[RLY_WS_RX_CAP];
    size_t     rx_len;
} rly_ws_client_t;

struct net_hub_relay_t {
    hub_relay_cfg_t cfg;
    rly_sock_t      udp_sock;
    rly_sock_t      ws_listen_sock;
    uint16_t        bound_udp_port;
    uint16_t        bound_ws_port;
    uint32_t        next_sess_id;
    uint32_t        next_ws_gen;
    rly_room_t      rooms[RLY_MAX_ROOMS];
    rly_session_t   sessions[RLY_MAX_SESSIONS];
    rly_ws_client_t ws_clients[RLY_MAX_WS_CLIENTS];
};

static uint64_t
rly_now_ms(void)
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
rly_rd16_be(const uint8_t *p)
{
    return (uint16_t) (((uint16_t) p[0] << 8) | (uint16_t) p[1]);
}

static inline void
rly_wr16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) (v & 0xffu);
}

static inline uint32_t
rly_rd32_be(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
        | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static inline void
rly_wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) ((v >> 16) & 0xffu);
    p[2] = (uint8_t) ((v >> 8) & 0xffu);
    p[3] = (uint8_t) (v & 0xffu);
}

static int
rly_set_nonblock(rly_sock_t s)
{
#ifdef _WIN32
    u_long mode = 1UL;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0)
        return 0;
    return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static const char *
rly_strcasestr(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i]))
            i++;
        if (i == nlen)
            return p;
    }
    return NULL;
}

static int
rly_ep_eq(const rly_ep_t *a, const rly_ep_t *b)
{
    if (a->is_ws != b->is_ws)
        return 0;
    if (a->is_ws)
        return a->ws_slot == b->ws_slot && a->ws_gen == b->ws_gen;
    return a->udp_addr.sin_addr.s_addr == b->udp_addr.sin_addr.s_addr
        && a->udp_addr.sin_port == b->udp_addr.sin_port;
}

static void
rly_ws_close_client(net_hub_relay_t *rly, int slot)
{
    if (slot < 0 || slot >= (int) RLY_MAX_WS_CLIENTS)
        return;
    rly_ws_client_t *wc = &rly->ws_clients[slot];
    if (!wc->active)
        return;
    if (wc->sock != RLY_INVALID_SOCK) {
        rly_close_sock(wc->sock);
        wc->sock = RLY_INVALID_SOCK;
    }
    wc->active   = 0;
    wc->upgraded = 0;
    wc->rx_len   = 0;
}

/* Server -> Client unmasked RFC 6455 binary/control frame */
static int
rly_ws_send_raw(net_hub_relay_t *rly, int slot, uint32_t gen, uint8_t opcode,
                const uint8_t *payload, size_t len)
{
    if (slot < 0 || slot >= (int) RLY_MAX_WS_CLIENTS || len > HUB_MAX_RELAY_PACKET)
        return 0;
    rly_ws_client_t *wc = &rly->ws_clients[slot];
    if (!wc->active || !wc->upgraded || wc->gen != gen || wc->sock == RLY_INVALID_SOCK)
        return 0;

    uint8_t frame[4 + HUB_MAX_RELAY_PACKET];
    size_t  hdr  = 0;
    frame[hdr++] = (uint8_t) (0x80u | (opcode & 0x0fu));
    if (len < 126u) {
        frame[hdr++] = (uint8_t) len;
    } else {
        frame[hdr++] = 126u;
        rly_wr16_be(frame + hdr, (uint16_t) len);
        hdr += 2u;
    }
    if (len > 0u)
        memcpy(frame + hdr, payload, len);

    size_t total = hdr + len;
    size_t sent  = 0;
    while (sent < total) {
        int n = (int) send(wc->sock, (const char *) (frame + sent), (int) (total - sent), 0);
        if (n <= 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK)
                return 0;
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
#endif
            rly_ws_close_client(rly, slot);
            return 0;
        }
        sent += (size_t) n;
    }
    return 1;
}

static void
rly_send_ep(net_hub_relay_t *rly, const rly_ep_t *ep, const uint8_t *msg, size_t len)
{
    if (ep->is_ws) {
        rly_ws_send_raw(rly, ep->ws_slot, ep->ws_gen, 0x02u, msg, len);
    } else if (rly->udp_sock != RLY_INVALID_SOCK) {
        sendto(rly->udp_sock, (const char *) msg, (int) len, 0,
               (const struct sockaddr *) &ep->udp_addr, (socklen_t) sizeof(ep->udp_addr));
    }
}

static rly_room_t *
rly_find_room(net_hub_relay_t *rly, const uint8_t room_id[HUB_ROOM_ID_LEN])
{
    for (uint32_t i = 0; i < rly->cfg.max_rooms; i++) {
        if (rly->rooms[i].active && memcmp(rly->rooms[i].room_id, room_id, HUB_ROOM_ID_LEN) == 0)
            return &rly->rooms[i];
    }
    return NULL;
}

static void
rly_handle_msg(net_hub_relay_t *rly, const rly_ep_t *from, const uint8_t *buf, size_t len, uint64_t now_ms)
{
    if (len < 12u)
        return;

    uint8_t mtype = buf[0];

    if (mtype == HUB_RLY_REGISTER) {
        /* [0x80, ver(1), flags(1), 0, room_id(8), host_token(16), pub_ip(4), pub_port(2), lan_ip(4), lan_port(2)] = 40B */
        if (len < 40u || buf[1] != (uint8_t) HUB_PROTO_VERSION)
            return;

        const uint8_t *rid   = buf + 4;
        const uint8_t *token = buf + 12;
        uint32_t       pub_i = rly_rd32_be(buf + 28);
        uint16_t       pub_p = rly_rd16_be(buf + 32);
        uint32_t       lan_i = rly_rd32_be(buf + 34);
        uint16_t       lan_p = rly_rd16_be(buf + 38);

        /* If registered via UDP and client didn't know its public endpoint, use observed UDP sockaddr */
        if (!from->is_ws && (pub_i == 0u || pub_p == 0u)) {
            pub_i = ntohl(from->udp_addr.sin_addr.s_addr);
            pub_p = ntohs(from->udp_addr.sin_port);
        }

        rly_room_t *rm = rly_find_room(rly, rid);
        if (rm) {
            if (!net_hub_ct_eq(rm->host_token, token, HUB_HOST_TOKEN_LEN))
                return; /* Reject spoofed hijack attempt */
        } else {
            for (uint32_t i = 0; i < rly->cfg.max_rooms; i++) {
                if (!rly->rooms[i].active) {
                    rm = &rly->rooms[i];
                    break;
                }
            }
            if (!rm)
                return;
            memset(rm, 0, sizeof(*rm));
            rm->active = 1;
            memcpy(rm->room_id, rid, HUB_ROOM_ID_LEN);
            memcpy(rm->host_token, token, HUB_HOST_TOKEN_LEN);
            if (!rly->cfg.quiet) {
                char rhex[HUB_ROOM_ID_LEN * 2 + 1];
                net_hub_room_id_to_hex(rid, rhex);
                printf("[relay] Room %s registered (%s, pub=%u.%u.%u.%u:%u)\n",
                       rhex, from->is_ws ? "WS" : "UDP",
                       (pub_i >> 24) & 0xffu, (pub_i >> 16) & 0xffu,
                       (pub_i >> 8) & 0xffu, pub_i & 0xffu, (unsigned) pub_p);
                fflush(stdout);
            }
        }

        rm->host_ep       = *from;
        rm->host_pub_ip   = pub_i;
        rm->host_pub_port = pub_p;
        rm->host_lan_ip   = lan_i;
        rm->host_lan_port = lan_p;
        rm->last_ms       = now_ms;

        /* Reply HUB_RLY_REGISTERED (18B): [0x81, status=0, 0, 0, room_id(8), mapped_ip(4), mapped_port(2)] */
        uint8_t rep[18];
        memset(rep, 0, sizeof(rep));
        rep[0] = (uint8_t) HUB_RLY_REGISTERED;
        rep[1] = 0u;
        memcpy(rep + 4, rid, HUB_ROOM_ID_LEN);
        uint32_t map_ip = (!from->is_ws) ? ntohl(from->udp_addr.sin_addr.s_addr) : pub_i;
        uint16_t map_pt = (!from->is_ws) ? ntohs(from->udp_addr.sin_port) : pub_p;
        rly_wr32_be(rep + 12, map_ip);
        rly_wr16_be(rep + 16, map_pt);
        rly_send_ep(rly, from, rep, sizeof(rep));
        return;
    }

    if (mtype == HUB_RLY_JOIN) {
        /* [0x82, ver(1), flags(1), 0, room_id(8), nonce(8), pub_ip(4), pub_port(2), lan_ip(4), lan_port(2)] = 32B */
        if (len < 32u || buf[1] != (uint8_t) HUB_PROTO_VERSION)
            return;

        const uint8_t *rid    = buf + 4;
        const uint8_t *cnonce = buf + 12;
        uint32_t       pub_i  = rly_rd32_be(buf + 20);
        uint16_t       pub_p  = rly_rd16_be(buf + 24);
        uint32_t       lan_i  = rly_rd32_be(buf + 26);
        uint16_t       lan_p  = rly_rd16_be(buf + 30);

        if (!from->is_ws && (pub_i == 0u || pub_p == 0u)) {
            pub_i = ntohl(from->udp_addr.sin_addr.s_addr);
            pub_p = ntohs(from->udp_addr.sin_port);
        }

        rly_room_t *rm = rly_find_room(rly, rid);
        if (!rm)
            return;

        /* Reuse existing session for same (room_id, client_ep or client_nonce) or allocate new */
        rly_session_t *sess = NULL;
        for (uint32_t i = 0; i < RLY_MAX_SESSIONS; i++) {
            if (rly->sessions[i].active
                && memcmp(rly->sessions[i].room_id, rid, HUB_ROOM_ID_LEN) == 0
                && (rly_ep_eq(&rly->sessions[i].client_ep, from)
                    || memcmp(rly->sessions[i].client_nonce, cnonce, 8u) == 0)) {
                sess = &rly->sessions[i];
                break;
            }
        }
        int is_new_sess = 0;
        if (!sess) {
            uint64_t oldest_ms = UINT64_MAX;
            int      oldest    = 0;
            for (uint32_t i = 0; i < RLY_MAX_SESSIONS; i++) {
                if (!rly->sessions[i].active) {
                    sess = &rly->sessions[i];
                    break;
                }
                if (rly->sessions[i].last_ms < oldest_ms) {
                    oldest_ms = rly->sessions[i].last_ms;
                    oldest    = (int) i;
                }
            }
            if (!sess)
                sess = &rly->sessions[oldest];
            memset(sess, 0, sizeof(*sess));
            sess->active     = 1;
            sess->session_id = ++rly->next_sess_id;
            if (sess->session_id == 0u)
                sess->session_id = ++rly->next_sess_id;
            memcpy(sess->room_id, rid, HUB_ROOM_ID_LEN);
            is_new_sess = 1;
        }

        memcpy(sess->client_nonce, cnonce, 8u);
        sess->client_ep       = *from;
        sess->client_pub_ip   = pub_i;
        sess->client_pub_port = pub_p;
        sess->client_lan_ip   = lan_i;
        sess->client_lan_port = lan_p;
        sess->last_ms         = now_ms;

        if (!rly->cfg.quiet && is_new_sess) {
            char rhex[HUB_ROOM_ID_LEN * 2 + 1];
            net_hub_room_id_to_hex(rid, rhex);
            printf("[relay] Peer joined room %s (sess=0x%08x, %s, pub=%u.%u.%u.%u:%u)\n",
                   rhex, sess->session_id, from->is_ws ? "WS" : "UDP",
                   (pub_i >> 24) & 0xffu, (pub_i >> 16) & 0xffu,
                   (pub_i >> 8) & 0xffu, pub_i & 0xffu, (unsigned) pub_p);
            fflush(stdout);
        }

        /* Send HUB_RLY_PEER_INFO (28B) to BOTH Host (role=0) and Client (role=1) */
        uint8_t to_host[28];
        memset(to_host, 0, sizeof(to_host));
        to_host[0] = (uint8_t) HUB_RLY_PEER_INFO;
        to_host[1] = 0u; /* for host: here is the joining client's endpoints */
        memcpy(to_host + 4, rid, HUB_ROOM_ID_LEN);
        rly_wr32_be(to_host + 12, sess->session_id);
        rly_wr32_be(to_host + 16, sess->client_pub_ip);
        rly_wr16_be(to_host + 20, sess->client_pub_port);
        rly_wr32_be(to_host + 22, sess->client_lan_ip);
        rly_wr16_be(to_host + 26, sess->client_lan_port);
        rly_send_ep(rly, &rm->host_ep, to_host, sizeof(to_host));

        uint8_t to_cli[28];
        memset(to_cli, 0, sizeof(to_cli));
        to_cli[0] = (uint8_t) HUB_RLY_PEER_INFO;
        to_cli[1] = 1u; /* for client: here is the host's endpoints */
        memcpy(to_cli + 4, rid, HUB_ROOM_ID_LEN);
        rly_wr32_be(to_cli + 12, sess->session_id);
        rly_wr32_be(to_cli + 16, rm->host_pub_ip);
        rly_wr16_be(to_cli + 20, rm->host_pub_port);
        rly_wr32_be(to_cli + 22, rm->host_lan_ip);
        rly_wr16_be(to_cli + 26, rm->host_lan_port);
        rly_send_ep(rly, from, to_cli, sizeof(to_cli));
        return;
    }

    if (mtype == HUB_RLY_DATA) {
        /* [0x86, dir(0=c2h,1=h2c), 0, 0, room_id(8), session_id(4), inner_pkt...] */
        if (len <= HUB_RLY_DATA_HDR_LEN || len > HUB_MAX_RELAY_PACKET)
            return;

        uint8_t        dir = buf[1];
        const uint8_t *rid = buf + 4;
        uint32_t       sid = rly_rd32_be(buf + 12);

        rly_room_t *rm = rly_find_room(rly, rid);
        if (!rm)
            return;

        rly_session_t *sess = NULL;
        for (uint32_t i = 0; i < RLY_MAX_SESSIONS; i++) {
            if (rly->sessions[i].active
                && rly->sessions[i].session_id == sid
                && memcmp(rly->sessions[i].room_id, rid, HUB_ROOM_ID_LEN) == 0) {
                sess = &rly->sessions[i];
                break;
            }
        }
        if (!sess)
            return;

        if (dir == 0u) {
            /* Client -> Host: verify sender matches session, forward verbatim to host */
            if (!rly_ep_eq(&sess->client_ep, from))
                return;
            sess->last_ms = now_ms;
            rm->last_ms   = now_ms;
            rly_send_ep(rly, &rm->host_ep, buf, len);
        } else if (dir == 1u) {
            /* Host -> Client: verify sender matches room host, forward verbatim to client */
            if (!rly_ep_eq(&rm->host_ep, from))
                return;
            sess->last_ms = now_ms;
            rm->last_ms   = now_ms;
            rly_send_ep(rly, &sess->client_ep, buf, len);
        }
    }
}

/* ------------------------------------------------------------------ */
/* HTTP / RFC 6455 WebSocket Server Framing                            */
/* ------------------------------------------------------------------ */
static void
rly_ws_process_client(net_hub_relay_t *rly, int slot, uint64_t now_ms)
{
    rly_ws_client_t *wc = &rly->ws_clients[slot];
    if (!wc->active)
        return;

    int n = (int) recv(wc->sock, (char *) (wc->rx_buf + wc->rx_len),
                       (int) (RLY_WS_RX_CAP - wc->rx_len), 0);
    if (n <= 0) {
#ifdef _WIN32
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
            return;
#else
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
#endif
        rly_ws_close_client(rly, slot);
        return;
    }
    wc->rx_len += (size_t) n;
    wc->last_ms = now_ms;

    if (!wc->upgraded) {
        /* Wait for end of HTTP headers */
        if (wc->rx_len >= RLY_WS_RX_CAP) {
            rly_ws_close_client(rly, slot);
            return;
        }
        wc->rx_buf[wc->rx_len] = '\0';
        char *hdr_end          = strstr((char *) wc->rx_buf, "\r\n\r\n");
        if (!hdr_end)
            return;

        size_t hdr_bytes = (size_t) (hdr_end - (char *) wc->rx_buf) + 4u;

        /* Simple /health endpoint for Docker & Tailscale Funnel healthchecks */
        if (strncmp((char *) wc->rx_buf, "GET /health", 11) == 0) {
            const char *ok_resp = "HTTP/1.1 200 OK\r\n"
                                  "Content-Type: text/plain\r\n"
                                  "Content-Length: 3\r\n"
                                  "Connection: close\r\n\r\n"
                                  "ok\n";
            send(wc->sock, ok_resp, (int) strlen(ok_resp), 0);
            rly_ws_close_client(rly, slot);
            return;
        }

        const char *kpos = rly_strcasestr((char *) wc->rx_buf, "Sec-WebSocket-Key:");
        if (!kpos || kpos > hdr_end) {
            const char *resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Type: text/plain\r\n"
                               "Content-Length: 23\r\n"
                               "Connection: close\r\n\r\n"
                               "86Box-hub relay online\n";
            send(wc->sock, resp, (int) strlen(resp), 0);
            rly_ws_close_client(rly, slot);
            return;
        }
        kpos += strlen("Sec-WebSocket-Key:");
        while (*kpos == ' ' || *kpos == '\t')
            kpos++;
        char   ws_key[64];
        size_t klen = 0;
        while (kpos[klen] && kpos[klen] != '\r' && kpos[klen] != '\n' && kpos[klen] != ' ' && klen + 1u < sizeof(ws_key)) {
            ws_key[klen] = kpos[klen];
            klen++;
        }
        ws_key[klen] = '\0';

        char cat[128];
        snprintf(cat, sizeof(cat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", ws_key);
        uint8_t sha[20];
        net_hub_sha1((const uint8_t *) cat, strlen(cat), sha);
        char accept_b64[48];
        net_hub_b64_std_encode(sha, sizeof(sha), accept_b64, sizeof(accept_b64));

        char resp[256];
        int  rlen = snprintf(resp, sizeof(resp),
                             "HTTP/1.1 101 Switching Protocols\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Accept: %s\r\n\r\n",
                             accept_b64);
        send(wc->sock, resp, rlen, 0);
        wc->upgraded = 1;

        if (wc->rx_len > hdr_bytes) {
            memmove(wc->rx_buf, wc->rx_buf + hdr_bytes, wc->rx_len - hdr_bytes);
            wc->rx_len -= hdr_bytes;
        } else {
            wc->rx_len = 0;
        }
    }

    /* Parse all complete WebSocket frames currently buffered */
    while (wc->active && wc->upgraded && wc->rx_len >= 2u) {
        uint8_t  opcode = wc->rx_buf[0] & 0x0fu;
        int      masked = !!(wc->rx_buf[1] & 0x80u);
        uint64_t plen   = (uint64_t) (wc->rx_buf[1] & 0x7fu);
        size_t   pos    = 2u;

        if (plen == 126u) {
            if (wc->rx_len < 4u)
                break;
            plen = rly_rd16_be(wc->rx_buf + 2);
            pos  = 4u;
        } else if (plen == 127u) {
            if (wc->rx_len < 10u)
                break;
            plen = ((uint64_t) rly_rd32_be(wc->rx_buf + 2) << 32) | rly_rd32_be(wc->rx_buf + 6);
            pos  = 10u;
        }

        if (plen > HUB_MAX_RELAY_PACKET) {
            rly_ws_close_client(rly, slot);
            return;
        }

        size_t need = pos + (masked ? 4u : 0u) + (size_t) plen;
        if (wc->rx_len < need)
            break;

        uint8_t mask[4] = { 0, 0, 0, 0 };
        if (masked) {
            memcpy(mask, wc->rx_buf + pos, 4u);
            pos += 4u;
        }

        uint8_t msg[HUB_MAX_RELAY_PACKET];
        if (plen > 0u) {
            memcpy(msg, wc->rx_buf + pos, (size_t) plen);
            if (masked) {
                for (size_t i = 0; i < (size_t) plen; i++)
                    msg[i] ^= mask[i & 3u];
            }
        }

        if (wc->rx_len > need) {
            memmove(wc->rx_buf, wc->rx_buf + need, wc->rx_len - need);
            wc->rx_len -= need;
        } else {
            wc->rx_len = 0;
        }

        if (opcode == 0x08u) {
            rly_ws_close_client(rly, slot);
            return;
        } else if (opcode == 0x09u) {
            rly_ws_send_raw(rly, slot, wc->gen, 0x0au, msg, (size_t) plen);
        } else if (opcode == 0x02u || opcode == 0x01u) {
            rly_ep_t ep;
            memset(&ep, 0, sizeof(ep));
            ep.is_ws   = 1;
            ep.ws_slot = slot;
            ep.ws_gen  = wc->gen;
            rly_handle_msg(rly, &ep, msg, (size_t) plen, now_ms);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Relay Server Lifecycle & Poll Loop                                  */
/* ------------------------------------------------------------------ */
net_hub_relay_t *
net_hub_relay_create(const hub_relay_cfg_t *cfg, char *errbuf, size_t errbuf_sz)
{
    if (!cfg || (cfg->udp_port == 0u && cfg->ws_port == 0u)) {
        if (errbuf && errbuf_sz > 0u)
            snprintf(errbuf, errbuf_sz, "At least one of UDP or WS port must be non-zero");
        return NULL;
    }

    net_hub_relay_t *rly = (net_hub_relay_t *) calloc(1, sizeof(net_hub_relay_t));
    if (!rly)
        return NULL;

    rly->cfg            = *cfg;
    rly->udp_sock       = RLY_INVALID_SOCK;
    rly->ws_listen_sock = RLY_INVALID_SOCK;
    if (rly->cfg.max_rooms == 0u || rly->cfg.max_rooms > RLY_MAX_ROOMS)
        rly->cfg.max_rooms = (uint16_t) RLY_MAX_ROOMS;
    for (uint32_t i = 0; i < RLY_MAX_WS_CLIENTS; i++)
        rly->ws_clients[i].sock = RLY_INVALID_SOCK;

    struct in_addr bind_ip;
    if (cfg->bind_addr[0] != '\0' && strcmp(cfg->bind_addr, "0.0.0.0") != 0) {
        if (inet_pton(AF_INET, cfg->bind_addr, &bind_ip) != 1)
            bind_ip.s_addr = htonl(INADDR_ANY);
    } else {
        bind_ip.s_addr = htonl(INADDR_ANY);
    }

    if (cfg->udp_port != 0u) {
        rly->udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (rly->udp_sock == RLY_INVALID_SOCK) {
            if (errbuf && errbuf_sz > 0u)
                snprintf(errbuf, errbuf_sz, "Could not create relay UDP socket");
            net_hub_relay_destroy(rly);
            return NULL;
        }
        int opt = 1;
#ifdef _WIN32
        setsockopt(rly->udp_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *) &opt, sizeof(opt));
#else
        setsockopt(rly->udp_sock, SOL_SOCKET, SO_REUSEADDR, (const char *) &opt, sizeof(opt));
#endif
        int buf_sz = 1024 * 1024;
        setsockopt(rly->udp_sock, SOL_SOCKET, SO_RCVBUF, (const char *) &buf_sz, sizeof(buf_sz));
        setsockopt(rly->udp_sock, SOL_SOCKET, SO_SNDBUF, (const char *) &buf_sz, sizeof(buf_sz));
        rly_set_nonblock(rly->udp_sock);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr   = bind_ip;
        sa.sin_port   = htons(cfg->udp_port);
        if (bind(rly->udp_sock, (struct sockaddr *) &sa, (socklen_t) sizeof(sa)) != 0) {
            if (errbuf && errbuf_sz > 0u)
                snprintf(errbuf, errbuf_sz, "Could not bind relay UDP port %u", (unsigned) cfg->udp_port);
            net_hub_relay_destroy(rly);
            return NULL;
        }
        socklen_t alen = sizeof(sa);
        if (getsockname(rly->udp_sock, (struct sockaddr *) &sa, &alen) == 0)
            rly->bound_udp_port = ntohs(sa.sin_port);
        else
            rly->bound_udp_port = cfg->udp_port;
    }

    if (cfg->ws_port != 0u) {
        rly->ws_listen_sock = socket(AF_INET, SOCK_STREAM, 0);
        if (rly->ws_listen_sock == RLY_INVALID_SOCK) {
            if (errbuf && errbuf_sz > 0u)
                snprintf(errbuf, errbuf_sz, "Could not create relay WS TCP socket");
            net_hub_relay_destroy(rly);
            return NULL;
        }
        int opt = 1;
        setsockopt(rly->ws_listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *) &opt, sizeof(opt));
        rly_set_nonblock(rly->ws_listen_sock);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr   = bind_ip;
        sa.sin_port   = htons(cfg->ws_port);
        if (bind(rly->ws_listen_sock, (struct sockaddr *) &sa, (socklen_t) sizeof(sa)) != 0
            || listen(rly->ws_listen_sock, 32) != 0) {
            if (errbuf && errbuf_sz > 0u)
                snprintf(errbuf, errbuf_sz, "Could not bind/listen relay WS TCP port %u", (unsigned) cfg->ws_port);
            net_hub_relay_destroy(rly);
            return NULL;
        }
        socklen_t alen = sizeof(sa);
        if (getsockname(rly->ws_listen_sock, (struct sockaddr *) &sa, &alen) == 0)
            rly->bound_ws_port = ntohs(sa.sin_port);
        else
            rly->bound_ws_port = cfg->ws_port;
    }

    return rly;
}

void
net_hub_relay_destroy(net_hub_relay_t *rly)
{
    if (!rly)
        return;
    for (int i = 0; i < (int) RLY_MAX_WS_CLIENTS; i++)
        rly_ws_close_client(rly, i);
    if (rly->udp_sock != RLY_INVALID_SOCK)
        rly_close_sock(rly->udp_sock);
    if (rly->ws_listen_sock != RLY_INVALID_SOCK)
        rly_close_sock(rly->ws_listen_sock);
    free(rly);
}

uint16_t
net_hub_relay_udp_port(const net_hub_relay_t *rly)
{
    return rly ? rly->bound_udp_port : 0u;
}

uint16_t
net_hub_relay_ws_port(const net_hub_relay_t *rly)
{
    return rly ? rly->bound_ws_port : 0u;
}

int
net_hub_relay_poll(net_hub_relay_t *rly, int timeout_ms)
{
    if (!rly)
        return -1;

#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    if (rly->udp_sock != RLY_INVALID_SOCK)
        FD_SET(rly->udp_sock, &rfds);
    if (rly->ws_listen_sock != RLY_INVALID_SOCK)
        FD_SET(rly->ws_listen_sock, &rfds);
    for (uint32_t i = 0; i < RLY_MAX_WS_CLIENTS; i++) {
        if (rly->ws_clients[i].active && rly->ws_clients[i].sock != RLY_INVALID_SOCK)
            FD_SET(rly->ws_clients[i].sock, &rfds);
    }
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int ready  = select(0, &rfds, NULL, NULL, (timeout_ms >= 0) ? &tv : NULL);
#else
    struct pollfd pfds[2 + RLY_MAX_WS_CLIENTS];
    int           pidx[2 + RLY_MAX_WS_CLIENTS];
    nfds_t        nfds = 0;
    if (rly->udp_sock != RLY_INVALID_SOCK) {
        pfds[nfds].fd      = rly->udp_sock;
        pfds[nfds].events  = POLLIN;
        pfds[nfds].revents = 0;
        pidx[nfds++]       = -1;
    }
    if (rly->ws_listen_sock != RLY_INVALID_SOCK) {
        pfds[nfds].fd      = rly->ws_listen_sock;
        pfds[nfds].events  = POLLIN;
        pfds[nfds].revents = 0;
        pidx[nfds++]       = -2;
    }
    for (int i = 0; i < (int) RLY_MAX_WS_CLIENTS; i++) {
        if (rly->ws_clients[i].active && rly->ws_clients[i].sock != RLY_INVALID_SOCK) {
            pfds[nfds].fd      = rly->ws_clients[i].sock;
            pfds[nfds].events  = POLLIN;
            pfds[nfds].revents = 0;
            pidx[nfds++]       = i;
        }
    }
    int ready = poll(pfds, nfds, timeout_ms);
#endif

    uint64_t now_ms = rly_now_ms();

    if (ready > 0) {
        /* 1. Drain UDP packets */
        if (rly->udp_sock != RLY_INVALID_SOCK) {
            for (int burst = 0; burst < 64; burst++) {
                uint8_t            buf[HUB_MAX_RELAY_PACKET];
                struct sockaddr_in from;
                socklen_t          flen = sizeof(from);
                int                n    = (int) recvfrom(rly->udp_sock, (char *) buf, (int) sizeof(buf), 0,
                                                         (struct sockaddr *) &from, &flen);
                if (n <= 0)
                    break;
                rly_ep_t ep;
                memset(&ep, 0, sizeof(ep));
                ep.is_ws    = 0;
                ep.udp_addr = from;
                rly_handle_msg(rly, &ep, buf, (size_t) n, now_ms);
            }
        }

        /* 2. Accept incoming WS TCP connections */
        if (rly->ws_listen_sock != RLY_INVALID_SOCK) {
            for (int a = 0; a < 8; a++) {
                struct sockaddr_in csa;
                socklen_t          clen = sizeof(csa);
                rly_sock_t         cs   = accept(rly->ws_listen_sock, (struct sockaddr *) &csa, &clen);
                if (cs == RLY_INVALID_SOCK)
                    break;
                int slot = -1;
                for (int i = 0; i < (int) RLY_MAX_WS_CLIENTS; i++) {
                    if (!rly->ws_clients[i].active) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    rly_close_sock(cs);
                    break;
                }
                int one = 1;
                setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (const char *) &one, sizeof(one));
                rly_set_nonblock(cs);
                rly_ws_client_t *wc = &rly->ws_clients[slot];
                memset(wc, 0, sizeof(*wc));
                wc->active    = 1;
                wc->gen       = ++rly->next_ws_gen;
                wc->sock      = cs;
                wc->peer_ip   = ntohl(csa.sin_addr.s_addr);
                wc->peer_port = ntohs(csa.sin_port);
                wc->last_ms   = now_ms;
            }
        }

        /* 3. Process readable WS clients */
#ifdef _WIN32
        for (int i = 0; i < (int) RLY_MAX_WS_CLIENTS; i++) {
            if (rly->ws_clients[i].active && FD_ISSET(rly->ws_clients[i].sock, &rfds))
                rly_ws_process_client(rly, i, now_ms);
        }
#else
        for (nfds_t k = 0; k < nfds; k++) {
            if (pidx[k] >= 0 && (pfds[k].revents & (POLLIN | POLLHUP | POLLERR)))
                rly_ws_process_client(rly, pidx[k], now_ms);
        }
#endif
    }

    /* Expire idle rooms, sessions, and dead WS connections */
    for (uint32_t i = 0; i < rly->cfg.max_rooms; i++) {
        if (rly->rooms[i].active && (now_ms - rly->rooms[i].last_ms) > RLY_ROOM_TTL_MS)
            rly->rooms[i].active = 0;
    }
    for (uint32_t i = 0; i < RLY_MAX_SESSIONS; i++) {
        if (rly->sessions[i].active && (now_ms - rly->sessions[i].last_ms) > RLY_SESS_TTL_MS)
            rly->sessions[i].active = 0;
    }
    for (int i = 0; i < (int) RLY_MAX_WS_CLIENTS; i++) {
        if (rly->ws_clients[i].active && (now_ms - rly->ws_clients[i].last_ms) > RLY_SESS_TTL_MS * 2ULL)
            rly_ws_close_client(rly, i);
    }

    return 0;
}
