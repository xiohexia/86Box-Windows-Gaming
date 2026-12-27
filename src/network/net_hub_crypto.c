/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Virtual Layer-2 Ethernet Hub cryptography (RFC 8439
 *          ChaCha20-Poly1305 AEAD, SHA3-256 keyed MAC/KDF), sliding-window
 *          anti-replay, OS CSPRNG, and keyed invite codec.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>
#    include <bcrypt.h>
#else
#    include <fcntl.h>
#    include <unistd.h>
#endif

#include <shathree.h>
#include <86box/net_hub.h>

/* ------------------------------------------------------------------ */
/* Little-endian helpers & constant-time compare                       */
/* ------------------------------------------------------------------ */
static inline uint32_t
load32_le(const uint8_t *p)
{
    return (uint32_t) p[0]
        | ((uint32_t) p[1] << 8)
        | ((uint32_t) p[2] << 16)
        | ((uint32_t) p[3] << 24);
}

static inline void
store32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v & 0xffu);
    p[1] = (uint8_t) ((v >> 8) & 0xffu);
    p[2] = (uint8_t) ((v >> 16) & 0xffu);
    p[3] = (uint8_t) ((v >> 24) & 0xffu);
}

static inline uint64_t
load64_le(const uint8_t *p)
{
    return (uint64_t) load32_le(p) | ((uint64_t) load32_le(p + 4) << 32);
}

static inline void
store64_le(uint8_t *p, uint64_t v)
{
    store32_le(p, (uint32_t) (v & 0xffffffffu));
    store32_le(p + 4, (uint32_t) (v >> 32));
}

static inline uint32_t
rotl32(uint32_t v, unsigned int n)
{
    return (v << n) | (v >> (32u - n));
}

int
net_hub_ct_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++)
        diff |= (uint8_t) (a[i] ^ b[i]);
    return diff == 0;
}

/* ------------------------------------------------------------------ */
/* OS CSPRNG                                                           */
/* ------------------------------------------------------------------ */
int
net_hub_random_bytes(uint8_t *out, size_t len)
{
    if (!out || len == 0)
        return 1;
#ifdef _WIN32
    if (BCryptGenRandom(NULL, out, (ULONG) len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0)
        return 1;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t r = read(fd, out + got, len - got);
            if (r <= 0)
                break;
            got += (size_t) r;
        }
        close(fd);
        if (got == len)
            return 1;
    }
#endif
    /* Emergency fallback mixed with SHA3 if OS RNG fails */
    SHA3Context cx;
    uint64_t    seed = (uint64_t) time(NULL) ^ ((uint64_t) (uintptr_t) out << 13);
    size_t      pos  = 0;
    while (pos < len) {
        SHA3Init(&cx, 256);
        SHA3Update(&cx, (const unsigned char *) &seed, sizeof(seed));
        const uint8_t *d = SHA3Final(&cx);
        size_t         n = (len - pos < 32u) ? (len - pos) : 32u;
        memcpy(out + pos, d, n);
        pos += n;
        seed++;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* URL-safe Base64 (RFC 4648 section 5, no padding)                    */
/* ------------------------------------------------------------------ */
static const char b64u_enc[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static int
b64u_dec_val(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '-' || c == '+')
        return 62;
    if (c == '_' || c == '/')
        return 63;
    return -1;
}

static size_t
b64u_encode(const uint8_t *in, size_t in_len, char *out, size_t out_sz)
{
    size_t i = 0;
    size_t o = 0;
    while (i < in_len) {
        uint32_t v = (uint32_t) in[i++] << 16;
        int      n = 1;
        if (i < in_len) {
            v |= (uint32_t) in[i++] << 8;
            n = 2;
        }
        if (i < in_len) {
            v |= (uint32_t) in[i++];
            n = 3;
        }
        size_t need = (n == 1) ? 2u : ((n == 2) ? 3u : 4u);
        if (o + need >= out_sz)
            return 0;
        out[o++] = b64u_enc[(v >> 18) & 63u];
        out[o++] = b64u_enc[(v >> 12) & 63u];
        if (n >= 2)
            out[o++] = b64u_enc[(v >> 6) & 63u];
        if (n >= 3)
            out[o++] = b64u_enc[v & 63u];
    }
    if (o < out_sz)
        out[o] = '\0';
    return o;
}

static int
b64u_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len)
{
    uint32_t acc  = 0;
    int      bits = 0;
    size_t   o    = 0;

    for (const char *p = in; *p; p++) {
        if (*p == '=' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            continue;
        int v = b64u_dec_val((unsigned char) *p);
        if (v < 0)
            return 0;
        acc = (acc << 6) | (uint32_t) v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= out_cap)
                return 0;
            out[o++] = (uint8_t) ((acc >> bits) & 0xffu);
        }
    }
    *out_len = o;
    return 1;
}

int
net_hub_generate_key(char *out, size_t out_sz)
{
    uint8_t raw[16];
    if (out_sz < 23)
        return 0;
    net_hub_random_bytes(raw, sizeof(raw));
    return b64u_encode(raw, sizeof(raw), out, out_sz) > 0;
}

/* ------------------------------------------------------------------ */
/* SHA3-256 KDF & Keyed MAC (Keccak is immune to length-extension)     */
/* ------------------------------------------------------------------ */
void
net_hub_sha3_mac(const uint8_t key[32], const uint8_t *hdr, size_t hdr_len,
                 const uint8_t *payload, size_t payload_len, uint8_t out_tag[16])
{
    SHA3Context cx;
    uint8_t     len_le[8];
    store32_le(len_le, (uint32_t) hdr_len);
    store32_le(len_le + 4, (uint32_t) payload_len);

    SHA3Init(&cx, 256);
    SHA3Update(&cx, (const unsigned char *) "86hub-mac-v1", 12);
    SHA3Update(&cx, key, 32);
    SHA3Update(&cx, len_le, 8);
    if (hdr && hdr_len > 0)
        SHA3Update(&cx, hdr, (unsigned int) hdr_len);
    if (payload && payload_len > 0)
        SHA3Update(&cx, payload, (unsigned int) payload_len);
    const uint8_t *digest = SHA3Final(&cx);
    memcpy(out_tag, digest, 16);
}

void
net_hub_derive_session_keys(const char *room_key, const uint8_t cnonce[16],
                            const uint8_t hnonce[16], uint8_t k_c2h[32], uint8_t k_h2c[32])
{
    SHA3Context cx;
    size_t      klen = room_key ? strlen(room_key) : 0;

    SHA3Init(&cx, 256);
    SHA3Update(&cx, (const unsigned char *) "86hub-c2h-v1", 12);
    SHA3Update(&cx, cnonce, 16);
    SHA3Update(&cx, hnonce, 16);
    if (klen > 0)
        SHA3Update(&cx, (const unsigned char *) room_key, (unsigned int) klen);
    memcpy(k_c2h, SHA3Final(&cx), 32);

    SHA3Init(&cx, 256);
    SHA3Update(&cx, (const unsigned char *) "86hub-h2c-v1", 12);
    SHA3Update(&cx, cnonce, 16);
    SHA3Update(&cx, hnonce, 16);
    if (klen > 0)
        SHA3Update(&cx, (const unsigned char *) room_key, (unsigned int) klen);
    memcpy(k_h2c, SHA3Final(&cx), 32);
}

void
net_hub_compute_auth_proof(const char *domain, const char *secret,
                           const uint8_t cnonce[16], const uint8_t hnonce[16],
                           const uint8_t *extra, size_t extra_len, uint8_t out[32])
{
    SHA3Context cx;
    SHA3Init(&cx, 256);
    if (domain)
        SHA3Update(&cx, (const unsigned char *) domain, (unsigned int) strlen(domain));
    SHA3Update(&cx, cnonce, 16);
    SHA3Update(&cx, hnonce, 16);
    if (extra && extra_len > 0)
        SHA3Update(&cx, extra, (unsigned int) extra_len);
    if (secret && secret[0] != '\0')
        SHA3Update(&cx, (const unsigned char *) secret, (unsigned int) strlen(secret));
    memcpy(out, SHA3Final(&cx), 32);
}

/* ------------------------------------------------------------------ */
/* RFC 8439 ChaCha20 + Poly1305 AEAD                                   */
/* ------------------------------------------------------------------ */
#define CHACHA_QR(a, b, c, d)          \
    do {                               \
        a += b; d = rotl32(d ^ a, 16); \
        c += d; b = rotl32(b ^ c, 12); \
        a += b; d = rotl32(d ^ a, 8);  \
        c += d; b = rotl32(b ^ c, 7);  \
    } while (0)

static void
chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t s[16];
    uint32_t x[16];

    s[0]  = 0x61707865u;
    s[1]  = 0x3320646eu;
    s[2]  = 0x79622d32u;
    s[3]  = 0x6b206574u;
    for (int i = 0; i < 8; i++)
        s[4 + i] = load32_le(key + i * 4);
    s[12] = counter;
    s[13] = load32_le(nonce + 0);
    s[14] = load32_le(nonce + 4);
    s[15] = load32_le(nonce + 8);

    memcpy(x, s, sizeof(x));
    for (int i = 0; i < 10; i++) {
        CHACHA_QR(x[0], x[4], x[8], x[12]);
        CHACHA_QR(x[1], x[5], x[9], x[13]);
        CHACHA_QR(x[2], x[6], x[10], x[14]);
        CHACHA_QR(x[3], x[7], x[11], x[15]);
        CHACHA_QR(x[0], x[5], x[10], x[15]);
        CHACHA_QR(x[1], x[6], x[11], x[12]);
        CHACHA_QR(x[2], x[7], x[8], x[13]);
        CHACHA_QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++)
        store32_le(out + i * 4, x[i] + s[i]);
}

static void
chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
             const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t blk[64];
    size_t  pos = 0;

    while (pos < len) {
        chacha20_block(key, counter++, nonce, blk);
        size_t n = (len - pos < 64u) ? (len - pos) : 64u;
        for (size_t i = 0; i < n; i++)
            out[pos + i] = (uint8_t) (in[pos + i] ^ blk[i]);
        pos += n;
    }
}

/* Poly1305 (26-bit limb arithmetic, RFC 8439 compliant) */
typedef struct poly1305_ctx_t {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t  buf[16];
    size_t   leftover;
} poly1305_ctx_t;

static void
poly1305_init(poly1305_ctx_t *st, const uint8_t key[32])
{
    uint32_t t0 = load32_le(key + 0);
    uint32_t t1 = load32_le(key + 4);
    uint32_t t2 = load32_le(key + 8);
    uint32_t t3 = load32_le(key + 12);

    st->r[0] = t0 & 0x03ffffffu;
    st->r[1] = ((t0 >> 26) | (t1 << 6)) & 0x03ffff03u;
    st->r[2] = ((t1 >> 20) | (t2 << 12)) & 0x03ffc0ffu;
    st->r[3] = ((t2 >> 14) | (t3 << 18)) & 0x03f03fffu;
    st->r[4] = (t3 >> 8) & 0x000fffffu;

    memset(st->h, 0, sizeof(st->h));
    st->pad[0]   = load32_le(key + 16);
    st->pad[1]   = load32_le(key + 20);
    st->pad[2]   = load32_le(key + 24);
    st->pad[3]   = load32_le(key + 28);
    st->leftover = 0;
}

static void
poly1305_blocks(poly1305_ctx_t *st, const uint8_t *m, size_t bytes, int is_final)
{
    uint32_t hibit = is_final ? 0u : (1u << 24);
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];

    while (bytes >= 16u) {
        h0 += load32_le(m + 0) & 0x03ffffffu;
        h1 += (load32_le(m + 3) >> 2) & 0x03ffffffu;
        h2 += (load32_le(m + 6) >> 4) & 0x03ffffffu;
        h3 += (load32_le(m + 9) >> 6) & 0x03ffffffu;
        h4 += (load32_le(m + 12) >> 8) | hibit;

        uint64_t d0 = (uint64_t) h0 * r0 + (uint64_t) h1 * s4 + (uint64_t) h2 * s3 + (uint64_t) h3 * s2 + (uint64_t) h4 * s1;
        uint64_t d1 = (uint64_t) h0 * r1 + (uint64_t) h1 * r0 + (uint64_t) h2 * s4 + (uint64_t) h3 * s3 + (uint64_t) h4 * s2;
        uint64_t d2 = (uint64_t) h0 * r2 + (uint64_t) h1 * r1 + (uint64_t) h2 * r0 + (uint64_t) h3 * s4 + (uint64_t) h4 * s3;
        uint64_t d3 = (uint64_t) h0 * r3 + (uint64_t) h1 * r2 + (uint64_t) h2 * r1 + (uint64_t) h3 * r0 + (uint64_t) h4 * s4;
        uint64_t d4 = (uint64_t) h0 * r4 + (uint64_t) h1 * r3 + (uint64_t) h2 * r2 + (uint64_t) h3 * r1 + (uint64_t) h4 * r0;

        uint32_t c;
        c  = (uint32_t) (d0 >> 26); h0 = (uint32_t) d0 & 0x03ffffffu;
        d1 += c; c = (uint32_t) (d1 >> 26); h1 = (uint32_t) d1 & 0x03ffffffu;
        d2 += c; c = (uint32_t) (d2 >> 26); h2 = (uint32_t) d2 & 0x03ffffffu;
        d3 += c; c = (uint32_t) (d3 >> 26); h3 = (uint32_t) d3 & 0x03ffffffu;
        d4 += c; c = (uint32_t) (d4 >> 26); h4 = (uint32_t) d4 & 0x03ffffffu;
        h0 += c * 5u; c = h0 >> 26; h0 &= 0x03ffffffu;
        h1 += c;

        m += 16;
        bytes -= 16u;
    }

    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
    st->h[3] = h3;
    st->h[4] = h4;
}

static void
poly1305_update(poly1305_ctx_t *st, const uint8_t *m, size_t bytes)
{
    if (st->leftover > 0) {
        size_t want = 16u - st->leftover;
        if (want > bytes)
            want = bytes;
        memcpy(st->buf + st->leftover, m, want);
        bytes -= want;
        m += want;
        st->leftover += want;
        if (st->leftover < 16u)
            return;
        poly1305_blocks(st, st->buf, 16u, 0);
        st->leftover = 0;
    }
    if (bytes >= 16u) {
        size_t want = bytes & ~(size_t) 15u;
        poly1305_blocks(st, m, want, 0);
        m += want;
        bytes -= want;
    }
    if (bytes > 0) {
        memcpy(st->buf, m, bytes);
        st->leftover = bytes;
    }
}

static void
poly1305_finish(poly1305_ctx_t *st, uint8_t mac[16])
{
    if (st->leftover > 0) {
        size_t i = st->leftover;
        st->buf[i++] = 1u;
        while (i < 16u)
            st->buf[i++] = 0u;
        poly1305_blocks(st, st->buf, 16u, 1);
    }

    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x03ffffffu;
    h2 += c; c = h2 >> 26; h2 &= 0x03ffffffu;
    h3 += c; c = h3 >> 26; h3 &= 0x03ffffffu;
    h4 += c; c = h4 >> 26; h4 &= 0x03ffffffu;
    h0 += c * 5u; c = h0 >> 26; h0 &= 0x03ffffffu;
    h1 += c;

    /* Compute h + -p */
    uint32_t g0 = h0 + 5u; c = g0 >> 26; g0 &= 0x03ffffffu;
    uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x03ffffffu;
    uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x03ffffffu;
    uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x03ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1u;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = (h0 | (h1 << 26)) & 0xffffffffu;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffu;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffu;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffu;

    uint64_t f;
    f = (uint64_t) h0 + st->pad[0];            h0 = (uint32_t) f;
    f = (uint64_t) h1 + st->pad[1] + (f >> 32); h1 = (uint32_t) f;
    f = (uint64_t) h2 + st->pad[2] + (f >> 32); h2 = (uint32_t) f;
    f = (uint64_t) h3 + st->pad[3] + (f >> 32); h3 = (uint32_t) f;

    store32_le(mac + 0, h0);
    store32_le(mac + 4, h1);
    store32_le(mac + 8, h2);
    store32_le(mac + 12, h3);
}

static void
poly1305_aead_tag(const uint8_t poly_key[32],
                  const uint8_t *aad, size_t aad_len,
                  const uint8_t *ct, size_t ct_len,
                  uint8_t tag[16])
{
    static const uint8_t zeros[16] = { 0 };
    poly1305_ctx_t       pctx;
    uint8_t              lens[16];

    poly1305_init(&pctx, poly_key);
    if (aad_len > 0) {
        poly1305_update(&pctx, aad, aad_len);
        if (aad_len & 15u)
            poly1305_update(&pctx, zeros, 16u - (aad_len & 15u));
    }
    if (ct_len > 0) {
        poly1305_update(&pctx, ct, ct_len);
        if (ct_len & 15u)
            poly1305_update(&pctx, zeros, 16u - (ct_len & 15u));
    }
    store64_le(lens + 0, (uint64_t) aad_len);
    store64_le(lens + 8, (uint64_t) ct_len);
    poly1305_update(&pctx, lens, 16u);
    poly1305_finish(&pctx, tag);
}

void
net_hub_chacha20_poly1305_seal(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *plain, size_t len,
                               uint8_t *cipher, uint8_t tag[16])
{
    uint8_t poly_blk[64];
    chacha20_block(key, 0u, nonce, poly_blk);
    if (len > 0)
        chacha20_xor(key, 1u, nonce, plain, cipher, len);
    poly1305_aead_tag(poly_blk, aad, aad_len, cipher, len, tag);
}

int
net_hub_chacha20_poly1305_open(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *cipher, size_t len,
                               const uint8_t tag[16], uint8_t *plain)
{
    uint8_t poly_blk[64];
    uint8_t calc[16];
    chacha20_block(key, 0u, nonce, poly_blk);
    poly1305_aead_tag(poly_blk, aad, aad_len, cipher, len, calc);
    if (!net_hub_ct_eq(calc, tag, 16u))
        return 0;
    if (len > 0)
        chacha20_xor(key, 1u, nonce, cipher, plain, len);
    return 1;
}

/* ------------------------------------------------------------------ */
/* High-level packet seal / open + 64-bit sliding-window anti-replay   */
/* ------------------------------------------------------------------ */
void
net_hub_make_nonce(uint8_t peer_id, uint8_t flags, uint64_t seq, uint8_t nonce[12])
{
    nonce[0] = peer_id;
    nonce[1] = flags;
    nonce[2] = 0u;
    nonce[3] = 0u;
    store64_le(nonce + 4, seq);
}

int
net_hub_seal_packet(const uint8_t key[32], uint8_t msg_type, uint8_t peer_id,
                    uint8_t flags, uint64_t seq, int encrypt,
                    const uint8_t *payload, size_t payload_len,
                    uint8_t *out_buf, size_t out_cap)
{
    size_t total = HUB_HDR_LEN + payload_len + HUB_TAG_LEN;
    if (total > out_cap)
        return -1;

    uint8_t wflags = (uint8_t) (encrypt ? (flags | HUB_FLAG_ENCRYPT) : (flags & ~HUB_FLAG_ENCRYPT));
    out_buf[0]     = msg_type;
    out_buf[1]     = peer_id;
    out_buf[2]     = wflags;
    out_buf[3]     = 0u;
    store64_le(out_buf + 4, seq);

    if (encrypt) {
        uint8_t nonce[12];
        net_hub_make_nonce(peer_id, wflags, seq, nonce);
        net_hub_chacha20_poly1305_seal(key, nonce, out_buf, HUB_HDR_LEN,
                                       payload, payload_len,
                                       out_buf + HUB_HDR_LEN,
                                       out_buf + HUB_HDR_LEN + payload_len);
    } else {
        if (payload_len > 0)
            memcpy(out_buf + HUB_HDR_LEN, payload, payload_len);
        net_hub_sha3_mac(key, out_buf, HUB_HDR_LEN, payload, payload_len,
                         out_buf + HUB_HDR_LEN + payload_len);
    }
    return (int) total;
}

int
net_hub_open_packet(const uint8_t key[32], int encrypt,
                    const uint8_t *in_buf, size_t in_len,
                    uint8_t *out_type, uint8_t *out_peer_id, uint8_t *out_flags,
                    uint64_t *out_seq, uint8_t *out_payload, size_t out_cap)
{
    if (in_len < HUB_HDR_LEN + HUB_TAG_LEN)
        return -1;
    size_t plen = in_len - HUB_HDR_LEN - HUB_TAG_LEN;
    if (plen > out_cap)
        return -1;

    uint8_t  mtype  = in_buf[0];
    uint8_t  pid    = in_buf[1];
    uint8_t  wflags = in_buf[2];
    uint64_t seq    = load64_le(in_buf + 4);

    if (!!(wflags & HUB_FLAG_ENCRYPT) != !!encrypt)
        return -1;

    const uint8_t *tag = in_buf + HUB_HDR_LEN + plen;
    if (encrypt) {
        uint8_t nonce[12];
        net_hub_make_nonce(pid, wflags, seq, nonce);
        if (!net_hub_chacha20_poly1305_open(key, nonce, in_buf, HUB_HDR_LEN,
                                            in_buf + HUB_HDR_LEN, plen, tag, out_payload))
            return -1;
    } else {
        uint8_t calc[16];
        net_hub_sha3_mac(key, in_buf, HUB_HDR_LEN, in_buf + HUB_HDR_LEN, plen, calc);
        if (!net_hub_ct_eq(calc, tag, 16u))
            return -1;
        if (plen > 0)
            memcpy(out_payload, in_buf + HUB_HDR_LEN, plen);
    }

    if (out_type)
        *out_type = mtype;
    if (out_peer_id)
        *out_peer_id = pid;
    if (out_flags)
        *out_flags = wflags;
    if (out_seq)
        *out_seq = seq;
    return (int) plen;
}

int
net_hub_replay_check(const hub_replay_t *r, uint64_t seq)
{
    if (seq == 0u)
        return 0;
    if (seq > r->max_seq)
        return 1;
    uint64_t diff = r->max_seq - seq;
    if (diff >= 64u)
        return 0;
    return ((r->bitmap >> diff) & 1ULL) == 0ULL;
}

void
net_hub_replay_accept(hub_replay_t *r, uint64_t seq)
{
    if (seq == 0u)
        return;
    if (seq > r->max_seq) {
        uint64_t shift = seq - r->max_seq;
        r->bitmap      = (shift >= 64u) ? 1ULL : ((r->bitmap << shift) | 1ULL);
        r->max_seq     = seq;
    } else {
        uint64_t diff = r->max_seq - seq;
        if (diff < 64u)
            r->bitmap |= (1ULL << diff);
    }
}

/* ------------------------------------------------------------------ */
/* Keyed Invite Codec: 86hub://v1:... and 86hub://v2:...               */
/* ------------------------------------------------------------------ */
int
net_hub_invite_encode(const hub_invite_t *inv, char *out, size_t out_sz)
{
    if (!inv || !out || out_sz < 32u)
        return 0;
    size_t hlen = strlen(inv->host);
    size_t klen = strlen(inv->key);
    size_t rlen = strlen(inv->relay);
    if (klen == 0u || klen >= HUB_KEY_MAX || hlen >= HUB_HOST_MAX || rlen >= HUB_HOST_MAX)
        return 0;

    if (rlen == 0u) {
        if (hlen == 0u)
            return 0;
        uint8_t raw[6 + HUB_KEY_MAX + HUB_HOST_MAX];
        raw[0] = (uint8_t) HUB_PROTO_VERSION;
        raw[1] = inv->flags;
        raw[2] = (uint8_t) (inv->port >> 8);
        raw[3] = (uint8_t) (inv->port & 0xffu);
        raw[4] = (uint8_t) klen;
        raw[5] = (uint8_t) hlen;
        memcpy(raw + 6, inv->key, klen);
        memcpy(raw + 6 + klen, inv->host, hlen);

        const char *prefix = "86hub://v1:";
        size_t      plen   = strlen(prefix);
        if (out_sz <= plen + 8u)
            return 0;
        memcpy(out, prefix, plen);
        size_t enc_len = b64u_encode(raw, 6u + klen + hlen, out + plen, out_sz - plen);
        return enc_len > 0u;
    }

    /* v2 invite: [ver=2, flags, port_hi, port_lo, klen, hlen, rlen, res, room_id(8), key, host, relay] */
    uint8_t raw[8 + HUB_ROOM_ID_LEN + HUB_KEY_MAX + HUB_HOST_MAX + HUB_HOST_MAX];
    raw[0] = (uint8_t) HUB_INVITE_V2;
    raw[1] = (uint8_t) (inv->flags | HUB_FLAG_RELAY);
    raw[2] = (uint8_t) (inv->port >> 8);
    raw[3] = (uint8_t) (inv->port & 0xffu);
    raw[4] = (uint8_t) klen;
    raw[5] = (uint8_t) hlen;
    raw[6] = (uint8_t) rlen;
    raw[7] = 0u;
    memcpy(raw + 8, inv->room_id, HUB_ROOM_ID_LEN);
    size_t pos = 8u + HUB_ROOM_ID_LEN;
    memcpy(raw + pos, inv->key, klen);
    pos += klen;
    if (hlen > 0u) {
        memcpy(raw + pos, inv->host, hlen);
        pos += hlen;
    }
    memcpy(raw + pos, inv->relay, rlen);
    pos += rlen;

    const char *prefix = "86hub://v2:";
    size_t      plen   = strlen(prefix);
    if (out_sz <= plen + 16u)
        return 0;
    memcpy(out, prefix, plen);
    size_t enc_len = b64u_encode(raw, pos, out + plen, out_sz - plen);
    return enc_len > 0u;
}

int
net_hub_invite_decode(const char *str, hub_invite_t *inv)
{
    if (!str || !inv)
        return 0;
    while (*str == ' ' || *str == '\t' || *str == '\r' || *str == '\n')
        str++;

    int         expect_ver = 0;
    const char *payload    = NULL;
    if (strncmp(str, "86hub://v1:", 11) == 0) {
        expect_ver = (int) HUB_PROTO_VERSION;
        payload    = str + 11;
    } else if (strncmp(str, "86hub://v2:", 11) == 0) {
        expect_ver = (int) HUB_INVITE_V2;
        payload    = str + 11;
    } else {
        return 0;
    }

    uint8_t raw[8 + HUB_ROOM_ID_LEN + HUB_KEY_MAX + HUB_HOST_MAX + HUB_HOST_MAX];
    size_t  raw_len = 0;
    if (!b64u_decode(payload, raw, sizeof(raw), &raw_len) || raw_len < 6u)
        return 0;

    if (expect_ver == (int) HUB_PROTO_VERSION) {
        if (raw[0] != (uint8_t) HUB_PROTO_VERSION)
            return 0;
        uint16_t port = (uint16_t) (((uint16_t) raw[2] << 8) | (uint16_t) raw[3]);
        size_t   klen = raw[4];
        size_t   hlen = raw[5];
        if (klen == 0u || klen >= HUB_KEY_MAX || hlen == 0u || hlen >= HUB_HOST_MAX)
            return 0;
        if (raw_len != 6u + klen + hlen)
            return 0;

        memset(inv, 0, sizeof(*inv));
        inv->version = (uint8_t) HUB_PROTO_VERSION;
        inv->flags   = raw[1];
        inv->port    = port ? port : (uint16_t) HUB_DEFAULT_PORT;
        memcpy(inv->key, raw + 6, klen);
        inv->key[klen] = '\0';
        memcpy(inv->host, raw + 6 + klen, hlen);
        inv->host[hlen] = '\0';
        return 1;
    }

    if (raw_len < 8u + HUB_ROOM_ID_LEN || raw[0] != (uint8_t) HUB_INVITE_V2)
        return 0;
    uint16_t port = (uint16_t) (((uint16_t) raw[2] << 8) | (uint16_t) raw[3]);
    size_t   klen = raw[4];
    size_t   hlen = raw[5];
    size_t   rlen = raw[6];
    if (klen == 0u || klen >= HUB_KEY_MAX || hlen >= HUB_HOST_MAX || rlen == 0u || rlen >= HUB_HOST_MAX)
        return 0;
    if (raw_len != 8u + HUB_ROOM_ID_LEN + klen + hlen + rlen)
        return 0;

    memset(inv, 0, sizeof(*inv));
    inv->version = (uint8_t) HUB_INVITE_V2;
    inv->flags   = (uint8_t) (raw[1] | HUB_FLAG_RELAY);
    inv->port    = port ? port : (uint16_t) HUB_DEFAULT_PORT;
    memcpy(inv->room_id, raw + 8, HUB_ROOM_ID_LEN);
    size_t pos = 8u + HUB_ROOM_ID_LEN;
    memcpy(inv->key, raw + pos, klen);
    inv->key[klen] = '\0';
    pos += klen;
    if (hlen > 0u) {
        memcpy(inv->host, raw + pos, hlen);
        inv->host[hlen] = '\0';
        pos += hlen;
    }
    memcpy(inv->relay, raw + pos, rlen);
    inv->relay[rlen] = '\0';
    return 1;
}

void
net_hub_room_id_to_hex(const uint8_t room_id[HUB_ROOM_ID_LEN], char out[HUB_ROOM_ID_LEN * 2 + 1])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < HUB_ROOM_ID_LEN; i++) {
        out[i * 2]     = hex[(room_id[i] >> 4) & 0x0fu];
        out[i * 2 + 1] = hex[room_id[i] & 0x0fu];
    }
    out[HUB_ROOM_ID_LEN * 2] = '\0';
}

int
net_hub_hex_to_room_id(const char *hex, uint8_t room_id[HUB_ROOM_ID_LEN])
{
    if (!hex || !room_id)
        return 0;
    while (*hex == ' ' || *hex == '\t')
        hex++;
    if (strlen(hex) < HUB_ROOM_ID_LEN * 2u)
        return 0;
    for (size_t i = 0; i < HUB_ROOM_ID_LEN; i++) {
        int hi = -1, lo = -1;
        char c0 = hex[i * 2], c1 = hex[i * 2 + 1];
        if (c0 >= '0' && c0 <= '9') hi = c0 - '0';
        else if (c0 >= 'a' && c0 <= 'f') hi = c0 - 'a' + 10;
        else if (c0 >= 'A' && c0 <= 'F') hi = c0 - 'A' + 10;
        if (c1 >= '0' && c1 <= '9') lo = c1 - '0';
        else if (c1 >= 'a' && c1 <= 'f') lo = c1 - 'a' + 10;
        else if (c1 >= 'A' && c1 <= 'F') lo = c1 - 'A' + 10;
        if (hi < 0 || lo < 0)
            return 0;
        room_id[i] = (uint8_t) ((hi << 4) | lo);
    }
    return 1;
}

/* Standard Base64 with '=' padding (RFC 4648 section 4 — for WebSocket headers) */
size_t
net_hub_b64_std_encode(const uint8_t *in, size_t in_len, char *out, size_t out_sz)
{
    static const char tbl[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t            i = 0, o = 0;
    while (i < in_len) {
        if (o + 5u > out_sz)
            return 0;
        uint32_t v = (uint32_t) in[i++] << 16;
        int      n = 1;
        if (i < in_len) {
            v |= (uint32_t) in[i++] << 8;
            n = 2;
        }
        if (i < in_len) {
            v |= (uint32_t) in[i++];
            n = 3;
        }
        out[o++] = tbl[(v >> 18) & 63u];
        out[o++] = tbl[(v >> 12) & 63u];
        out[o++] = (n >= 2) ? tbl[(v >> 6) & 63u] : '=';
        out[o++] = (n >= 3) ? tbl[v & 63u] : '=';
    }
    if (o < out_sz)
        out[o] = '\0';
    return o;
}

/* Compact RFC 3174 SHA-1 (exclusively for RFC 6455 Sec-WebSocket-Accept handshake) */
void
net_hub_sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u, h4 = 0xc3d2e1f0u;
    uint64_t bit_len = (uint64_t) len * 8ULL;
    size_t   total   = ((len + 9u + 63u) / 64u) * 64u;
    uint8_t  stack_buf[256];
    uint8_t *msg = (total <= sizeof(stack_buf)) ? stack_buf : (uint8_t *) malloc(total);
    if (!msg)
        return;

    memcpy(msg, data, len);
    memset(msg + len, 0, total - len);
    msg[len] = 0x80u;
    for (int i = 0; i < 8; i++)
        msg[total - 8 + (size_t) i] = (uint8_t) ((bit_len >> (56 - i * 8)) & 0xffu);

    for (size_t blk = 0; blk < total; blk += 64u) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = msg + blk + (size_t) i * 4u;
            w[i]             = ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
                | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
        }
        for (int i = 16; i < 80; i++)
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5a827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdcu;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6u;
            }
            uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
            e            = d;
            d            = c;
            c            = rotl32(b, 30);
            b            = a;
            a            = tmp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    uint32_t hs[5] = { h0, h1, h2, h3, h4 };
    for (int i = 0; i < 5; i++) {
        out[i * 4 + 0] = (uint8_t) (hs[i] >> 24);
        out[i * 4 + 1] = (uint8_t) ((hs[i] >> 16) & 0xffu);
        out[i * 4 + 2] = (uint8_t) ((hs[i] >> 8) & 0xffu);
        out[i * 4 + 3] = (uint8_t) (hs[i] & 0xffu);
    }

    if (msg != stack_buf)
        free(msg);
}

void
net_hub_parse_hostport(const char *in, char *host_out, size_t host_sz, uint16_t *port_out)
{
    *port_out   = (uint16_t) HUB_DEFAULT_PORT;
    host_out[0] = '\0';
    if (!in || in[0] == '\0')
        return;

    while (*in == ' ' || *in == '\t')
        in++;

    const char *colon = strrchr(in, ':');
    if (colon && strchr(in, ':') == colon) {
        size_t hlen = (size_t) (colon - in);
        if (hlen >= host_sz)
            hlen = host_sz - 1u;
        memcpy(host_out, in, hlen);
        host_out[hlen] = '\0';
        int p          = atoi(colon + 1);
        if (p > 0 && p <= 65535)
            *port_out = (uint16_t) p;
    } else {
        snprintf(host_out, host_sz, "%s", in);
    }

    /* Strip trailing whitespace */
    size_t n = strlen(host_out);
    while (n > 0u && (host_out[n - 1u] == ' ' || host_out[n - 1u] == '\t' || host_out[n - 1u] == '\r' || host_out[n - 1u] == '\n'))
        host_out[--n] = '\0';
}

const char *
net_hub_reject_str(uint8_t reason)
{
    switch (reason) {
        case HUB_REJECT_BAD_VERSION:
            return "Protocol version mismatch";
        case HUB_REJECT_BAD_AUTH:
            return "Invalid room key";
        case HUB_REJECT_ROOM_FULL:
            return "Room is full";
        case HUB_REJECT_ROOM_LOCKED:
            return "Room is locked";
        case HUB_REJECT_KICKED:
            return "Kicked by host";
        default:
            return "Connection rejected";
    }
}
