#include "bs.h"
#include <dlfcn.h>

typedef struct ZSTD_CCtx_s ZSTD_CCtx;
typedef struct ZSTD_DCtx_s ZSTD_DCtx;

typedef struct { const void *src; size_t size; size_t pos; } ZSTD_inBuffer;
typedef struct { void *dst; size_t size; size_t pos; } ZSTD_outBuffer;

typedef struct {
    bool loaded;
    void *handle;
    ZSTD_CCtx *(*createCCtx)(void);
    size_t (*freeCCtx)(ZSTD_CCtx *);
    size_t (*compressCCtx)(ZSTD_CCtx *, void *, size_t, const void *, size_t, int);
    ZSTD_DCtx *(*createDCtx)(void);
    size_t (*freeDCtx)(ZSTD_DCtx *);
    size_t (*decompressStream)(ZSTD_DCtx *, ZSTD_outBuffer *, ZSTD_inBuffer *);
    unsigned (*isError)(size_t);
    size_t (*compressBound)(size_t);
    size_t (*dStreamInSize)(void);
    size_t (*dStreamOutSize)(void);
} ZstdApi;

#define ZSTD_IO_CHUNK_SIZE 65536U

static ZstdApi g_zstd;
static pthread_once_t g_zstd_once = PTHREAD_ONCE_INIT;

static bool is_zstd_magic(const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    return n >= 4 && b[0] == 0x28 && b[1] == 0xb5 && b[2] == 0x2f && b[3] == 0xfd;
}

static void zstd_load_once(void) {
    static const char *const libs[] = {
#if defined(__APPLE__)
        "/opt/homebrew/lib/libzstd.1.dylib", "/usr/local/lib/libzstd.1.dylib",
        "libzstd.1.dylib", "libzstd.dylib",
#else
        "libzstd.so.1", "libzstd.so",
#endif
        NULL
    };
    for (size_t i = 0; libs[i]; i++) {
        void *h = dlopen(libs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!h) continue;
        ZstdApi a = {0};
        a.handle = h;
#define LOAD_SYM(dst, nm) do { void *s_ = dlsym(h, nm); memcpy(&(dst), &s_, sizeof(s_)); } while (0)
        LOAD_SYM(a.createCCtx, "ZSTD_createCCtx");
        LOAD_SYM(a.freeCCtx, "ZSTD_freeCCtx");
        LOAD_SYM(a.compressCCtx, "ZSTD_compressCCtx");
        LOAD_SYM(a.createDCtx, "ZSTD_createDCtx");
        LOAD_SYM(a.freeDCtx, "ZSTD_freeDCtx");
        LOAD_SYM(a.decompressStream, "ZSTD_decompressStream");
        LOAD_SYM(a.isError, "ZSTD_isError");
        LOAD_SYM(a.compressBound, "ZSTD_compressBound");
        LOAD_SYM(a.dStreamInSize, "ZSTD_DStreamInSize");
        LOAD_SYM(a.dStreamOutSize, "ZSTD_DStreamOutSize");
#undef LOAD_SYM
        if (a.createCCtx && a.freeCCtx && a.compressCCtx && a.createDCtx &&
            a.freeDCtx && a.decompressStream && a.isError && a.compressBound &&
            a.dStreamInSize && a.dStreamOutSize) {
            a.loaded = true;
            g_zstd = a;
            return;
        }
        dlclose(h);
    }
}

bool zstd_available(void) {
    pthread_once(&g_zstd_once, zstd_load_once);
    return g_zstd.loaded;
}

static ZSTD_CCtx *borrow_cctx(void) {
    return g_zstd.createCCtx();
}

static void return_cctx(ZSTD_CCtx *c) {
    if (c) g_zstd.freeCCtx(c);
}

static ZSTD_DCtx *borrow_dctx(void) {
    return g_zstd.createDCtx();
}

static void return_dctx(ZSTD_DCtx *d, bool clean) {
    (void)clean;
    if (d) g_zstd.freeDCtx(d);
}

static ssize_t read_retry(int fd, void *dst, size_t cap) {
    size_t tot = 0;
    while (tot < cap) {
        ssize_t n = read(fd, (char *)dst + tot, cap - tot);
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        tot += (size_t)n;
    }
    return (ssize_t)tot;
}

int zstd_compress_frame(const void *src, size_t len, int level, Buf *out) {
    if (!out || !zstd_available()) return -1;
    if (level <= 0) level = 3;
    size_t bound = g_zstd.compressBound(len);
    buf_reserve(out, bound + 1);
    ZSTD_CCtx *cctx = borrow_cctx();
    if (!cctx) return -1;
    size_t rc = g_zstd.compressCCtx(cctx, out->data + out->len, bound, src ? src : "", len, level);
    return_cctx(cctx);
    if (g_zstd.isError(rc)) return -1;
    out->len += rc;
    out->data[out->len] = '\0';
    return 0;
}

static int decode_mem(const void *src, size_t len, bool frame0_only, Buf *out, size_t *out_pos) {
    if (!zstd_available()) return -1;
    ZSTD_DCtx *dctx = borrow_dctx();
    if (!dctx) return -1;
    char *tmp = malloc(ZSTD_IO_CHUNK_SIZE);
    if (!tmp) { return_dctx(dctx, false); return -1; }
    ZSTD_inBuffer inb = { src, len, 0 };
    size_t frames = 0, frame_start = 0, ret = 1;
    bool in_frame = false, err = false;

    for (;;) {
        if (!in_frame) {
            if (inb.pos >= inb.size) break;
            frame_start = out->len;
            in_frame = true;
        }
        ZSTD_outBuffer outb = { tmp, ZSTD_IO_CHUNK_SIZE, 0 };
        ret = g_zstd.decompressStream(dctx, &outb, &inb);
        if (outb.pos > 0) buf_push(out, tmp, outb.pos);
        if (g_zstd.isError(ret)) { err = true; break; }
        if (ret == 0) {
            frames++;
            in_frame = false;
            if (frame0_only) break;
        } else if (inb.pos == inb.size && outb.pos < outb.size) {
            break;
        }
    }
    free(tmp);
    if (!frame0_only && (err || in_frame) && frames > 0) {
        out->len = frame_start;
        if (out->data) out->data[out->len] = '\0';
    }
    if (out_pos) *out_pos = inb.pos;
    bool ok = frame0_only ? (!err && ret == 0) : (frames > 0 || (!err && out->len > 0));
    return_dctx(dctx, !err && !in_frame);
    return ok ? 0 : -1;
}

int zstd_decompress_all(const void *src, size_t len, Buf *out) {
    if (!out) return -1;
    buf_clear(out);
    if (len == 0) return 0;
    if (!is_zstd_magic(src, len)) { buf_push(out, src, len); return 0; }
    return decode_mem(src, len, false, out, NULL);
}

static void trim_first_line(Buf *b) {
    if (!b->data) return;
    char *nl = memchr(b->data, '\n', b->len);
    if (nl) b->len = (size_t)(nl - b->data);
    while (b->len > 0 && b->data[b->len - 1] == '\r') b->len--;
    b->data[b->len] = '\0';
}

int zstd_read_frame0(const char *path, Buf *out_line) {
    if (!path || !out_line) return -1;
    buf_clear(out_line);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    unsigned char *buf = malloc(ZSTD_IO_CHUNK_SIZE);
    if (!buf) { close(fd); return -1; }
    ssize_t n = read_retry(fd, buf, ZSTD_IO_CHUNK_SIZE);
    if (n <= 0) { free(buf); close(fd); return -1; }

    if (!is_zstd_magic(buf, (size_t)n)) {
        buf_push(out_line, buf, (size_t)n);
        if (!memchr(out_line->data, '\n', out_line->len) && (size_t)n == ZSTD_IO_CHUNK_SIZE) {
            while ((n = read_retry(fd, buf, ZSTD_IO_CHUNK_SIZE)) > 0) {
                buf_push(out_line, buf, (size_t)n);
                if (memchr(buf, '\n', (size_t)n)) break;
            }
        }
        free(buf);
        close(fd);
        if (n < 0) return -1;
        trim_first_line(out_line);
        return 0;
    }

    size_t f1 = (size_t)n;
    for (size_t i = 4; i + 4 <= (size_t)n; i++) {
        if (is_zstd_magic(buf + i, 4)) { f1 = i; break; }
    }
    if (decode_mem(buf, f1, true, out_line, NULL) == 0) {
        free(buf);
        close(fd);
        trim_first_line(out_line);
        return 0;
    }
    /* Expand only if Frame 0 spans >64 KB or contained magic bytes before frame end. */
    Buf full;
    buf_init(&full);
    buf_push(&full, buf, (size_t)n);
    while ((n = read_retry(fd, buf, ZSTD_IO_CHUNK_SIZE)) > 0) buf_push(&full, buf, (size_t)n);
    free(buf);
    close(fd);
    buf_clear(out_line);
    int rc = (n < 0) ? -1 : decode_mem(full.data, full.len, true, out_line, NULL);
    buf_free(&full);
    if (rc == 0) trim_first_line(out_line);
    return rc;
}

static int flush_lines(Buf *lb, zstd_line_cb cb, void *ctx) {
    if (!lb->data || lb->len == 0) return 0;
    size_t start = 0;
    for (;;) {
        char *nl = memchr(lb->data + start, '\n', lb->len - start);
        if (!nl) break;
        size_t end = (size_t)(nl - lb->data), len = end - start;
        if (len > 0 && lb->data[start + len - 1] == '\r') len--;
        char saved = lb->data[start + len];
        lb->data[start + len] = '\0';
        int rc = cb(lb->data + start, len, ctx);
        lb->data[start + len] = saved;
        if (rc != 0) return rc;
        start = end + 1;
    }
    if (start > 0) {
        size_t rem = lb->len - start;
        if (rem > 0) memmove(lb->data, lb->data + start, rem);
        lb->len = rem;
        lb->data[rem] = '\0';
    }
    return 0;
}

int zstd_stream_lines(const char *path, zstd_line_cb cb, void *ctx) {
    if (!path || !cb) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char *chunk = malloc(ZSTD_IO_CHUNK_SIZE);
    if (!chunk) { close(fd); return -1; }
    ssize_t n = read_retry(fd, chunk, ZSTD_IO_CHUNK_SIZE);
    if (n <= 0) { free(chunk); close(fd); return n < 0 ? -1 : 0; }

    Buf lb;
    buf_init(&lb);
    int rc = 0;
    if (!is_zstd_magic(chunk, (size_t)n)) {
        do {
            buf_push(&lb, chunk, (size_t)n);
            if ((rc = flush_lines(&lb, cb, ctx)) != 0) break;
            n = read_retry(fd, chunk, ZSTD_IO_CHUNK_SIZE);
        } while (n > 0);
        if (n < 0 && rc == 0) rc = -1;
        free(chunk);
        buf_free(&lb);
        close(fd);
        return rc;
    }
    if (!zstd_available()) { free(chunk); buf_free(&lb); close(fd); return -1; }

    ZSTD_DCtx *dctx = borrow_dctx();
    char *out_chunk = dctx ? malloc(ZSTD_IO_CHUNK_SIZE) : NULL;
    if (!dctx || !out_chunk) { free(out_chunk); if (dctx) return_dctx(dctx, false); free(chunk); buf_free(&lb); close(fd); return -1; }
    size_t frames = 0, ret = 0;
    bool in_frame = false, err = false;

    do {
        ZSTD_inBuffer inb = { chunk, (size_t)n, 0 };
        for (;;) {
            if (!in_frame) {
                if (inb.pos >= inb.size) break;
                in_frame = true;
            }
            ZSTD_outBuffer outb = { out_chunk, ZSTD_IO_CHUNK_SIZE, 0 };
            ret = g_zstd.decompressStream(dctx, &outb, &inb);
            if (outb.pos > 0) {
                buf_push(&lb, out_chunk, outb.pos);
                if ((rc = flush_lines(&lb, cb, ctx)) != 0) break;
            }
            if (g_zstd.isError(ret)) { err = true; break; }
            if (ret == 0) { frames++; in_frame = false; }
            else if (inb.pos == inb.size && outb.pos < outb.size) break;
        }
        if (rc != 0 || err) break;
        n = read_retry(fd, chunk, ZSTD_IO_CHUNK_SIZE);
    } while (n > 0);

    if (n < 0 && rc == 0) rc = -1;
    free(out_chunk);
    free(chunk);
    return_dctx(dctx, !err && !in_frame && rc == 0);
    buf_free(&lb);
    close(fd);
    if (rc != 0) return rc;
    return (err && frames == 0) ? -1 : 0;
}

int zstd_rewrite_frame0(const char *path, const char *new_line, size_t new_len, Buf *out_bytes) {
    if (!path || !new_line || !out_bytes) return -1;
    buf_clear(out_bytes);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char *tmp = malloc(ZSTD_IO_CHUNK_SIZE);
    if (!tmp) { close(fd); return -1; }
    Buf raw;
    buf_init(&raw);
    ssize_t n;
    while ((n = read_retry(fd, tmp, ZSTD_IO_CHUNK_SIZE)) > 0) buf_push(&raw, tmp, (size_t)n);
    free(tmp);
    close(fd);
    if (n < 0) { buf_free(&raw); return -1; }

    while (new_len > 0 && (new_line[new_len - 1] == '\n' || new_line[new_len - 1] == '\r')) new_len--;
    if (!is_zstd_magic(raw.data, raw.len)) {
        const char *nl = raw.data ? memchr(raw.data, '\n', raw.len) : NULL;
        buf_push(out_bytes, new_line, new_len);
        if (nl) buf_push(out_bytes, nl, raw.len - (size_t)(nl - raw.data));
        else buf_push_c(out_bytes, '\n');
        buf_free(&raw);
        return 0;
    }

    Buf f0_plain, f0_new;
    buf_init(&f0_plain);
    buf_init(&f0_new);
    size_t f0_end = 0;
    int rc = decode_mem(raw.data, raw.len, true, &f0_plain, &f0_end);
    if (rc == 0) {
        buf_push(&f0_new, new_line, new_len);
        const char *nl = f0_plain.data ? memchr(f0_plain.data, '\n', f0_plain.len) : NULL;
        if (nl) buf_push(&f0_new, nl, f0_plain.len - (size_t)(nl - f0_plain.data));
        else buf_push_c(&f0_new, '\n');
        rc = zstd_compress_frame(f0_new.data, f0_new.len, 3, out_bytes);
        if (rc == 0 && f0_end < raw.len) buf_push(out_bytes, raw.data + f0_end, raw.len - f0_end);
    }
    buf_free(&f0_plain);
    buf_free(&f0_new);
    buf_free(&raw);
    return rc;
}
