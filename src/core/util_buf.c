#include "bs.h"

/* ---------- Growable byte buffer ---------- */

void buf_init(Buf *b) { if (b) *b = (Buf){0}; }
void buf_free(Buf *b) { if (b) { free(b->data); *b = (Buf){0}; } }
void buf_clear(Buf *b) { if (b) { b->len = 0; if (b->data) b->data[0] = '\0'; } }

void buf_reserve(Buf *b, size_t extra) {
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

void buf_push(Buf *b, const void *p, size_t n) {
    if (!b || (n > 0 && !p)) return;
    buf_reserve(b, n);
    if (n > 0) memcpy(b->data + b->len, p, n);
    b->len += n; b->data[b->len] = '\0';
}

void buf_push_c(Buf *b, char c) { buf_push(b, &c, 1); }
void buf_puts(Buf *b, const char *s) { if (b && s) buf_push(b, s, strlen(s)); }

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
    char *res = b->data ? b->data : (char *)malloc(1);
    if (!res) abort();
    res[b->len] = '\0';
    *b = (Buf){0};
    return res;
}

/* ---------- Bump arena ---------- */

void arena_init(Arena *a, size_t block_size) { if (a) *a = (Arena){ NULL, block_size ? block_size : 4096 }; }

void arena_free(Arena *a) {
    if (!a) return;
    for (ArenaBlock *blk = a->head, *next; blk; blk = next) { next = blk->next; free(blk); }
    a->head = NULL;
}

void *arena_alloc(Arena *a, size_t sz) {
    if (!a) return NULL;
    if (sz == 0) sz = 1;
    if (sz > SIZE_MAX - 7) abort();
    size_t aligned = (sz + 7) & ~(size_t)7;
    if (a->head && a->head->cap - a->head->used >= aligned) {
        void *ptr = a->head->mem + a->head->used;
        a->head->used += aligned;
        return ptr;
    }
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
    char *p = (char *)arena_alloc(a, n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* ---------- Time, Filesystem & Path Helpers ---------- */

uint64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

void format_iso_utc(uint64_t ms, char out[32]) {
    if (!out) return;
    time_t sec = (time_t)(ms / 1000ULL);
    struct tm t;
    if (!gmtime_r(&sec, &t)) { snprintf(out, 32, "1970-01-01T00:00:00.000Z"); return; }
    snprintf(out, 32, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
             (unsigned)(t.tm_year + 1900) % 10000U, (unsigned)(t.tm_mon + 1) % 100U,
             (unsigned)t.tm_mday % 100U, (unsigned)t.tm_hour % 100U,
             (unsigned)t.tm_min % 100U, (unsigned)t.tm_sec % 100U, (unsigned)(ms % 1000ULL));
}

static int mkdir_one(const char *dir, mode_t mode) {
    if (mkdir(dir, mode) == 0) return 0;
    if (errno != EEXIST) return -1;
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    return 0;
}

int ensure_dir_p(const char *path, mode_t mode) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    size_t len = strlen(path);
    char sbuf[PATH_MAX], *tmp = len < sizeof(sbuf) ? sbuf : (char *)malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    int rc = 0;
    for (size_t i = 1; i < len && rc == 0; i++) {
        if (tmp[i] == '/') { tmp[i] = '\0'; rc = mkdir_one(tmp, mode); tmp[i] = '/'; }
    }
    if (rc == 0) rc = mkdir_one(tmp, mode);
    int saved = errno; if (tmp != sbuf) free(tmp); errno = saved;
    return rc;
}

int write_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    if (!path || !*path || (len > 0 && !data)) { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/');
    char tmpl[PATH_MAX];
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen > 0) {
            if (dlen >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
            memcpy(tmpl, path, dlen); tmpl[dlen] = '\0';
            if (ensure_dir_p(tmpl, 0755) != 0) return -1;
        }
        int n = snprintf(tmpl, sizeof(tmpl), "%.*s/.bs.tmp.XXXXXX", (int)(dlen > 0 ? dlen : 1), dlen > 0 ? path : "");
        if (n < 0 || (size_t)n >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
    } else snprintf(tmpl, sizeof(tmpl), ".bs.tmp.XXXXXX");

    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t w = 0; w < len; ) {
        ssize_t r = write(fd, p + w, len - w);
        if (r > 0) w += (size_t)r; else if (r >= 0 || errno != EINTR) goto fail;
    }
    if (fchmod(fd, mode) != 0 || (fsync(fd) != 0 && errno != EINVAL)) goto fail;
    if (close(fd) != 0) { fd = -1; goto fail; }
    fd = -1;
    if (rename(tmpl, path) != 0) goto fail;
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
    size_t cap = 64, n = 0;
    Seg *segs = (Seg *)malloc(cap * sizeof(Seg));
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
        const char *dir = dlen > 0 ? p : "."; size_t dir_len = dlen > 0 ? dlen : 1;
        while (dir_len > 1 && dir[dir_len - 1] == '/') dir_len--;
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%.*s%s%s", (int)dir_len, dir, (dir_len == 1 && dir[0] == '/') ? "" : "/", name);
        if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < out_cap &&
            stat(cand, &st) == 0 && !S_ISDIR(st.st_mode) && access(cand, X_OK) == 0) {
            memcpy(out, cand, (size_t)n + 1); return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

int set_file_mtime_ms(const char *path, uint64_t mtime_ms) {
    if (!path) { errno = EINVAL; return -1; }
    struct timespec times[2] = { { 0, UTIME_OMIT }, { (time_t)(mtime_ms / 1000ULL), (long)((mtime_ms % 1000ULL) * 1000000ULL) } };
    return utimensat(AT_FDCWD, path, times, 0);
}

/* ---------- Glob & String Helpers ---------- */

static bool glob_class_match(const char *pat, size_t *consumed, unsigned char ch) {
    size_t i = 1;
    bool neg = (pat[i] == '!' || pat[i] == '^'), matched = false, first = true;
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
    size_t tlen = strlen(text);
    uint8_t s_cur[512], s_nxt[512];
    uint8_t *cur = (tlen + 1 <= sizeof(s_cur)) ? s_cur : (uint8_t *)malloc(tlen + 1);
    uint8_t *nxt = (tlen + 1 <= sizeof(s_nxt)) ? s_nxt : (uint8_t *)malloc(tlen + 1);
    if (!cur || !nxt) abort();
    memset(cur, 0, tlen + 1); cur[0] = 1;

    for (size_t pi = 0; pat[pi] != '\0'; ) {
        memset(nxt, 0, tlen + 1);
        if (pat[pi] == '*' && pat[pi + 1] == '*') {
            while (pat[pi + 1] == '*') pi++;
            bool slash = (pat[pi + 1] == '/'), active = false;
            pi += slash ? 2 : 1;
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
                if (pat[pi] == '?' ? (tc != '/')
                    : clen > 0     ? (tc != '/' && glob_class_match(pat + pi, &d, tc))
                    :                (tc == (unsigned char)pat[pi])) nxt[j] = 1;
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
    size_t len = strlen(s + start);
    while (len > 0 && is_ascii_ws(s[start + len - 1])) len--;
    if (start > 0 && len > 0) memmove(s, s + start, len);
    s[len] = '\0';
}

char *bs_strdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s); char *p = (char *)malloc(len + 1);
    return p ? (char *)memcpy(p, s, len + 1) : NULL;
}

void str_list_free(char **items, size_t n) {
    if (items) { for (size_t i = 0; i < n; i++) free(items[i]); free(items); }
}
