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
#define ZSTD_MAX_DECOMP_BYTES (64U * 1024U * 1024U)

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
        if (outb.pos > 0) {
            if (out->len + outb.pos > ZSTD_MAX_DECOMP_BYTES) { err = true; break; }
            buf_push(out, tmp, outb.pos);
        }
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
    if (!frame0_only && (err || in_frame)) {
        out->len = (frames > 0) ? frame_start : 0;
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
    size_t total_out = 0;
    if (!is_zstd_magic(chunk, (size_t)n)) {
        do {
            if (total_out + (size_t)n > ZSTD_MAX_DECOMP_BYTES) { rc = -1; break; }
            total_out += (size_t)n;
            buf_push(&lb, chunk, (size_t)n);
            if ((rc = flush_lines(&lb, cb, ctx)) != 0) break;
            n = read_retry(fd, chunk, ZSTD_IO_CHUNK_SIZE);
        } while (n > 0);
        if (rc == 0 && n == 0 && lb.len > 0) {
            size_t len = lb.len; if (lb.data[len - 1] == '\r') len--;
            lb.data[len] = '\0'; rc = cb(lb.data, len, ctx);
        }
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
                if (total_out + outb.pos > ZSTD_MAX_DECOMP_BYTES) { err = true; break; }
                total_out += outb.pos;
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

    if (rc == 0 && !err && !in_frame && n == 0 && lb.len > 0) {
        size_t len = lb.len; if (lb.data[len - 1] == '\r') len--;
        lb.data[len] = '\0'; rc = cb(lb.data, len, ctx);
    }
    if (n < 0 && rc == 0) rc = -1;
    free(out_chunk);
    free(chunk);
    return_dctx(dctx, !err && !in_frame && rc == 0);
    buf_free(&lb);
    close(fd);
    if (rc != 0) return rc;
    return (err && (frames == 0 || total_out > ZSTD_MAX_DECOMP_BYTES)) ? -1 : 0;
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

typedef struct { size_t turn, n_models, n_ttft, n_tps; uint64_t input, output, cached, total, timed_out; double sum_ttft, max_ttft, sum_tps, sum_llm_s; char **models; } TurnUsage;
typedef struct { TurnUsage *rows; size_t n_rows, cap_rows; } UsageAccum;

static int usage_event_cb(const char *line, size_t len, void *vctx) {
    UsageAccum *ua = (UsageAccum *)vctx; Arena a; arena_init(&a, 4096); int rc = 0;
    Json *ev = json_parse(&a, line, len, NULL, 0); const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    if (strcmp(tp, "assistant/message") && strcmp(tp, "assistant/attempt")) goto done;
    const Json *d = json_get(ev, "data"), *u = json_get(d, "usage"), *pf = json_get(d, "perf"), *stream = (!u && d) ? json_get(d, "stream") : NULL;
    for (size_t i = (stream && stream->kind == J_ARR) ? stream->u.arr.len : 0; !u && i > 0; i--) {
        const Json *ch = json_get(stream->u.arr.items[i - 1], "chunk");
        if (!strcmp(json_str(ch, "type", ""), "usage")) u = json_get(ch, "usage");
    }
    if (!u) goto done;
    size_t tnum = (size_t)json_i64(d, "turn", 0);
    int64_t ri = json_i64(u, "inputTokens", 0), ro = json_i64(u, "outputTokens", 0), rc_raw = json_i64(u, "cachedTokens", 0);
    uint64_t inp = ri > 0 ? (uint64_t)ri : 0, outp = ro > 0 ? (uint64_t)ro : 0, cch = rc_raw > 0 ? (uint64_t)rc_raw : 0;
    int64_t tot_raw = json_i64(u, "totalTokens", -1); uint64_t tot = tot_raw >= 0 ? (uint64_t)tot_raw : (inp + outp);
    TurnUsage *row = NULL;
    for (size_t i = 0; i < ua->n_rows && !row; i++) if (ua->rows[i].turn == tnum) row = &ua->rows[i];
    if (!row) {
        if (ua->n_rows == ua->cap_rows) { size_t nc = ua->cap_rows ? ua->cap_rows * 2 : 16; TurnUsage *nr = realloc(ua->rows, nc * sizeof(*nr)); if (!nr) { rc = -1; goto done; } ua->rows = nr; ua->cap_rows = nc; }
        row = &ua->rows[ua->n_rows++]; memset(row, 0, sizeof(*row)); row->turn = tnum;
    }
    row->input += inp; row->output += outp; row->cached += cch; row->total += tot;
    if (pf && pf->kind == J_OBJ) {
        double tt = json_num(pf, "ttftMs", -1.0), tps = json_num(pf, "tokPerSec", -1.0), tm = json_num(pf, "totalMs", 0.0);
        if (tt > 0.0) { row->n_ttft++; row->sum_ttft += tt; if (tt > row->max_ttft) row->max_ttft = tt; }
        if (tm > 0.0) { row->sum_llm_s += tm / 1000.0; row->timed_out += outp; }
        if (tps > 0.0) { row->n_tps++; row->sum_tps += tps; }
    }
    const char *mdl = json_str(json_get(json_get(d, "message"), "source"), "model", "");
    if (*mdl) {
        bool seen = false; for (size_t k = 0; k < row->n_models && !seen; k++) seen = !strcmp(row->models[k], mdl);
        if (!seen) { char **nm = realloc(row->models, (row->n_models + 1) * sizeof(*nm)); if (nm) { row->models = nm; row->models[row->n_models++] = bs_strdup(mdl); } }
    }
done: arena_free(&a); return rc;
}
static int cmp_turn_usage(const void *pa, const void *pb) { const TurnUsage *a = pa, *b = pb; return (a->turn > b->turn) - (a->turn < b->turn); }

int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta;
    if (bs_sess_resolve(id, cwd, &meta) != 0) return -1;
    UsageAccum ua = {0}; int rc = session_stream_events(meta.file, usage_event_cb, &ua);
    if (rc == 0 && ua.n_rows > 1) qsort(ua.rows, ua.n_rows, sizeof(*ua.rows), cmp_turn_usage);
    uint64_t si = 0, so = 0, sc = 0, st = 0, stout = 0; size_t matched = 0, ntt = 0, ntps = 0; double stt = 0, mtt = 0, stps = 0, sllm = 0;
    for (size_t i = 0; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter) {
        matched++; si += ua.rows[i].input; so += ua.rows[i].output; sc += ua.rows[i].cached; st += ua.rows[i].total;
        stout += ua.rows[i].timed_out; sllm += ua.rows[i].sum_llm_s;
        ntt += ua.rows[i].n_ttft; ntps += ua.rows[i].n_tps; stt += ua.rows[i].sum_ttft; stps += ua.rows[i].sum_tps; if (ua.rows[i].max_ttft > mtt) mtt = ua.rows[i].max_ttft;
    }
    double tot_avg_tps = (sllm > 0.0 && stout > 0) ? ((double)stout / sllm) : (ntps ? stps / (double)ntps : 0.0);
    if (rc == 0 && turn_filter >= 0 && matched == 0) rc = -1;
    if (rc == 0 && as_json) {
        buf_push_c(out, '{'); bs_jkv_str(out, false, "session_id", meta.id); bs_jkv_str(out, true, "title", meta.title); buf_puts(out, ",\"turns\":[");
        for (size_t i = 0, f = 1; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter) {
            const TurnUsage *r = &ua.rows[i];
            double rcp = r->input ? round(((double)r->cached / (double)r->input) * 1000.0) / 10.0 : 0.0; if (rcp > 100.0) rcp = 100.0;
            buf_printf(out, "%s{\"turn\":%zu,\"input\":%llu,\"output\":%llu,\"cached\":%llu,\"cache_hit_pct\":%.1f,\"total\":%llu,\"avg_ttft_ms\":%.1f,\"max_ttft_ms\":%.1f,\"avg_tok_s\":%.1f,\"models\":[",
                       f ? "" : ",", r->turn, (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->cached, rcp, (unsigned long long)r->total,
                       r->n_ttft ? r->sum_ttft / (double)r->n_ttft : 0.0, r->max_ttft, (r->sum_llm_s > 0.0 && r->timed_out > 0) ? ((double)r->timed_out / r->sum_llm_s) : (r->n_tps ? r->sum_tps / (double)r->n_tps : 0.0)); f = 0;
            for (size_t k = 0; k < r->n_models; k++) { if (k > 0) buf_push_c(out, ','); bs_jstr(out, r->models[k]); }
            buf_puts(out, "]}");
        }
        double tcp = si ? round(((double)sc / (double)si) * 1000.0) / 10.0 : 0.0; if (tcp > 100.0) tcp = 100.0;
        buf_printf(out, "],\"input\":%llu,\"output\":%llu,\"cached\":%llu,\"cache_hit_pct\":%.1f,\"total\":%llu,\"avg_ttft_ms\":%.1f,\"max_ttft_ms\":%.1f,\"avg_tok_s\":%.1f}\n",
                   (unsigned long long)si, (unsigned long long)so, (unsigned long long)sc, tcp, (unsigned long long)st, ntt ? stt / (double)ntt : 0.0, mtt, tot_avg_tps);
    } else if (rc == 0) {
        buf_printf(out, "session: %s (%s)\n", meta.id, meta.title);
        for (size_t i = 0; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter) {
            const TurnUsage *r = &ua.rows[i];
            double rcp = r->input ? round(((double)r->cached / (double)r->input) * 1000.0) / 10.0 : 0.0; if (rcp > 100.0) rcp = 100.0;
            if (r->n_ttft || r->n_tps) buf_printf(out, "  turn %zu: in=%llu out=%llu cached=%llu (%.0f%%) total=%llu (avg %.0f tok/s, avg TTFT %.0fms, max %.0fms)\n",
                                      r->turn, (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->cached, rcp, (unsigned long long)r->total,
                                      (r->sum_llm_s > 0.0 && r->timed_out > 0) ? ((double)r->timed_out / r->sum_llm_s) : (r->n_tps ? r->sum_tps / (double)r->n_tps : 0.0), r->n_ttft ? r->sum_ttft / (double)r->n_ttft : 0.0, r->max_ttft);
            else buf_printf(out, "  turn %zu: in=%llu out=%llu total=%llu\n", r->turn, (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->total);
        }
        double tcp = si ? round(((double)sc / (double)si) * 1000.0) / 10.0 : 0.0; if (tcp > 100.0) tcp = 100.0;
        if (ntt || ntps) buf_printf(out, "total: in=%llu out=%llu cached=%llu (%.0f%%) total=%llu (avg %.0f tok/s, avg TTFT %.0fms, max %.0fms)\n",
                           (unsigned long long)si, (unsigned long long)so, (unsigned long long)sc, tcp, (unsigned long long)st, tot_avg_tps, ntt ? stt / (double)ntt : 0.0, mtt);
        else buf_printf(out, "total: in=%llu out=%llu total=%llu\n", (unsigned long long)si, (unsigned long long)so, (unsigned long long)st);
    }
    for (size_t i = 0; i < ua.n_rows; i++) str_list_free(ua.rows[i].models, ua.rows[i].n_models);
    free(ua.rows); return rc;
}
