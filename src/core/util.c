#include "bs.h"

/* ---------- Growable Byte Buffer & Bump Arena ---------- */

void buf_grow_slow(Buf *b, size_t extra) {
    if (!b) return;
    if (extra > SIZE_MAX - b->len - 1) abort();
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) cap = (cap > SIZE_MAX / 2) ? need : cap * 2;
    char *p = (char *)realloc(b->data, cap);
    if (!p) abort();
    b->data = p; b->cap = cap;
}

void buf_printf(Buf *b, const char *fmt, ...) {
    if (!b || !fmt) return;
    va_list ap, ap2; va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap); va_end(ap);
    if (n >= 0) { buf_reserve(b, (size_t)n); vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2); b->len += (size_t)n; }
    va_end(ap2);
}

char *buf_take(Buf *b, size_t *out_len) {
    if (!b) return NULL;
    if (out_len) *out_len = b->len;
    char *res = b->data ? b->data : (char *)malloc(1); if (!res) abort();
    res[b->len] = '\0'; *b = (Buf){0}; return res;
}

void arena_init(Arena *a, size_t block_size) { if (a) *a = (Arena){ NULL, block_size ? block_size : 4096 }; }
void arena_free(Arena *a) { if (!a) return; for (ArenaBlock *blk = a->head, *next; blk; blk = next) { next = blk->next; free(blk); } a->head = NULL; }

void *arena_alloc_slow(Arena *a, size_t aligned) {
    if (!a) return NULL;
    size_t def = a->default_block ? a->default_block : 4096, cap = aligned > def ? aligned : def;
    if (cap > SIZE_MAX - sizeof(ArenaBlock)) abort();
    ArenaBlock *blk = (ArenaBlock *)malloc(sizeof(ArenaBlock) + cap);
    if (!blk) abort();
    blk->used = aligned; blk->cap = cap;
    if (aligned > def && a->head) { blk->next = a->head->next; a->head->next = blk; }
    else { blk->next = a->head; a->head = blk; }
    return blk->mem;
}

char *arena_strdup(Arena *a, const char *s) { return (a && s) ? arena_strndup(a, s, strlen(s)) : NULL; }

char *arena_strndup(Arena *a, const char *s, size_t n) {
    if (!a || !s) return NULL;
    char *p = (char *)arena_alloc(a, n + 1); if (n > 0) memcpy(p, s, n);
    p[n] = '\0'; return p;
}

/* ---------- Time, Filesystem & Path Helpers ---------- */

uint64_t now_ms(void) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L); }
void bs_sleep_ms(int ms) { if (ms <= 0) return; struct timespec req = { ms / 1000, (long)(ms % 1000) * 1000000L }; while (nanosleep(&req, &req) == -1 && errno == EINTR) {} }

void format_iso_utc(uint64_t ms, char out[32]) {
    if (!out) return;
    time_t sec = (time_t)(ms / 1000ULL); struct tm t;
    if (!gmtime_r(&sec, &t)) { snprintf(out, 32, "1970-01-01T00:00:00.000Z"); return; }
    snprintf(out, 32, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
             (unsigned)(t.tm_year + 1900) % 10000U, (unsigned)(t.tm_mon + 1) % 100U,
             (unsigned)t.tm_mday % 100U, (unsigned)t.tm_hour % 100U,
             (unsigned)t.tm_min % 100U, (unsigned)t.tm_sec % 100U, (unsigned)(ms % 1000ULL));
}

static int mkdir_one(const char *dir, mode_t mode) {
    if (mkdir(dir, mode) == 0) return 0; else if (errno != EEXIST) return -1;
    struct stat st; return (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : (errno = ENOTDIR, -1);
}

int ensure_dir_p(const char *path, mode_t mode) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    size_t len = strlen(path);
    char sbuf[PATH_MAX], *tmp = len < sizeof(sbuf) ? sbuf : (char *)malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    int rc = 0;
    for (size_t i = 1; i < len && rc == 0; i++)
        if (tmp[i] == '/') { tmp[i] = '\0'; rc = mkdir_one(tmp, mode); tmp[i] = '/'; }
    if (rc == 0) rc = mkdir_one(tmp, mode);
    int saved = errno; if (tmp != sbuf) free(tmp); errno = saved;
    return rc;
}

int write_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    if (!path || !*path || (len > 0 && !data)) { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/'); char tmpl[PATH_MAX];
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen > 0) {
            if (dlen >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
            memcpy(tmpl, path, dlen); tmpl[dlen] = '\0';
            if (ensure_dir_p(tmpl, (mode & 0077) ? 0755 : 0700) != 0) return -1;
        }
        int n = snprintf(tmpl, sizeof(tmpl), "%.*s/.bs.tmp.XXXXXX", (int)(dlen > 0 ? dlen : 1), dlen > 0 ? path : "");
        if (n < 0 || (size_t)n >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
    } else snprintf(tmpl, sizeof(tmpl), ".bs.tmp.XXXXXX");
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    if (len > 0 && bs_write_all_fd(fd, data, len) != 0) goto fail;
    if (fchmod(fd, mode) != 0 || (fsync(fd) != 0 && errno != EINVAL)) goto fail;
    int crc = close(fd); fd = -1;
    if (crc != 0 || rename(tmpl, path) != 0) goto fail;
    return 0;
fail: { int e = errno; if (fd >= 0) close(fd); unlink(tmpl); errno = e; return -1; }
}

int read_file_buf(const char *path, size_t max_bytes, Buf *out) {
    if (!path || !out) { errno = EINVAL; return -1; }
    buf_clear(out);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) goto fail;
    if (max_bytes > 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && (uint64_t)st.st_size > max_bytes) { errno = EFBIG; goto fail; }
    if (S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size < (16ULL * 1024ULL * 1024ULL)) buf_reserve(out, (size_t)st.st_size);
    char chunk[16384];
    for (;;) {
        ssize_t r = read(fd, chunk, sizeof(chunk));
        if (r > 0) { if (max_bytes > 0 && (size_t)r > max_bytes - out->len) { errno = EFBIG; goto fail; } buf_push(out, chunk, (size_t)r); }
        else if (r == 0) break;
        else if (errno != EINTR) goto fail;
    }
    if (!out->data) buf_push(out, "", 0);
    close(fd);
    return 0;
fail: { int e = errno; close(fd); buf_clear(out); errno = e; return -1; }
}

void normalize_lexical_path(const char *in, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    if (!in || !*in) { out[0] = '\0'; return; }
    bool is_abs = (in[0] == '/');
    typedef struct { const char *p; size_t len; } Seg;
    size_t cap = 64, n = 0; Seg *segs = (Seg *)malloc(cap * sizeof(Seg));
    if (!segs) abort();
    for (const char *p = in, *end = in + strlen(in); p < end; ) {
        while (p < end && *p == '/') p++;
        if (p >= end) break;
        const char *q = p; while (q < end && *q != '/') q++;
        size_t slen = (size_t)(q - p);
        if (slen == 2 && p[0] == '.' && p[1] == '.') {
            if (n > 0 && !(segs[n - 1].len == 2 && memcmp(segs[n - 1].p, "..", 2) == 0)) n--;
            else if (!is_abs) goto push;
        } else if (!(slen == 1 && p[0] == '.')) {
        push:
            if (n == cap) { cap *= 2; segs = (Seg *)realloc(segs, cap * sizeof(Seg)); if (!segs) abort(); }
            segs[n++] = (Seg){ p, slen };
        }
        p = q;
    }
    size_t pos = 0;
    if (is_abs) { if (pos + 1 < out_cap) out[pos++] = '/'; }
    else if (n == 0) { if (pos + 1 < out_cap) out[pos++] = '.'; }
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && pos + 1 < out_cap) out[pos++] = '/';
        size_t cn = segs[i].len;
        if (pos + cn >= out_cap) cn = (out_cap - 1 > pos) ? (out_cap - 1 - pos) : 0;
        if (cn > 0) { memcpy(out + pos, segs[i].p, cn); pos += cn; }
    }
    out[pos < out_cap ? pos : out_cap - 1] = '\0';
    free(segs);
}

bool find_in_path(const char *name, char *out, size_t out_cap) {
    if (!name || !*name || !out || out_cap == 0) return false;
    struct stat st;
    if (strchr(name, '/') != NULL) {
        int n = snprintf(out, out_cap, "%s", name);
        return n >= 0 && (size_t)n < out_cap && stat(name, &st) == 0 && !S_ISDIR(st.st_mode) && access(name, X_OK) == 0;
    }
    const char *p = getenv("PATH");
    if (!p || !*p) return false;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0) {
            const char *dir = p; size_t dir_len = dlen;
            while (dir_len > 1 && dir[dir_len - 1] == '/') dir_len--;
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%.*s%s%s", (int)dir_len, dir, (dir_len == 1 && dir[0] == '/') ? "" : "/", name);
            if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < out_cap &&
                stat(cand, &st) == 0 && !S_ISDIR(st.st_mode) && access(cand, X_OK) == 0) {
                memcpy(out, cand, (size_t)n + 1); return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

int set_file_mtime_ms(const char *path, uint64_t mtime_ms) {
    if (!path) { errno = EINVAL; return -1; }
    struct timespec ts[2] = { { 0, UTIME_OMIT }, { (time_t)(mtime_ms / 1000ULL), (long)((mtime_ms % 1000ULL) * 1000000ULL) } };
    return utimensat(AT_FDCWD, path, ts, 0);
}

/* ---------- Glob & String Helpers ---------- */

static bool glob_class_match(const char *pat, size_t *consumed, unsigned char ch) {
    size_t i = 1; bool neg = (pat[i] == '!' || pat[i] == '^'), matched = false, first = true;
    if (neg) i++;
    while (pat[i] != '\0') {
        if (pat[i] == ']' && !first) { *consumed = i + 1; return neg ? !matched : matched; }
        first = false; unsigned char lo = (unsigned char)pat[i];
        if (pat[i + 1] == '-' && pat[i + 2] != '\0' && pat[i + 2] != ']') {
            if (lo <= ch && ch <= (unsigned char)pat[i + 2]) matched = true;
            i += 3;
        } else { if (ch == lo) matched = true; i++; }
    }
    *consumed = 0; return false;
}

bool glob_match(const char *pat, const char *text) {
    if (!pat || !text) return pat == text;
    size_t tlen = strlen(text); uint8_t s_cur[512], s_nxt[512];
    uint8_t *cur = (tlen + 1 <= sizeof(s_cur)) ? s_cur : (uint8_t *)malloc(tlen + 1);
    uint8_t *nxt = (tlen + 1 <= sizeof(s_nxt)) ? s_nxt : (uint8_t *)malloc(tlen + 1);
    if (!cur || !nxt) abort();
    memset(cur, 0, tlen + 1); cur[0] = 1;
    for (size_t pi = 0; pat[pi] != '\0'; ) {
        memset(nxt, 0, tlen + 1);
        if (pat[pi] == '*' && pat[pi + 1] == '*') {
            while (pat[pi + 1] == '*') pi++;
            bool slash = (pat[pi + 1] == '/'), active = false; pi += slash ? 2 : 1;
            for (size_t j = 0; j <= tlen; j++) {
                if (cur[j]) { nxt[j] = 1; active = true; }
                else if (active && (!slash || (j > 0 && text[j - 1] == '/'))) nxt[j] = 1;
            }
        } else if (pat[pi] == '*') {
            pi++;
            for (size_t j = 0; j <= tlen; j++) nxt[j] = cur[j] || (j > 0 && nxt[j - 1] && text[j - 1] != '/');
        } else {
            size_t clen = 0;
            if (pat[pi] == '[') glob_class_match(pat + pi, &clen, 0);
            for (size_t j = 1; j <= tlen; j++) {
                if (!cur[j - 1]) continue;
                unsigned char tc = (unsigned char)text[j - 1]; size_t d = 0;
                if (pat[pi] == '?' ? (tc != '/') : clen > 0 ? (tc != '/' && glob_class_match(pat + pi, &d, tc)) : (tc == (unsigned char)pat[pi])) nxt[j] = 1;
            }
            pi += clen > 0 ? clen : 1;
        }
        uint8_t *tmp = cur; cur = nxt; nxt = tmp;
    }
    bool res = cur[tlen] != 0;
    if (cur != s_cur && cur != s_nxt) free(cur);
    if (nxt != s_cur && nxt != s_nxt) free(nxt);
    return res;
}

static bool is_ascii_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
void trim_ascii(char *s) {
    if (!s) return;
    size_t start = 0; while (s[start] && is_ascii_ws(s[start])) start++;
    size_t len = strlen(s + start); while (len > 0 && is_ascii_ws(s[start + len - 1])) len--;
    if (start > 0 && len > 0) memmove(s, s + start, len);
    s[len] = '\0';
}
char *bs_strdup(const char *s) { if (!s) return NULL; size_t len = strlen(s); char *p = (char *)malloc(len + 1); return p ? (char *)memcpy(p, s, len + 1) : NULL; }
void str_list_free(char **items, size_t n) { if (items) { for (size_t i = 0; i < n; i++) free(items[i]); free(items); } }

const char *bs_memmem_ci(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    static const uint8_t TOLOW[256] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f,
        0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,
        0x40,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x5b,0x5c,0x5d,0x5e,0x5f,
        0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x7b,0x7c,0x7d,0x7e,0x7f,
        0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
        0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xbb,0xbc,0xbd,0xbe,0xbf,
        0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf,0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,
        0xe0,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff
    };
    if (nlen == 0) return hay;
    if (!hay || !needle || nlen > hlen) return NULL;
    const uint8_t *h = (const uint8_t *)hay, *nd = (const uint8_t *)needle;
    if (nlen == 1) {
        uint8_t c0 = TOLOW[nd[0]];
        if (c0 < 'a' || c0 > 'z') return (const char *)memchr(h, (int)c0, hlen);
        for (size_t i = 0; i < hlen; i++) if ((uint8_t)(h[i] | 0x20U) == c0) return hay + i;
        return NULL;
    }
    size_t skip[256], last = nlen - 1;
    for (size_t i = 0; i < 256; i++) skip[i] = nlen;
    for (size_t i = 0; i < last; i++) { uint8_t lc = TOLOW[nd[i]]; skip[lc] = last - i; if (lc >= 'a' && lc <= 'z') skip[lc - 32] = last - i; }
    uint8_t last_lc = TOLOW[nd[last]];
    for (size_t pos = 0; pos <= hlen - nlen; ) {
        uint8_t hc = h[pos + last];
        if (TOLOW[hc] == last_lc) { size_t j = last; while (j > 0 && TOLOW[h[pos + j - 1]] == TOLOW[nd[j - 1]]) j--; if (j == 0) return hay + pos; }
        pos += skip[hc];
    }
    return NULL;
}

const char *bs_sniff_media_mime(const uint8_t *u, size_t n) {
    if (!u) return NULL;
    if (n >= 8 && !memcmp(u, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    if (n >= 3 && u[0] == 0xff && u[1] == 0xd8 && u[2] == 0xff) return "image/jpeg";
    if (n >= 6 && (!memcmp(u, "GIF87a", 6) || !memcmp(u, "GIF89a", 6))) return "image/gif";
    if (n >= 12 && !memcmp(u, "RIFF", 4) && !memcmp(u + 8, "WEBP", 4)) return "image/webp";
    if (n >= 5 && !memcmp(u, "%PDF-", 5)) return "application/pdf";
    return NULL;
}

/* ---------- FIPS 180-4 SHA-256 ---------- */

typedef struct { uint32_t state[8]; uint64_t bitlen; uint8_t buf[64]; size_t buf_len; } Sha256Ctx;
#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(Sha256Ctx *ctx, const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) | ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] + (ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(s, ctx->state, sizeof(s));
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (ROTR(s[4], 6) ^ ROTR(s[4], 11) ^ ROTR(s[4], 25)) + ((s[4] & s[5]) ^ ((~s[4]) & s[6])) + K[i] + w[i];
        uint32_t t2 = (ROTR(s[0], 2) ^ ROTR(s[0], 13) ^ ROTR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1; s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) ctx->state[i] += s[i];
}

static void sha256_init(Sha256Ctx *ctx) { static const uint32_t IV[8] = { 0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U }; *ctx = (Sha256Ctx){0}; memcpy(ctx->state, IV, sizeof(IV)); }
static void sha256_update(Sha256Ctx *ctx, const void *data, size_t len) {
    const uint8_t *in = (const uint8_t *)data; ctx->bitlen += (uint64_t)len * 8ULL;
    while (len > 0) {
        size_t take = 64 - ctx->buf_len; if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_len, in, take); ctx->buf_len += take; in += take; len -= take;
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

void sha256_bytes(const void *data, size_t len, uint8_t out[32]) { Sha256Ctx ctx; sha256_init(&ctx); if (data && len > 0) sha256_update(&ctx, data, len); sha256_final(&ctx, out); }
void sha256_hex(const void *data, size_t len, char out[65]) { uint8_t dig[32]; sha256_bytes(data, len, dig); hex_encode(dig, 32, out); }
int sha256_file_hex(const char *path, char out[65]) {
    if (!path || !out) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    Sha256Ctx ctx; sha256_init(&ctx); uint8_t buf[16384];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r > 0) sha256_update(&ctx, buf, (size_t)r);
        else if (r == 0) break;
        else if (errno != EINTR) { int e = errno; close(fd); errno = e; return -1; }
    }
    close(fd); uint8_t dig[32]; sha256_final(&ctx, dig); hex_encode(dig, 32, out); return 0;
}

/* ---------- Encoding, Random & Constant-Time ---------- */

int bs_hex_val(char c) { return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1; }
void hex_encode(const uint8_t *in, size_t n, char *out) { if (!out) return; static const char hx[] = "0123456789abcdef"; for (size_t i = 0; i < n; i++) { out[i * 2] = hx[(in[i] >> 4) & 0xf]; out[i * 2 + 1] = hx[in[i] & 0xf]; } out[n * 2] = '\0'; }

bool hex_decode(const char *hex, uint8_t *out, size_t out_n) {
    if (!hex || (out_n > 0 && !out) || strlen(hex) != out_n * 2) return false;
    for (size_t i = 0; i < out_n; i++) { int hi = bs_hex_val(hex[i * 2]), lo = bs_hex_val(hex[i * 2 + 1]); if (hi < 0 || lo < 0) return false; out[i] = (uint8_t)((hi << 4) | lo); }
    return true;
}
bool ct_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    size_t la = strlen(a), lb = strlen(b), n = la < lb ? la : lb; volatile uint8_t diff = (la != lb) ? 1U : 0U;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)((uint8_t)a[i] ^ (uint8_t)b[i]);
    return diff == 0;
}

void b64_encode(const uint8_t *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return;
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    buf_reserve(out, ((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((i + 1 < n ? (uint32_t)in[i + 1] : 0) << 8) | (i + 2 < n ? (uint32_t)in[i + 2] : 0);
        char q[4] = { tbl[(v >> 18) & 0x3f], tbl[(v >> 12) & 0x3f], (i + 1 < n) ? tbl[(v >> 6) & 0x3f] : '=', (i + 2 < n) ? tbl[v & 0x3f] : '=' };
        buf_push(out, q, 4);
    }
}

static int b64_char_val(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' : (c >= 'a' && c <= 'z') ? c - 'a' + 26 : (c >= '0' && c <= '9') ? c - '0' + 52 : (c == '+' || c == '-') ? 62 : (c == '/' || c == '_') ? 63 : -1;
}
static bool b64_emit(Buf *out, const int q[4]) {
    if (q[0] < 0 || q[1] < 0) return false;
    uint32_t v = ((uint32_t)q[0] << 18) | ((uint32_t)q[1] << 12) | ((uint32_t)(q[2] >= 0 ? q[2] : 0) << 6) | (uint32_t)(q[3] >= 0 ? q[3] : 0);
    buf_push_c(out, (char)((v >> 16) & 0xff)); if (q[2] >= 0) buf_push_c(out, (char)((v >> 8) & 0xff)); if (q[3] >= 0) buf_push_c(out, (char)(v & 0xff));
    return true;
}

bool b64_decode(const char *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return false;
    size_t orig_len = out->len; int q[4], qlen = 0, pad = 0; bool done = false;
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
    out->len = orig_len; if (out->data) out->data[orig_len] = '\0'; return false;
}

static void read_urandom(uint8_t *dst, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(dst, n);
#else
    size_t got = 0;
    while (got < n) { size_t step = (n - got > 256) ? 256 : (n - got); if (getentropy(dst + got, step) == 0) got += step; else break; }
    if (got == n) return;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { while (got < n) { ssize_t r = read(fd, dst + got, n - got); if (r > 0) got += (size_t)r; else if (r >= 0 || errno != EINTR) break; } close(fd); }
    if (got < n) abort();
#endif
}
void gen_uuid_v4(char out[37]) {
    uint8_t b[16]; read_urandom(b, sizeof(b)); b[6] = (uint8_t)((b[6] & 0x0fU) | 0x40U); b[8] = (uint8_t)((b[8] & 0x3fU) | 0x80U);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
void gen_random_hex(size_t bytes, char *out) {
    if (!out) return;
    uint8_t sbuf[128], *buf = bytes <= sizeof(sbuf) ? sbuf : (uint8_t *)malloc(bytes); if (!buf) abort();
    read_urandom(buf, bytes); hex_encode(buf, bytes, out); if (buf != sbuf) free(buf);
}
uint64_t now_mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L); }
int bs_write_all_fd(int fd, const void *data, size_t len) {
    const char *p = (const char *)data;
    for (size_t off = 0; off < len; ) {
        ssize_t w = write(fd, p + off, len - off);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; if (!w) errno = EIO; return -1; }
        off += (size_t)w;
    }
    return 0;
}
bool bs_is_valid_utf8(const char *s, size_t len) {
    if (!s) return len == 0;
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        size_t n = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (!n || i + n > len) return false;
        for (size_t k = 1; k < n; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        if (n == 3 && ((c == 0xE0 && (unsigned char)s[i + 1] < 0xA0) || (c == 0xED && (unsigned char)s[i + 1] > 0x9F))) return false;
        if (n == 4 && ((c == 0xF0 && (unsigned char)s[i + 1] < 0x90) || (c == 0xF4 && (unsigned char)s[i + 1] > 0x8F))) return false;
        i += n;
    }
    return true;
}
