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
#define HUB_DEFAULT_PORT     8086u
#define HUB_MAX_PEERS        8u
#define HUB_NICK_MAX         24u
#define HUB_KEY_MAX          128u
#define HUB_HOST_MAX         128u
#define HUB_MAX_ETH_FRAME    1522u
#define HUB_NONCE_LEN        16u
#define HUB_TAG_LEN          16u
#define HUB_HDR_LEN          12u
#define HUB_MAX_PACKET       (HUB_HDR_LEN + HUB_MAX_ETH_FRAME + HUB_TAG_LEN + 64u)
#define HUB_DHCP_MTU         1200u /* Fits cleanly inside Tailscale 1280-byte WireGuard MTU */

/* Hub capability / state flags */
#define HUB_FLAG_ENCRYPT     (1u << 0)
#define HUB_FLAG_DHCP        (1u << 1)
#define HUB_FLAG_LOCKED      (1u << 2)

/* Peer status flags */
#define HUB_PEER_ADMIN       (1u << 0)
#define HUB_PEER_MAC_CONFLICT (1u << 1)
#define HUB_PEER_SELF        (1u << 2)

/* Packet types */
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
    uint16_t          self_rtt_ms;
    uint8_t           self_mac[6];
    uint32_t          self_dhcp_ip;
    uint64_t          tx_frames;
    uint64_t          rx_frames;
    char              remote_host[HUB_HOST_MAX];
    hub_peer_status_t peers[HUB_MAX_PEERS];
} hub_client_status_t;

typedef struct hub_replay_t {
    uint64_t max_seq;
    uint64_t bitmap;
} hub_replay_t;

typedef struct hub_invite_t {
    char     host[HUB_HOST_MAX];
    uint16_t port;
    uint8_t  flags;
    char     key[HUB_KEY_MAX];
} hub_invite_t;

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

/* Standalone Hub Core (net_hub_core.c) */
typedef struct hub_server_cfg_t {
    char     bind_addr[64];
    uint16_t port;
    uint8_t  max_peers;
    uint8_t  encrypt;
    uint8_t  dhcp_enabled;
    uint8_t  quiet;
    char     room_key[HUB_KEY_MAX];
    char     admin_key[HUB_KEY_MAX];
} hub_server_cfg_t;

typedef struct net_hub_server_t net_hub_server_t;

net_hub_server_t *net_hub_server_create(const hub_server_cfg_t *cfg, char *errbuf, size_t errbuf_sz);
void              net_hub_server_destroy(net_hub_server_t *srv);
int               net_hub_server_poll(net_hub_server_t *srv, int timeout_ms);
int               net_hub_server_should_stop(const net_hub_server_t *srv);
void              net_hub_server_request_stop(net_hub_server_t *srv);
uint16_t          net_hub_server_port(const net_hub_server_t *srv);

/* 86Box Remote Switch Client API (net_hub_client.c) */
int  net_hub_client_get_status(int card_num, hub_client_status_t *out);
int  net_hub_client_send_admin(int card_num, uint8_t cmd, uint8_t target_peer_id);
int  net_hub_client_reconfigure(int card_num, const char *hostport, const char *secret,
                                const char *admin_key, const char *nick, uint8_t encrypt);
const char *net_hub_reject_str(uint8_t reason);

#ifdef __cplusplus
}
#endif

#endif /* EMU_NET_HUB_H */
