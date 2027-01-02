/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Shared wire protocol for 86Box Guest Bridge (host <-> guest
 *          clipboard sync, file transfer, and active app reporting).
 */
#ifndef EMU_GUEST_BRIDGE_PROTO_H
#define EMU_GUEST_BRIDGE_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define GB_MAGIC_0          0x86u
#define GB_MAGIC_1          0x42u
#define GB_PROTO_VERSION    1u

#define GB_HDR_SIZE         8u
#define GB_CRC_SIZE         4u
#define GB_MAX_PAYLOAD      1024u
#define GB_MAX_FRAME        (GB_HDR_SIZE + GB_MAX_PAYLOAD + GB_CRC_SIZE)

#define GB_MAX_CLIP_BYTES   (256u * 1024u)
#define GB_MAX_FILE_BYTES   (64u * 1024u * 1024u)
#define GB_MAX_FILENAME     192u
#define GB_FILE_CHUNK_BYTES 960u
#define GB_CLIP_CHUNK_BYTES 960u

/* Capability flags exchanged in HELLO / HELLO_ACK. */
#define GB_CAP_CLIPBOARD    (1u << 0)
#define GB_CAP_FILE_OUTBOX  (1u << 1)
#define GB_CAP_FILE_INBOX   (1u << 2)
#define GB_CAP_APP_PRESENCE (1u << 3)

/* Wire message types. */
enum {
    GB_MSG_HELLO      = 0x01, /* Guest -> Host: u32 caps + UTF-8 guest_info */
    GB_MSG_HELLO_ACK  = 0x02, /* Host -> Guest: u32 caps + UTF-8 host_info  */
    GB_MSG_PING       = 0x03, /* Either: empty or u32 token                 */
    GB_MSG_PONG       = 0x04, /* Either: echoes PING payload                */

    GB_MSG_CLIP_BEGIN = 0x10, /* Either: u32 clip_id, u32 total_len, u32 crc32 */
    GB_MSG_CLIP_DATA  = 0x11, /* Either: u32 clip_id + UTF-8 chunk (seq=idx)   */
    GB_MSG_CLIP_END   = 0x12, /* Either: u32 clip_id, u32 crc32                */
    GB_MSG_CLIP_TEXT  = 0x13, /* Either: u32 clip_id + short UTF-8 (<=1020 B)  */

    GB_MSG_FILE_BEGIN = 0x20, /* Either: u32 file_id, u32 total_size + UTF-8 basename */
    GB_MSG_FILE_DATA  = 0x21, /* Either: u32 file_id + data bytes (seq=chunk_idx)     */
    GB_MSG_FILE_END   = 0x22, /* Either: u32 file_id, u32 crc32                       */
    GB_MSG_FILE_ACK   = 0x23, /* Either: u32 file_id, u16 ack_seq, u8 status, u8 rsv  */

    GB_MSG_APP_ACTIVE = 0x30  /* Guest -> Host: u8 flags, u8 exe_len, u8 title_len, u8 rsv + exe + title */
};

/* GB_MSG_FILE_ACK status codes. */
enum {
    GB_STATUS_OK        = 0,
    GB_STATUS_DISABLED  = 1,
    GB_STATUS_BAD_NAME  = 2,
    GB_STATUS_TOO_LARGE = 3,
    GB_STATUS_IO_ERR    = 4,
    GB_STATUS_CRC_ERR   = 5,
    GB_STATUS_SEQ_ERR   = 6,
    GB_STATUS_BUSY      = 7
};

static inline void
gb_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) ((v >> 8) & 0xffu);
}

static inline void
gb_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) ((v >> 8) & 0xffu);
    p[2] = (uint8_t) ((v >> 16) & 0xffu);
    p[3] = (uint8_t) ((v >> 24) & 0xffu);
}

static inline uint16_t
gb_get_u16(const uint8_t *p)
{
    return (uint16_t) p[0] | ((uint16_t) p[1] << 8);
}

static inline uint32_t
gb_get_u32(const uint8_t *p)
{
    return (uint32_t) p[0]
           | ((uint32_t) p[1] << 8)
           | ((uint32_t) p[2] << 16)
           | ((uint32_t) p[3] << 24);
}

static inline uint32_t
gb_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    static const uint32_t lut[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
    };

    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc = (crc >> 4) ^ lut[(crc ^ data[i]) & 0x0fu];
        crc = (crc >> 4) ^ lut[(crc ^ (data[i] >> 4)) & 0x0fu];
    }
    return ~crc;
}

static inline uint32_t
gb_crc32(const uint8_t *data, size_t len)
{
    return gb_crc32_update(0u, data, len);
}

static inline int
gb_msg_type_valid(uint8_t t)
{
    switch (t) {
        case GB_MSG_HELLO:
        case GB_MSG_HELLO_ACK:
        case GB_MSG_PING:
        case GB_MSG_PONG:
        case GB_MSG_CLIP_BEGIN:
        case GB_MSG_CLIP_DATA:
        case GB_MSG_CLIP_END:
        case GB_MSG_CLIP_TEXT:
        case GB_MSG_FILE_BEGIN:
        case GB_MSG_FILE_DATA:
        case GB_MSG_FILE_END:
        case GB_MSG_FILE_ACK:
        case GB_MSG_APP_ACTIVE:
            return 1;
        default:
            return 0;
    }
}

/* Encode one framed packet into out[GB_MAX_FRAME]. Returns total byte length, or 0 on error. */
static inline size_t
gb_frame_encode(uint8_t *out, uint8_t msg_type, uint16_t seq, const uint8_t *payload, uint16_t payload_len)
{
    if (!out || (payload_len > GB_MAX_PAYLOAD))
        return 0;
    out[0] = GB_MAGIC_0;
    out[1] = GB_MAGIC_1;
    out[2] = GB_PROTO_VERSION;
    out[3] = msg_type;
    gb_put_u16(&out[4], seq);
    gb_put_u16(&out[6], payload_len);
    for (uint16_t i = 0; i < payload_len; i++)
        out[GB_HDR_SIZE + i] = payload[i];
    const uint32_t crc = gb_crc32(out, (size_t) GB_HDR_SIZE + (size_t) payload_len);
    gb_put_u32(&out[GB_HDR_SIZE + payload_len], crc);
    return (size_t) GB_HDR_SIZE + (size_t) payload_len + (size_t) GB_CRC_SIZE;
}

typedef struct gb_rx_parser_t {
    uint8_t  buf[GB_MAX_FRAME];
    uint16_t pos;
    uint16_t expect;
    uint8_t  msg_type;
    uint16_t seq;
    uint16_t payload_len;
} gb_rx_parser_t;

static inline void
gb_rx_reset(gb_rx_parser_t *p)
{
    p->pos         = 0;
    p->expect      = 0;
    p->msg_type    = 0;
    p->seq         = 0;
    p->payload_len = 0;
}

/* Feed one byte into the streaming frame parser.
   Returns 1 when a complete CRC-verified frame is ready in p->buf[GB_HDR_SIZE .. GB_HDR_SIZE + p->payload_len - 1]. */
static inline int
gb_rx_feed(gb_rx_parser_t *p, uint8_t b)
{
    if (p->pos == 0) {
        if (b == GB_MAGIC_0) {
            p->buf[0] = b;
            p->pos    = 1;
        }
        return 0;
    }
    if (p->pos == 1) {
        if (b == GB_MAGIC_1) {
            p->buf[1] = b;
            p->pos    = 2;
        } else if (b == GB_MAGIC_0) {
            p->buf[0] = b;
            p->pos    = 1;
        } else {
            p->pos = 0;
        }
        return 0;
    }
    if (p->pos == 2) {
        if (b != GB_PROTO_VERSION) {
            p->pos = (b == GB_MAGIC_0) ? 1 : 0;
            if (p->pos)
                p->buf[0] = b;
            return 0;
        }
        p->buf[2] = b;
        p->pos    = 3;
        return 0;
    }
    if (p->pos == 3) {
        if (!gb_msg_type_valid(b)) {
            p->pos = (b == GB_MAGIC_0) ? 1 : 0;
            if (p->pos)
                p->buf[0] = b;
            return 0;
        }
        p->buf[3] = b;
        p->pos    = 4;
        return 0;
    }

    p->buf[p->pos++] = b;
    if (p->pos == GB_HDR_SIZE) {
        const uint16_t plen = gb_get_u16(&p->buf[6]);
        if (plen > GB_MAX_PAYLOAD) {
            p->pos = 0;
            return 0;
        }
        p->msg_type    = p->buf[3];
        p->seq         = gb_get_u16(&p->buf[4]);
        p->payload_len = plen;
        p->expect      = (uint16_t) (GB_HDR_SIZE + plen + GB_CRC_SIZE);
        return 0;
    }

    if ((p->expect > 0) && (p->pos >= p->expect)) {
        const size_t   body_len = (size_t) GB_HDR_SIZE + (size_t) p->payload_len;
        const uint32_t want_crc = gb_get_u32(&p->buf[body_len]);
        const uint32_t got_crc  = gb_crc32(p->buf, body_len);
        p->pos                  = 0;
        p->expect               = 0;
        return (want_crc == got_crc) ? 1 : 0;
    }

    return 0;
}

#endif /* EMU_GUEST_BRIDGE_PROTO_H */
