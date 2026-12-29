/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Virtual Layer-2 Ethernet Hub protocol, crypto, invite codec,
 *          and shared hub/client interfaces.
 */
#ifndef EMU_NET_HUB_H
#define EMU_NET_HUB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HUB_PROTO_VERSION    1u
#define HUB_INVITE_V2        2u
#define HUB_DEFAULT_PORT     8086u
#define HUB_RELAY_UDP_PORT   8087u
#define HUB_RELAY_WS_PORT    8080u
#define HUB_MAX_PEERS        8u
#define HUB_NICK_MAX         24u
#define HUB_KEY_MAX          128u
#define HUB_HOST_MAX         128u
#define HUB_ROOM_ID_LEN      8u
#define HUB_HOST_TOKEN_LEN   16u
#define HUB_MAX_ETH_FRAME    1522u
#define HUB_NONCE_LEN        16u
#define HUB_TAG_LEN          16u
#define HUB_HDR_LEN          12u
#define HUB_RLY_DATA_HDR_LEN 16u
#define HUB_MAX_PACKET       (HUB_HDR_LEN + HUB_MAX_ETH_FRAME + HUB_TAG_LEN + 64u)
#define HUB_MAX_RELAY_PACKET (HUB_RLY_DATA_HDR_LEN + HUB_MAX_PACKET)
#define HUB_DHCP_MTU         1200u /* Fits cleanly inside Tailscale 1280-byte WireGuard MTU */

/* Hub capability / state flags */
#define HUB_FLAG_ENCRYPT     (1u << 0)
#define HUB_FLAG_DHCP        (1u << 1)
#define HUB_FLAG_LOCKED      (1u << 2)
#define HUB_FLAG_RELAY       (1u << 3)

/* Peer status flags */
#define HUB_PEER_ADMIN        (1u << 0)
#define HUB_PEER_MAC_CONFLICT (1u << 1)
#define HUB_PEER_SELF         (1u << 2)
#define HUB_PEER_RELAYED      (1u << 3)
#define HUB_PEER_P2P_PUNCHED  (1u << 4)

/* Client active transport path */
enum {
    HUB_XPORT_DIRECT      = 0,
    HUB_XPORT_P2P_PUNCHED = 1,
    HUB_XPORT_RELAYED     = 2
};

/* Packet types (1..11 = Hub<->Client protocol) */
enum {
    HUB_MSG_HELLO     = 1,
    HUB_MSG_CHALLENGE = 2,
    HUB_MSG_AUTH      = 3,
    HUB_MSG_WELCOME   = 4,
    HUB_MSG_REJECT    = 5,
    HUB_MSG_FRAME     = 6,
    HUB_MSG_PING      = 7,
    HUB_MSG_PONG      = 8,
    HUB_MSG_STATUS    = 9,
    HUB_MSG_ADMIN     = 10,
    HUB_MSG_LEAVE     = 11
};

/* Rendezvous, NAT hole-punching, and zero-knowledge relay message types (0x80..0x86) */
enum {
    HUB_RLY_REGISTER   = 0x80, /* Host -> Relay: [0x80, ver, flags, 0, room_id(8), token(16), pub_ip(4), pub_port(2), lan_ip(4), lan_port(2)] = 40B */
    HUB_RLY_REGISTERED = 0x81, /* Relay -> Host: [0x81, status, 0, 0, room_id(8), mapped_ip(4), mapped_port(2)] = 18B */
    HUB_RLY_JOIN       = 0x82, /* Client -> Relay: [0x82, ver, flags, 0, room_id(8), nonce(8), pub_ip(4), pub_port(2), lan_ip(4), lan_port(2)] = 32B */
    HUB_RLY_PEER_INFO  = 0x83, /* Relay -> Both: [0x83, role, 0, 0, room_id(8), sess_id(4), pub_ip(4), pub_port(2), lan_ip(4), lan_port(2)] = 28B */
    HUB_RLY_PUNCH      = 0x84, /* Peer <-> Peer: [0x84, role, 0, 0, room_id(8), sess_id(4)] = 16B */
    HUB_RLY_PUNCH_ACK  = 0x85, /* Peer <-> Peer: [0x85, role, 0, 0, room_id(8), sess_id(4)] = 16B */
    HUB_RLY_DATA       = 0x86  /* Both <-> Relay: [0x86, dir(0=c2h,1=h2c), 0, 0, room_id(8), sess_id(4), inner_pkt...] */
};

/* Relay transport URL schemes */
enum {
    HUB_RLY_SCHEME_NONE = 0,
    HUB_RLY_SCHEME_UDP  = 1,
    HUB_RLY_SCHEME_WS   = 2,
    HUB_RLY_SCHEME_WSS  = 3
};

/* Reject reasons */
enum {
    HUB_REJECT_BAD_VERSION = 1,
    HUB_REJECT_BAD_AUTH    = 2,
    HUB_REJECT_ROOM_FULL   = 3,
    HUB_REJECT_ROOM_LOCKED = 4,
    HUB_REJECT_KICKED      = 5
};

/* Admin commands */
enum {
    HUB_ADMIN_LOCK     = 1,
    HUB_ADMIN_UNLOCK   = 2,
    HUB_ADMIN_KICK     = 3,
    HUB_ADMIN_SHUTDOWN = 4
};

/* Client connection states */
enum {
    HUB_STATE_DISCONNECTED = 0,
    HUB_STATE_CONNECTING   = 1,
    HUB_STATE_CONNECTED    = 2,
    HUB_STATE_REJECTED     = 3
};

typedef struct hub_peer_status_t {
    uint8_t  peer_id;
    uint8_t  flags;
    uint16_t rtt_ms;
    uint8_t  mac[6];
    uint8_t  reserved[2];
    uint32_t dhcp_ip; /* host byte order, 0 if none */
    char     nick[HUB_NICK_MAX];
} hub_peer_status_t;

typedef struct hub_client_status_t {
    int               active;
    int               state;
    uint8_t           reject_reason;
    uint8_t           self_peer_id;
    uint8_t           is_admin;
    uint8_t           hub_flags;
    uint8_t           max_peers;
    uint8_t           peer_count;
    uint8_t           transport_mode; /* HUB_XPORT_* */
    uint8_t           relay_connected;
    uint16_t          self_rtt_ms;
    uint8_t           self_mac[6];
    uint32_t          self_dhcp_ip;
    uint64_t          tx_frames;
    uint64_t          rx_frames;
    char              remote_host[HUB_HOST_MAX];
    char              relay_url[HUB_HOST_MAX];
    hub_peer_status_t peers[HUB_MAX_PEERS];
} hub_client_status_t;

typedef struct hub_replay_t {
    uint64_t max_seq;
    uint64_t bitmap;
} hub_replay_t;

typedef struct hub_invite_t {
    uint8_t  version;
    char     host[HUB_HOST_MAX];
    uint16_t port;
    uint8_t  flags;
    char     key[HUB_KEY_MAX];
    char     relay[HUB_HOST_MAX];
    uint8_t  room_id[HUB_ROOM_ID_LEN];
} hub_invite_t;

typedef struct hub_nat_state_t {
    uint32_t lan_ip;          /* host byte order */
    uint16_t lan_port;
    uint32_t pub_ip;          /* host byte order, 0 if unknown */
    uint16_t pub_port;
    uint32_t gateway_ip;      /* host byte order */
    uint8_t  natpmp_mapped;
    uint8_t  upnp_mapped;
    uint8_t  stun_ok;
    uint8_t  symmetric_nat;
    uint16_t mapped_ext_port;
    char     upnp_ctrl_host[64];
    uint16_t upnp_ctrl_port;
    char     upnp_ctrl_path[256];
    char     upnp_service[96];
    char     summary[96];
} hub_nat_state_t;

/* Crypto, anti-replay & invite helpers (net_hub_crypto.c) */
int  net_hub_random_bytes(uint8_t *out, size_t len);
int  net_hub_generate_key(char *out, size_t out_sz);
void net_hub_sha3_mac(const uint8_t key[32], const uint8_t *hdr, size_t hdr_len,
                      const uint8_t *payload, size_t payload_len, uint8_t out_tag[16]);
void net_hub_derive_session_keys(const char *room_key, const uint8_t cnonce[16],
                                 const uint8_t hnonce[16], uint8_t k_c2h[32], uint8_t k_h2c[32]);
void net_hub_compute_auth_proof(const char *domain, const char *secret,
                                const uint8_t cnonce[16], const uint8_t hnonce[16],
                                const uint8_t *extra, size_t extra_len, uint8_t out[32]);
int  net_hub_ct_eq(const uint8_t *a, const uint8_t *b, size_t len);

void net_hub_chacha20_poly1305_seal(const uint8_t key[32], const uint8_t nonce[12],
                                    const uint8_t *aad, size_t aad_len,
                                    const uint8_t *plain, size_t len,
                                    uint8_t *cipher, uint8_t tag[16]);
int  net_hub_chacha20_poly1305_open(const uint8_t key[32], const uint8_t nonce[12],
                                    const uint8_t *aad, size_t aad_len,
                                    const uint8_t *cipher, size_t len,
                                    const uint8_t tag[16], uint8_t *plain);

void net_hub_make_nonce(uint8_t peer_id, uint8_t flags, uint64_t seq, uint8_t nonce[12]);
int  net_hub_seal_packet(const uint8_t key[32], uint8_t msg_type, uint8_t peer_id,
                         uint8_t flags, uint64_t seq, int encrypt,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *out_buf, size_t out_cap);
int  net_hub_open_packet(const uint8_t key[32], int encrypt,
                         const uint8_t *in_buf, size_t in_len,
                         uint8_t *out_type, uint8_t *out_peer_id, uint8_t *out_flags,
                         uint64_t *out_seq, uint8_t *out_payload, size_t out_cap);

int  net_hub_replay_check(const hub_replay_t *r, uint64_t seq);
void net_hub_replay_accept(hub_replay_t *r, uint64_t seq);

int  net_hub_invite_encode(const hub_invite_t *inv, char *out, size_t out_sz);
int  net_hub_invite_decode(const char *str, hub_invite_t *inv);
void net_hub_parse_hostport(const char *in, char *host_out, size_t host_sz, uint16_t *port_out);
void net_hub_room_id_to_hex(const uint8_t room_id[HUB_ROOM_ID_LEN], char out[HUB_ROOM_ID_LEN * 2 + 1]);
int  net_hub_hex_to_room_id(const char *hex, uint8_t room_id[HUB_ROOM_ID_LEN]);
void net_hub_sha1(const uint8_t *data, size_t len, uint8_t out[20]);
size_t net_hub_b64_std_encode(const uint8_t *in, size_t in_len, char *out, size_t out_sz);

/* NAT traversal (UPnP-IGD, NAT-PMP, RFC 5389 STUN) & Relay link transport (net_hub_nat.c) */
uint32_t net_hub_detect_lan_ip(void);
uint32_t net_hub_detect_gateway_ip(void);
int      net_hub_stun_probe(intptr_t udp_sock, const char *stun_host, uint16_t stun_port,
                            int timeout_ms, uint32_t *out_ip, uint16_t *out_port);
void     net_hub_nat_discover(intptr_t udp_sock, uint16_t local_port, int try_port_map,
                              int skip_stun, hub_nat_state_t *st);
void     net_hub_nat_renew(hub_nat_state_t *st);
void     net_hub_nat_unmap(hub_nat_state_t *st);

int      net_hub_relay_parse_url(const char *url, int *scheme_out, char *host_out, size_t host_sz,
                                 uint16_t *port_out, char *path_out, size_t path_sz);

typedef struct hub_relay_link_t hub_relay_link_t;

hub_relay_link_t *net_hub_relay_link_create(const char *url, intptr_t shared_udp_sock);
void              net_hub_relay_link_destroy(hub_relay_link_t *rl);
int               net_hub_relay_link_poll_connect(hub_relay_link_t *rl, uint64_t now_ms);
int               net_hub_relay_link_is_ready(const hub_relay_link_t *rl);
int               net_hub_relay_link_scheme(const hub_relay_link_t *rl);
int               net_hub_relay_link_matches_udp(const hub_relay_link_t *rl, uint32_t src_ip_host, uint16_t src_port_host);
int               net_hub_relay_link_send(hub_relay_link_t *rl, const uint8_t *msg, size_t len);
int               net_hub_relay_link_recv(hub_relay_link_t *rl, uint8_t *out, size_t out_cap);

/* Standalone Hub Core (net_hub_core.c) */
typedef struct hub_server_cfg_t {
    char     bind_addr[64];
    uint16_t port;
    uint8_t  max_peers;
    uint8_t  encrypt;
    uint8_t  dhcp_enabled;
    uint8_t  auto_nat;
    uint8_t  skip_stun; /* For offline/loopback automated testing */
    uint8_t  quiet;
    char     room_key[HUB_KEY_MAX];
    char     admin_key[HUB_KEY_MAX];
    char     relay_url[HUB_HOST_MAX];
    uint8_t  room_id[HUB_ROOM_ID_LEN];
    uint8_t  has_room_id;
} hub_server_cfg_t;

typedef struct net_hub_server_t net_hub_server_t;

net_hub_server_t *net_hub_server_create(const hub_server_cfg_t *cfg, char *errbuf, size_t errbuf_sz);
void              net_hub_server_destroy(net_hub_server_t *srv);
int               net_hub_server_poll(net_hub_server_t *srv, int timeout_ms);
int               net_hub_server_should_stop(const net_hub_server_t *srv);
void              net_hub_server_request_stop(net_hub_server_t *srv);
uint16_t          net_hub_server_port(const net_hub_server_t *srv);
const hub_nat_state_t *net_hub_server_nat(const net_hub_server_t *srv);
void              net_hub_server_room_id(const net_hub_server_t *srv, uint8_t out[HUB_ROOM_ID_LEN]);
int               net_hub_server_relay_registered(const net_hub_server_t *srv);
int               net_hub_server_peer_count(const net_hub_server_t *srv);
uint32_t          net_hub_server_public_ip(const net_hub_server_t *srv);
uint16_t          net_hub_server_public_port(const net_hub_server_t *srv);

/* Standalone Zero-Knowledge Rendezvous + Encrypted Relay Server (net_hub_relay.c) */
typedef struct hub_relay_cfg_t {
    char     bind_addr[64];
    uint16_t udp_port; /* 0 = disabled */
    uint16_t ws_port;  /* 0 = disabled */
    uint16_t max_rooms;
    uint8_t  quiet;
} hub_relay_cfg_t;

typedef struct net_hub_relay_t net_hub_relay_t;

net_hub_relay_t *net_hub_relay_create(const hub_relay_cfg_t *cfg, char *errbuf, size_t errbuf_sz);
void             net_hub_relay_destroy(net_hub_relay_t *rly);
int              net_hub_relay_poll(net_hub_relay_t *rly, int timeout_ms);
uint16_t         net_hub_relay_udp_port(const net_hub_relay_t *rly);
uint16_t         net_hub_relay_ws_port(const net_hub_relay_t *rly);

/* 86Box Remote Switch Client API (net_hub_client.c) */
int  net_hub_client_get_status(int card_num, hub_client_status_t *out);
int  net_hub_client_send_admin(int card_num, uint8_t cmd, uint8_t target_peer_id);
int  net_hub_client_replug_cable(int card_num);
int  net_hub_client_reconfigure(int card_num, const char *hostport, const char *secret,
                                const char *admin_key, const char *nick, uint8_t encrypt);
int  net_hub_client_reconfigure_ex(int card_num, const char *hostport, const char *secret,
                                   const char *admin_key, const char *nick, uint8_t encrypt,
                                   const char *relay_url, const char *room_id_hex);
const char *net_hub_reject_str(uint8_t reason);

#ifdef __cplusplus
}
#endif

#endif /* EMU_NET_HUB_H */
