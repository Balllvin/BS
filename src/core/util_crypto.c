#include "bs.h"

/* ---------- FIPS 180-4 SHA-256 ---------- */

typedef struct { uint32_t state[8]; uint64_t bitlen; uint8_t buf[64]; size_t buf_len; } Sha256Ctx;
#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(Sha256Ctx *ctx, const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
    };
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               w[i - 7] + (ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(s, ctx->state, sizeof(s));
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (ROTR(s[4], 6) ^ ROTR(s[4], 11) ^ ROTR(s[4], 25)) + ((s[4] & s[5]) ^ ((~s[4]) & s[6])) + K[i] + w[i];
        uint32_t t2 = (ROTR(s[0], 2) ^ ROTR(s[0], 13) ^ ROTR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
        s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) ctx->state[i] += s[i];
}

static void sha256_init(Sha256Ctx *ctx) {
    static const uint32_t IV[8] = { 0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U };
    *ctx = (Sha256Ctx){0}; memcpy(ctx->state, IV, sizeof(IV));
}

static void sha256_update(Sha256Ctx *ctx, const void *data, size_t len) {
    const uint8_t *in = (const uint8_t *)data;
    ctx->bitlen += (uint64_t)len * 8ULL;
    while (len > 0) {
        size_t take = 64 - ctx->buf_len; if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_len, in, take);
        ctx->buf_len += take; in += take; len -= take;
        if (ctx->buf_len == 64) { sha256_transform(ctx, ctx->buf); ctx->buf_len = 0; }
    }
}

static void sha256_final(Sha256Ctx *ctx, uint8_t out[32]) {
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 56) { memset(ctx->buf + ctx->buf_len, 0, 64 - ctx->buf_len); sha256_transform(ctx, ctx->buf); ctx->buf_len = 0; }
    memset(ctx->buf + ctx->buf_len, 0, 56 - ctx->buf_len);
    for (int i = 0; i < 8; i++) ctx->buf[56 + i] = (uint8_t)(ctx->bitlen >> ((7 - i) * 8));
    sha256_transform(ctx, ctx->buf);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(ctx->state[i / 4] >> ((3 - (i % 4)) * 8));
}

void sha256_bytes(const void *data, size_t len, uint8_t out[32]) {
    Sha256Ctx ctx; sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

void sha256_hex(const void *data, size_t len, char out[65]) {
    uint8_t dig[32]; sha256_bytes(data, len, dig); hex_encode(dig, 32, out);
}

int sha256_file_hex(const char *path, char out[65]) {
    if (!path || !out) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    Sha256Ctx ctx; sha256_init(&ctx);
    uint8_t buf[16384];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r > 0) sha256_update(&ctx, buf, (size_t)r);
        else if (r == 0) break;
        else if (errno != EINTR) { int e = errno; close(fd); errno = e; return -1; }
    }
    close(fd);
    uint8_t dig[32]; sha256_final(&ctx, dig); hex_encode(dig, 32, out);
    return 0;
}

/* ---------- Encoding, Random & Constant-Time ---------- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void hex_encode(const uint8_t *in, size_t n, char *out) {
    if (!out) return;
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i * 2] = hx[(in[i] >> 4) & 0xf]; out[i * 2 + 1] = hx[in[i] & 0xf]; }
    out[n * 2] = '\0';
}

bool hex_decode(const char *hex, uint8_t *out, size_t out_n) {
    if (!hex || (out_n > 0 && !out) || strlen(hex) != out_n * 2) return false;
    for (size_t i = 0; i < out_n; i++) {
        int hi = hex_val(hex[i * 2]), lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

bool ct_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    size_t la = strlen(a), lb = strlen(b), n = la < lb ? la : lb;
    volatile uint8_t diff = (la != lb) ? 1U : 0U;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)((uint8_t)a[i] ^ (uint8_t)b[i]);
    return diff == 0;
}

void b64_encode(const uint8_t *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return;
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    buf_reserve(out, ((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((i + 1 < n ? (uint32_t)in[i + 1] : 0) << 8) | (i + 2 < n ? (uint32_t)in[i + 2] : 0);
        char q[4] = { tbl[(v >> 18) & 0x3f], tbl[(v >> 12) & 0x3f],
                      (i + 1 < n) ? tbl[(v >> 6) & 0x3f] : '=', (i + 2 < n) ? tbl[v & 0x3f] : '=' };
        buf_push(out, q, 4);
    }
}

static int b64_char_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return (c == '+' || c == '-') ? 62 : (c == '/' || c == '_') ? 63 : -1;
}

static bool b64_emit(Buf *out, const int q[4]) {
    if (q[0] < 0 || q[1] < 0) return false;
    uint32_t v = ((uint32_t)q[0] << 18) | ((uint32_t)q[1] << 12) |
                 ((uint32_t)(q[2] >= 0 ? q[2] : 0) << 6) | (uint32_t)(q[3] >= 0 ? q[3] : 0);
    buf_push_c(out, (char)((v >> 16) & 0xff));
    if (q[2] >= 0) buf_push_c(out, (char)((v >> 8) & 0xff));
    if (q[3] >= 0) buf_push_c(out, (char)(v & 0xff));
    return true;
}

bool b64_decode(const char *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return false;
    size_t orig_len = out->len;
    int q[4], qlen = 0, pad = 0;
    bool done = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (done) goto fail;
        if (c == '=') { if (qlen < 2 || pad >= 2) goto fail; q[qlen++] = -1; pad++; }
        else { int v = (pad > 0) ? -1 : b64_char_val(c); if (v < 0) goto fail; q[qlen++] = v; }
        if (qlen == 4) { if (!b64_emit(out, q)) goto fail; qlen = 0; if (pad > 0) done = true; }
    }
    if (qlen == 1 || (pad > 0 && !done)) goto fail;
    if (qlen >= 2) { if (qlen == 2) q[2] = -1; q[3] = -1; if (!b64_emit(out, q)) goto fail; }
    return true;
fail:
    out->len = orig_len;
    if (out->data) out->data[orig_len] = '\0';
    return false;
}

static void read_urandom(uint8_t *dst, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, dst + got, n - got);
            if (r > 0) got += (size_t)r; else if (r >= 0 || errno != EINTR) break;
        }
        close(fd);
    }
    uint64_t seed = now_ms() ^ ((uint64_t)getpid() << 16);
    while (got < n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; dst[got++] = (uint8_t)(seed & 0xff); }
}

void gen_uuid_v4(char out[37]) {
    uint8_t b[16]; read_urandom(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0fU) | 0x40U); b[8] = (uint8_t)((b[8] & 0x3fU) | 0x80U);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

void gen_random_hex(size_t bytes, char *out) {
    if (!out) return;
    uint8_t sbuf[128], *buf = bytes <= sizeof(sbuf) ? sbuf : (uint8_t *)malloc(bytes);
    if (!buf) abort();
    read_urandom(buf, bytes); hex_encode(buf, bytes, out);
    if (buf != sbuf) free(buf);
}
