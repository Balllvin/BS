#include "bs_agent.h"

/* ---------- URL Parsing & Redirect Resolution ---------- */

typedef struct { bool is_https; char host[256], host_header[272], path[2048]; uint16_t port; } ParsedUrl;

static bool has_ctl_or_ws(const char *s, bool allow_sp) { for (; s && *s; s++) { unsigned char c = (unsigned char)*s; if (c < 0x20 || c == 0x7f || (!allow_sp && c == ' ')) return true; } return false; }
static int parse_url(const char *url, ParsedUrl *out) {
    if (!url || !out || has_ctl_or_ws(url, false)) return -1;
    *out = (ParsedUrl){0};
    const char *p = NULL;
    if (strncasecmp(url, "https://", 8) == 0) { out->is_https = true; out->port = 443; p = url + 8; }
    else if (strncasecmp(url, "http://", 7) == 0) { out->port = 80; p = url + 7; }
    else return -1;

    const char *path_end = p + strcspn(p, "#"), *auth_end = p + strcspn(p, "/?#");
    const char *at = memchr(p, '@', (size_t)(auth_end - p));
    const char *hs = at ? (at + 1) : p, *pcolon = NULL;
    if (hs >= auth_end) return -1;

    bool is_ipv6 = (*hs == '[');
    if (is_ipv6) {
        const char *rb = memchr(hs + 1, ']', (size_t)(auth_end - (hs + 1)));
        if (!rb || rb == hs + 1 || (size_t)(rb - hs - 1) >= sizeof(out->host)) return -1;
        memcpy(out->host, hs + 1, (size_t)(rb - hs - 1));
        if (rb + 1 < auth_end) { if (rb[1] != ':') return -1; pcolon = rb + 1; }
    } else {
        pcolon = memchr(hs, ':', (size_t)(auth_end - hs));
        size_t hlen = pcolon ? (size_t)(pcolon - hs) : (size_t)(auth_end - hs);
        if (hlen == 0 || hlen >= sizeof(out->host)) return -1;
        memcpy(out->host, hs, hlen);
    }

    if (pcolon) {
        if (pcolon + 1 >= auth_end) return -1;
        unsigned long pv = 0;
        for (const char *c = pcolon + 1; c < auth_end; c++)
            if (!isdigit((unsigned char)*c) || (pv = pv * 10 + (unsigned long)(*c - '0')) > 65535UL) return -1;
        if (pv == 0) return -1;
        out->port = (uint16_t)pv;
    }
    if (out->port != (out->is_https ? 443 : 80)) snprintf(out->host_header, sizeof(out->host_header), is_ipv6 ? "[%s]:%u" : "%s:%u", out->host, (unsigned)out->port);
    else snprintf(out->host_header, sizeof(out->host_header), is_ipv6 ? "[%s]" : "%s", out->host);

    size_t plen = (size_t)(path_end - auth_end);
    if (plen == 0) strcpy(out->path, "/");
    else {
        size_t ns = (*auth_end == '?') ? 1 : 0; if (ns + plen >= sizeof(out->path)) return -1;
        if (ns) { out->path[0] = '/'; }
        memcpy(out->path + ns, auth_end, plen);
    }
    return 0;
}

static int resolve_redirect_url(const ParsedUrl *cur, const char *loc, Buf *out) {
    if (!cur || !loc || !loc[0] || !out || has_ctl_or_ws(loc, false)) return -1;
    buf_clear(out);
    if (strncasecmp(loc, "http://", 7) == 0 || strncasecmp(loc, "https://", 8) == 0) { buf_puts(out, loc); return 0; }
    const char *scheme = cur->is_https ? "https" : "http";
    if (strncmp(loc, "//", 2) == 0) { buf_printf(out, "%s:%s", scheme, loc); return 0; }
    if (loc[0] == '/') { buf_printf(out, "%s://%s%s", scheme, cur->host_header, loc); return 0; }

    const char *q = strchr(cur->path, '?');
    size_t plen = q ? (size_t)(q - cur->path) : strlen(cur->path);
    buf_printf(out, "%s://%s", scheme, cur->host_header);
    if (loc[0] != '?') {
        size_t dir_len = 1;
        for (size_t i = plen; i > 0; i--) if (cur->path[i - 1] == '/') { dir_len = i; break; }
        plen = dir_len;
    }
    buf_push(out, cur->path, plen); buf_puts(out, loc); return 0;
}

/* ---------- HTTP/1.1 Framing & Streaming ---------- */

typedef struct { int status, retry_after_ms; bool has_content_length, is_chunked, conn_close; uint64_t content_length; char *content_type, *location, *mcp_session_id; } ParsedHead;
static void parsed_head_free(ParsedHead *h) { if (h) { free(h->content_type); free(h->location); free(h->mcp_session_id); memset(h, 0, sizeof(*h)); } }
static bool parse_nonneg_i64(const char *s, size_t n, int64_t *out) {
    if (!n) return false;
    int64_t v = 0;
    for (size_t i = 0; i < n; i++) { if (!isdigit((unsigned char)s[i])) return false; if (v < 1000000000LL) v = v * 10 + (s[i] - '0'); }
    *out = v; return true;
}
#define HDR_IS(p, nl, lit) ((nl) == sizeof(lit) - 1 && strncasecmp((p), (lit), sizeof(lit) - 1) == 0)

static int parse_http_head_block(const char *block, size_t len, ParsedHead *out) {
    memset(out, 0, sizeof(*out));
    const char *p = block, *end = block + len, *eol = memchr(p, '\n', len);
    size_t ll = eol ? (size_t)(eol - p) : len;
    if (ll > 0 && p[ll - 1] == '\r') ll--;
    if (ll < 12 || strncasecmp(p, "HTTP/1.", 7) != 0) return -1;
    if (p[7] == '0') out->conn_close = true;

    const char *sp = memchr(p, ' ', ll);
    if (!sp || (size_t)(p + ll - sp) < 4 ||
        !isdigit((unsigned char)sp[1]) || !isdigit((unsigned char)sp[2]) || !isdigit((unsigned char)sp[3])) return -1;
    out->status = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + (sp[3] - '0');

    for (p = eol ? (eol + 1) : end; p < end; p = eol ? (eol + 1) : end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        ll = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        const char *col = memchr(p, ':', ll);
        if (!col) continue;
        size_t nl = (size_t)(col - p), vl = ll - nl - 1;
        const char *val = col + 1;
        while (vl > 0 && (*val == ' ' || *val == '\t')) { val++; vl--; }
        while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) vl--;

        char vbuf[512];
        size_t cn = (vl < sizeof(vbuf) - 1) ? vl : sizeof(vbuf) - 1;
        memcpy(vbuf, val, cn); vbuf[cn] = '\0';
        if (HDR_IS(p, nl, "Content-Length")) {
            uint64_t cl = 0; bool ok = (vl > 0);
            for (size_t i = 0; i < vl && ok; i++) { if (!isdigit((unsigned char)val[i]) || cl > (UINT64_MAX - 9) / 10) ok = false; else cl = cl * 10 + (uint64_t)(val[i] - '0'); }
            if (!ok || (out->has_content_length && out->content_length != cl)) return -1;
            out->has_content_length = true; out->content_length = cl;
        } else if (HDR_IS(p, nl, "Transfer-Encoding")) { if (strcasestr(vbuf, "chunked")) out->is_chunked = true;
        } else if (HDR_IS(p, nl, "Connection")) { if (strcasestr(vbuf, "close")) out->conn_close = true; else if (strcasestr(vbuf, "keep-alive")) out->conn_close = false;
        } else if (HDR_IS(p, nl, "Content-Type") || HDR_IS(p, nl, "Location") || (HDR_IS(p, nl, "Mcp-Session-Id") && vl > 0)) {
            char **dst = HDR_IS(p, nl, "Location") ? &out->location : HDR_IS(p, nl, "Content-Type") ? &out->content_type : &out->mcp_session_id;
            free(*dst); if ((*dst = malloc(vl + 1))) { memcpy(*dst, val, vl); (*dst)[vl] = '\0'; }
        } else if (HDR_IS(p, nl, "Retry-After-Ms")) {
            int64_t ms = 0; if (parse_nonneg_i64(val, vl, &ms)) out->retry_after_ms = (ms > 60000) ? 60000 : (int)ms;
        } else if (HDR_IS(p, nl, "Retry-After") && out->retry_after_ms == 0) {
            int64_t sec = 0; if (parse_nonneg_i64(val, vl, &sec)) out->retry_after_ms = (sec >= 60) ? 60000 : (int)(sec * 1000);
        }
    }
    if (out->is_chunked) { if (out->has_content_length) out->conn_close = true; out->has_content_length = false; out->content_length = 0; }
    return 0;
}

static ssize_t rx_read_until(NetHttpConn *c, Buf *rx, size_t max_len, int timeout_ms,
                             volatile sig_atomic_t *cancel, bool blank_line, size_t *sep_len) {
    char tmp[65536];
    for (;;) {
        if (blank_line) {
            for (size_t i = 0; i + 1 < rx->len; i++) {
                if (i + 3 < rx->len && memcmp(rx->data + i, "\r\n\r\n", 4) == 0) { *sep_len = 4; return (ssize_t)i; }
                if (rx->data[i] == '\n' && rx->data[i + 1] == '\n') { *sep_len = 2; return (ssize_t)i; }
            }
        } else {
            const char *nl = rx->len ? memchr(rx->data, '\n', rx->len) : NULL;
            if (nl) { *sep_len = 1; return (ssize_t)(nl - rx->data); }
        }
        if (rx->len >= max_len) return -1;
        ssize_t n = net_io_read_some(c->fd, c->ssl, tmp, sizeof(tmp), timeout_ms, cancel);
        if (n <= 0) return (n == -2) ? -2 : -1;
        buf_push(rx, tmp, (size_t)n);
    }
}

static int http_read_headers(NetHttpConn *c, Buf *rx, int timeout_ms, volatile sig_atomic_t *cancel, ParsedHead *out) {
    for (;;) {
        size_t sep = 0;
        ssize_t hend = rx_read_until(c, rx, NET_HTTP_MAX_HEADER_BYTES, timeout_ms, cancel, true, &sep);
        if (hend < 0) return (int)hend;
        if (parse_http_head_block(rx->data, (size_t)hend, out) != 0) return -1;
        buf_consume(rx, (size_t)hend + sep);
        if (out->status < 100 || out->status >= 200 || out->status == 101) return 0;
        parsed_head_free(out);
    }
}

static int stream_body_bytes(NetHttpConn *c, Buf *rx, uint64_t rem, bool until_eof, int timeout_ms,
                             volatile sig_atomic_t *cancel, http_chunk_cb cb, void *ctx) {
    char tmp[65536];
    while (until_eof || rem > 0) {
        if (rx->len > 0) {
            size_t take = (!until_eof && rem < (uint64_t)rx->len) ? (size_t)rem : rx->len;
            int crc = cb(rx->data, take, ctx);
            buf_consume(rx, take);
            if (!until_eof) rem -= take;
            if (crc != 0) return crc;
            continue;
        }
        size_t want = (!until_eof && rem < sizeof(tmp)) ? (size_t)rem : sizeof(tmp);
        ssize_t n = net_io_read_some(c->fd, c->ssl, tmp, want, timeout_ms, cancel);
        if (n == 0 && until_eof) return 0;
        if (n <= 0) return (n == -2) ? -2 : -1;
        if (!until_eof) rem -= (uint64_t)n;
        int crc = cb(tmp, (size_t)n, ctx);
        if (crc != 0) return crc;
    }
    return 0;
}

static int stream_chunked_body(NetHttpConn *c, Buf *rx, int timeout_ms,
                               volatile sig_atomic_t *cancel, http_chunk_cb cb, void *ctx) {
    for (;;) {
        size_t sep = 0;
        ssize_t ll = rx_read_until(c, rx, 4096, timeout_ms, cancel, false, &sep);
        if (ll < 0) return (int)ll;
        size_t slen = (ll > 0 && rx->data[ll - 1] == '\r') ? (size_t)ll - 1 : (size_t)ll;
        const char *semi = memchr(rx->data, ';', slen);
        if (semi) slen = (size_t)(semi - rx->data);
        while (slen > 0 && (rx->data[slen - 1] == ' ' || rx->data[slen - 1] == '\t')) slen--;
        if (slen == 0) return -1;

        uint64_t chunk_rem = 0;
        for (size_t i = 0; i < slen; i++) {
            char ch = rx->data[i];
            uint64_t d = (ch >= '0' && ch <= '9') ? (uint64_t)(ch - '0') :
                         (ch >= 'a' && ch <= 'f') ? (uint64_t)(ch - 'a' + 10) :
                         (ch >= 'A' && ch <= 'F') ? (uint64_t)(ch - 'A' + 10) : 16;
            if (d >= 16 || chunk_rem > (UINT64_MAX - d) / 16) return -1;
            chunk_rem = chunk_rem * 16 + d;
        }
        buf_consume(rx, (size_t)ll + 1);
        if (chunk_rem == 0) {
            for (;;) {
                ssize_t tl = rx_read_until(c, rx, NET_HTTP_MAX_HEADER_BYTES, timeout_ms, cancel, false, &sep);
                if (tl < 0) return (int)tl;
                bool blank = (tl == 0 || (tl == 1 && rx->data[0] == '\r'));
                buf_consume(rx, (size_t)tl + 1);
                if (blank) return 0;
            }
        }
        int drc = stream_body_bytes(c, rx, chunk_rem, false, timeout_ms, cancel, cb, ctx);
        if (drc != 0) return drc;
        ssize_t crlf_l = rx_read_until(c, rx, 16, timeout_ms, cancel, false, &sep);
        if (crlf_l < 0 || crlf_l > 1 || (crlf_l == 1 && rx->data[0] != '\r')) return -1;
        buf_consume(rx, (size_t)crlf_l + 1);
    }
}

static int http_read_chunked_or_len(NetHttpConn *c, const ParsedHead *head, const char *method,
                                    Buf *rx, int timeout_ms, volatile sig_atomic_t *cancel,
                                    http_chunk_cb cb, void *ctx) {
    if (strcasecmp(method, "HEAD") == 0 || head->status == 204 || head->status == 304) return 0;
    if (head->is_chunked) return stream_chunked_body(c, rx, timeout_ms, cancel, cb, ctx);
    if (!head->has_content_length) c->keep_alive = false;
    return stream_body_bytes(c, rx, head->content_length, !head->has_content_length, timeout_ms, cancel, cb, ctx);
}

/* ---------- Shared Redirect & Roundtrip Driver ---------- */

typedef struct { Buf *buf; size_t max_bytes, seen; } BufSinkCtx;
typedef struct { NetHttpConn conn; Buf rx; ParsedHead head; char method[32]; } HttpXfer;

static int buf_sink_cb(const char *data, size_t len, void *ctx) {
    BufSinkCtx *s = (BufSinkCtx *)ctx;
    if (len > s->max_bytes - s->seen) return -1;
    s->seen += len;
    if (s->buf) buf_push(s->buf, data, len);
    return 0;
}

static void http_xfer_end(HttpXfer *x, bool release) { if (release) net_pool_release(&x->conn); else net_conn_close(&x->conn); buf_free(&x->rx); parsed_head_free(&x->head); }

static void build_http_request(const ParsedUrl *u, const char *method, const HttpHeader *headers,
                               size_t n_headers, const void *body, size_t body_len,
                               bool strip_auth, bool strip_ct, Buf *out) {
    bool has_ua = false, has_acc = false, has_conn = false;
    buf_clear(out);
    buf_printf(out, "%s %s HTTP/1.1\r\nHost: %s\r\n", method, u->path, u->host_header);
    for (size_t i = 0; i < n_headers; i++) {
        const char *hn = headers[i].name, *hv = headers[i].value;
        if (!hn || !hv || has_ctl_or_ws(hn, false) || has_ctl_or_ws(hv, true)) continue;
        if (strcasecmp(hn, "User-Agent") == 0) has_ua = true;
        else if (strcasecmp(hn, "Accept") == 0) has_acc = true;
        else if (strcasecmp(hn, "Connection") == 0) has_conn = true;
        if (strcasecmp(hn, "Host") == 0 || strcasecmp(hn, "Content-Length") == 0 || strcasecmp(hn, "Transfer-Encoding") == 0 ||
            (strip_auth && (strcasecmp(hn, "Authorization") == 0 || strcasecmp(hn, "Proxy-Authorization") == 0 || strcasecmp(hn, "Cookie") == 0 ||
                            strcasecmp(hn, "x-api-key") == 0 || strcasecmp(hn, "x-goog-api-key") == 0)) ||
            (strip_ct && strcasecmp(hn, "Content-Type") == 0)) continue;
        buf_printf(out, "%s: %s\r\n", hn, hv);
    }
    if (!has_ua) buf_printf(out, "User-Agent: %s/%s\r\n", BS_COMMAND, BS_VERSION);
    if (!has_acc) buf_puts(out, "Accept: */*\r\n");
    if (!has_conn) buf_puts(out, "Connection: keep-alive\r\n");
    if (body_len > 0 || strcasecmp(method, "POST") == 0 ||
        strcasecmp(method, "PUT") == 0 || strcasecmp(method, "PATCH") == 0)
        buf_printf(out, "Content-Length: %zu\r\n", body_len);
    buf_puts(out, "\r\n");
    if (body && body_len > 0) buf_push(out, body, body_len);
}

static int http_open_and_send(const char *method, const char *url, const HttpHeader *headers,
                              size_t n_headers, const void *body, size_t body_len,
                              const char *pin_norm, int timeout_ms,
                              volatile sig_atomic_t *cancel, HttpXfer *x) {
    *x = (HttpXfer){ .conn.fd = -1 }; buf_init(&x->rx);
    Buf cur_url, req; buf_init(&cur_url); buf_init(&req); buf_puts(&cur_url, url);
    snprintf(x->method, sizeof(x->method), "%s", method);
    char init_host[256] = ""; uint16_t init_port = 0; bool init_https = false;
    const void *cur_body = body; size_t cur_blen = body_len; bool strip_ct = false; int res = -1;
    uint64_t req_dl = (timeout_ms > 0) ? (now_mono_ms() + (uint64_t)timeout_ms) : 0;

    for (int redir = 0; redir <= NET_HTTP_MAX_REDIRECTS; redir++) {
        ParsedUrl u;
        if (parse_url(cur_url.data, &u) != 0 || (!u.is_https && (pin_norm[0] != '\0' || init_https))) break;
        if (redir == 0) { memcpy(init_host, u.host, sizeof(init_host)); init_port = u.port; init_https = u.is_https; }
        bool diff_origin = (strcasecmp(u.host, init_host) != 0 || u.port != init_port || u.is_https != init_https);
        build_http_request(&u, x->method, headers, n_headers, cur_body, cur_blen, diff_origin, strip_ct, &req);
        int rrc = -1, pooled_tries = 0, fresh_tries = 0;
        for (;;) {
            if (cancel && *cancel) { rrc = -2; break; }
            int rem_to = req_dl ? net_remaining_ms(req_dl, true) : timeout_ms;
            if (req_dl && rem_to <= 0) break;
            int orc = net_conn_open_c(u.host, u.port, u.is_https, pin_norm, rem_to, cancel, &x->conn);
            if (orc != 0) { rrc = (orc == -2) ? -2 : -1; break; }
            bool pooled = x->conn.from_pool;
            uint64_t t0 = now_mono_ms();
            int wrc = net_io_write_all_c(x->conn.fd, x->conn.ssl, req.data, req.len, rem_to, cancel);
            int hrc = -1;
            if (wrc == 0) {
                int hto = req_dl ? net_remaining_ms(req_dl, true) : timeout_ms;
                if (req_dl && hto <= 0) { net_conn_close(&x->conn); break; }
                buf_clear(&x->rx);
                hrc = http_read_headers(&x->conn, &x->rx, hto, cancel, &x->head);
                if (hrc == 0) { if (x->head.conn_close) x->conn.keep_alive = false; rrc = 0; break; }
                if (hrc == -2) { net_conn_close(&x->conn); rrc = -2; break; }
            } else if (wrc == -2) { net_conn_close(&x->conn); rrc = -2; break; }
            bool idemp = !strcasecmp(x->method, "GET") || !strcasecmp(x->method, "HEAD") || !strcasecmp(x->method, "OPTIONS");
            bool fast_empty = (wrc != 0) || (x->rx.len == 0 && (now_mono_ms() - t0) < 5000ULL);
            net_conn_close(&x->conn);
            if (cancel && *cancel) { rrc = -2; break; }
            if (pooled) { if (idemp && fast_empty && ++pooled_tries <= 4) continue; }
            else if (idemp && fast_empty && ++fresh_tries < 2) continue;
            break;
        }
        if (rrc != 0) break;

        int st = x->head.status;
        if ((st == 301 || st == 302 || st == 303 || st == 307 || st == 308) &&
            x->head.location && redir < NET_HTTP_MAX_REDIRECTS) {
            int dto = req_dl ? net_remaining_ms(req_dl, true) : timeout_ms;
            bool can_drain = (!req_dl || dto > 0) && (!x->head.has_content_length || x->head.content_length <= 65536);
            BufSinkCtx drain = { NULL, 65536, 0 };
            int drc = can_drain ? http_read_chunked_or_len(&x->conn, &x->head, x->method, &x->rx, dto, cancel, buf_sink_cb, &drain) : -1;
            if (drc == 0) net_pool_release(&x->conn); else net_conn_close(&x->conn);
            Buf next_url; buf_init(&next_url);
            int urc = resolve_redirect_url(&u, x->head.location, &next_url);
            parsed_head_free(&x->head);
            if (urc != 0) { buf_free(&next_url); break; }
            buf_free(&cur_url); cur_url = next_url;
            if ((st == 301 || st == 302 || st == 303) &&
                (strcasecmp(x->method, "POST") == 0 ||
                 (st == 303 && strcasecmp(x->method, "GET") != 0 && strcasecmp(x->method, "HEAD") != 0))) {
                snprintf(x->method, sizeof(x->method), "GET");
                cur_body = NULL; cur_blen = 0; strip_ct = true;
            }
            continue;
        }
        res = 0; break;
    }
    buf_free(&req); buf_free(&cur_url); return res;
}

/* ---------- Public HTTP APIs ---------- */

void http_response_free(HttpResponse *r) {
    if (!r) return;
    free(r->content_type); free(r->location); free(r->mcp_session_id);
    r->content_type = r->location = r->mcp_session_id = NULL; buf_free(&r->body); r->status = r->retry_after_ms = 0;
}

int http_request(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                 const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms, HttpResponse *out) {
    if (!method || !url || !out) return -1;
    *out = (HttpResponse){0}; buf_init(&out->body);
    char pin_norm[65];
    if (!net_normalize_pin_hex(pin_fp_hex, pin_norm)) return -1;

    int eff_to = (timeout_ms > 0) ? timeout_ms : NET_HTTP_DEFAULT_TO_MS, rc = -1;
    HttpXfer x; bool ok = false;
    if (http_open_and_send(method, url, headers, n_headers, body, body_len, pin_norm, eff_to, NULL, &x) == 0) {
        BufSinkCtx sink = { &out->body, NET_HTTP_MAX_BODY_BYTES, 0 };
        ok = !(x.head.has_content_length && x.head.content_length > NET_HTTP_MAX_BODY_BYTES) &&
             http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, eff_to, NULL, buf_sink_cb, &sink) == 0;
        if (ok) {
            out->status = x.head.status; out->retry_after_ms = x.head.retry_after_ms;
            out->content_type = x.head.content_type; out->location = x.head.location; out->mcp_session_id = x.head.mcp_session_id;
            x.head.content_type = x.head.location = x.head.mcp_session_id = NULL; rc = 0;
        } else { http_response_free(out); buf_init(&out->body); }
    }
    http_xfer_end(&x, ok); return rc;
}

typedef struct { Buf line, event_name, data_buf; size_t rx_off; bool has_data; http_sse_cb cb; void *ctx; } SseParser;

static int sse_dispatch_block(SseParser *p) {
    if (!p->has_data && p->event_name.len == 0) return 0;
    int rc = p->cb(p->event_name.len ? p->event_name.data : "",
                   p->data_buf.len ? p->data_buf.data : "", p->data_buf.len, p->ctx);
    buf_clear(&p->event_name); buf_clear(&p->data_buf); p->has_data = false;
    return (rc > 0) ? 1 : (rc < 0) ? -1 : 0;
}

static int sse_process_line(SseParser *p, const char *line, size_t len) {
    if (len > 0 && line[len - 1] == '\r') len--;
    if (len == 0) return sse_dispatch_block(p);
    if (line[0] == ':') return 0;
    bool is_data = (len >= 5 && strncmp(line, "data:", 5) == 0);
    bool is_ev = !is_data && (len >= 6 && strncmp(line, "event:", 6) == 0);
    if (!is_data && !is_ev) return 0;
    size_t klen = is_data ? 5 : 6, vl = len - klen; const char *val = line + klen;
    if (vl > 0 && val[0] == ' ') { val++; vl--; }
    if (is_ev) { buf_clear(&p->event_name); buf_push(&p->event_name, val, vl); return 0; }
    bool prev = p->has_data;
    if (prev) buf_push_c(&p->data_buf, '\n');
    buf_push(&p->data_buf, val, vl); p->has_data = true;
    return (!prev && vl == 6 && memcmp(val, "[DONE]", 6) == 0) ? sse_dispatch_block(p) : 0;
}

static void sse_compact_rx(SseParser *p) {
    if (p->rx_off >= p->line.len) { buf_clear(&p->line); p->rx_off = 0; }
    else if (p->rx_off >= 4096) { buf_consume(&p->line, p->rx_off); p->rx_off = 0; }
}
static int sse_chunk_cb(const char *data, size_t len, void *ctx) {
    SseParser *p = (SseParser *)ctx; buf_push(&p->line, data, len); size_t start = p->rx_off;
    for (size_t i = start; i < p->line.len; i++) if (p->line.data[i] == '\n') {
        int rc = sse_process_line(p, p->line.data + start, i - start); start = i + 1;
        if (rc != 0) { p->rx_off = start; sse_compact_rx(p); return rc; }
    }
    p->rx_off = start; sse_compact_rx(p); return 0;
}

int http_stream_sse(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                    const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms,
                    volatile sig_atomic_t *cancel, int *out_status, int *out_retry_after_ms,
                    Buf *out_err_body, http_sse_cb cb, void *ctx) {
    if (out_status) *out_status = 0;
    if (out_retry_after_ms) *out_retry_after_ms = 0;
    if (out_err_body) buf_clear(out_err_body);
    char pin_norm[65];
    if (!method || !url || !cb || !net_normalize_pin_hex(pin_fp_hex, pin_norm)) return -1;

    HttpXfer x; int final_rc = -1; bool rel = false;
    if (http_open_and_send(method, url, headers, n_headers, body, body_len, pin_norm, timeout_ms, cancel, &x) == 0) {
        if (out_status) *out_status = x.head.status;
        if (out_retry_after_ms) *out_retry_after_ms = x.head.retry_after_ms;
        if (x.head.status < 200 || x.head.status >= 300) {
            BufSinkCtx esink = { out_err_body, NET_HTTP_MAX_BODY_BYTES, 0 };
            rel = (http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, timeout_ms, cancel, buf_sink_cb, &esink) == 0);
            final_rc = 0;
        } else {
            SseParser parser = { .cb = cb, .ctx = ctx };
            buf_init(&parser.line); buf_init(&parser.event_name); buf_init(&parser.data_buf);
            int src = http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, timeout_ms, cancel, sse_chunk_cb, &parser);
            if (src == 0) {
                int trc = 0;
                if (parser.line.len > parser.rx_off)
                    trc = sse_process_line(&parser, parser.line.data + parser.rx_off, parser.line.len - parser.rx_off);
                if (trc == 0) trc = sse_dispatch_block(&parser);
                rel = (trc == 0); final_rc = (trc < 0) ? -1 : 0;
            } else if (src == 1) final_rc = 0;
            buf_free(&parser.line); buf_free(&parser.event_name); buf_free(&parser.data_buf);
        }
    }
    http_xfer_end(&x, rel); return final_rc;
}

typedef struct { int fd; uint64_t total, max_bytes; } FileSinkCtx;
static int file_sink_cb(const char *data, size_t len, void *ctx) {
    FileSinkCtx *s = (FileSinkCtx *)ctx; if (s->max_bytes && len > s->max_bytes - s->total) return -1;
    if (bs_write_all_fd(s->fd, data, len) != 0) return -1;
    s->total += (uint64_t)len; return 0;
}

int http_download_file(const char *url, const HttpHeader *headers, size_t n_headers,
                       const char *dest_path, int timeout_ms, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!url || !dest_path || !dest_path[0]) return -1;

    const char *slash = strrchr(dest_path, '/');
    char dir[PATH_MAX], tmp_path[PATH_MAX];
    if (slash && slash > dest_path) {
        size_t dlen = (size_t)(slash - dest_path);
        if (dlen >= sizeof(dir)) return -1;
        memcpy(dir, dest_path, dlen); dir[dlen] = '\0';
        if (ensure_dir_p(dir, 0755) != 0) return -1;
    }
    int pn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%llu", dest_path, (int)getpid(), (unsigned long long)now_ms());
    if (pn < 0 || (size_t)pn >= sizeof(tmp_path)) return -1;

    int eff_to = (timeout_ms > 0) ? timeout_ms : NET_HTTP_DEFAULT_TO_MS, final_rc = -1;
    HttpXfer x; bool rel = false;
    if (http_open_and_send("GET", url, headers, n_headers, NULL, 0, "", eff_to, NULL, &x) == 0) {
        int fd = (x.head.status >= 200 && x.head.status < 300) ? open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644) : -1;
        if (fd >= 0) {
            FileSinkCtx fsink = { fd, 0, 128ULL * 1024ULL * 1024ULL };
            int brc = http_read_chunked_or_len(&x.conn, &x.head, x.method, &x.rx, eff_to, NULL, file_sink_cb, &fsink);
            if (close(fd) == 0 && brc == 0 && rename(tmp_path, dest_path) == 0) {
                if (out_bytes) *out_bytes = fsink.total;
                rel = true; final_rc = 0;
            } else unlink(tmp_path);
        }
    }
    http_xfer_end(&x, rel); return final_rc;
}
