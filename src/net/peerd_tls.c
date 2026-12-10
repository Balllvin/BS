#include "peerd_int.h"
#include <arpa/inet.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

int peerd_set_nb_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0), fdfl = fcntl(fd, F_GETFD, 0);
    if (fl < 0 || (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)) return -1;
    if (fdfl >= 0 && !(fdfl & FD_CLOEXEC)) (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    return 0;
}

int peerd_connect_loopback_nb(uint16_t port, int *out_rc) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0 || peerd_set_nb_cloexec(fd) != 0) { if (fd >= 0) close(fd); return -1; }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = { htonl(INADDR_LOOPBACK) } };
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (out_rc) *out_rc = rc;
    return fd;
}

/* ---------- Credentials & Self-Signed EC P-256 Cert ---------- */

static int run_openssl_cert(const char *cert_tmp, const char *key_tmp, const char *san) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        char *argv[] = {
            "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
            "-nodes", "-days", "3650", "-subj", "/CN=bscode-peer",
            "-addext", (char *)san, "-keyout", (char *)key_tmp, "-out", (char *)cert_tmp, NULL
        };
        execvp("openssl", argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int ensure_server_creds(char out_tok[65], char out_fp[65], Buf *cert_pem, Buf *key_pem) {
    bs_ensure_home();
    BsPaths p; bs_paths_get(&p);
    Arena a; arena_init(&a, 4096);
    Json *store = peerd_read_json_obj(&a, p.peer_tokens_file, 1024 * 1024);
    if (!store) store = json_new_obj(&a);
    const char *cur_tok = json_str(store, "serverToken", "");
    bool dirty = strlen(cur_tok) < 32;
    if (dirty) {
        gen_random_hex(32, out_tok);
        json_obj_set(&a, store, "serverToken", json_new_str(&a, out_tok));
    } else snprintf(out_tok, 65, "%s", cur_tok);

    buf_clear(cert_pem); buf_clear(key_pem);
    if (read_file_buf(p.peerd_cert, 256 * 1024, cert_pem) != 0 || !cert_pem->len ||
        read_file_buf(p.peerd_key, 256 * 1024, key_pem) != 0 || !key_pem->len ||
        bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp) != 0) {
        char hn[128] = "bscode-peer";
        if (!gethostname(hn, sizeof(hn) - 1) && hn[0]) {
            hn[sizeof(hn) - 1] = '\0';
            for (char *c = hn; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '.') *c = '-';
        } else snprintf(hn, sizeof(hn), "bscode-peer");
        Buf san, ct, kt; buf_init(&san); buf_init(&ct); buf_init(&kt);
        buf_printf(&san, "subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:%s,DNS:%s.local", hn, hn);
        buf_printf(&ct, "%s.tmp.%d", p.peerd_cert, (int)getpid());
        buf_printf(&kt, "%s.tmp.%d", p.peerd_key, (int)getpid());
        int ok = (!run_openssl_cert(ct.data, kt.data, san.data) &&
                  !read_file_buf(ct.data, 256 * 1024, cert_pem) &&
                  !read_file_buf(kt.data, 256 * 1024, key_pem) &&
                  !bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp) &&
                  !write_atomic(p.peerd_cert, cert_pem->data, cert_pem->len, 0600) &&
                  !write_atomic(p.peerd_key, key_pem->data, key_pem->len, 0600)) ? 0 : -1;
        unlink(ct.data); unlink(kt.data);
        buf_free(&san); buf_free(&ct); buf_free(&kt);
        if (ok != 0) { arena_free(&a); return -1; }
    }
    if (strcmp(json_str(store, "fingerprint", ""), out_fp)) {
        json_obj_set(&a, store, "fingerprint", json_new_str(&a, out_fp));
        dirty = true;
    }
    if (!json_get(store, "peers")) { json_obj_set(&a, store, "peers", json_new_obj(&a)); dirty = true; }
    if (dirty) {
        Buf out; buf_init(&out); json_write(&out, store); buf_push_c(&out, '\n');
        int rc = write_atomic(p.peer_tokens_file, out.data, out.len, 0600);
        buf_free(&out);
        if (rc) { arena_free(&a); return -1; }
    }
    arena_free(&a);
    return 0;
}

int peerd_print_cred(uint16_t port) {
    char tok[65], fp[65]; Buf cert, key; buf_init(&cert); buf_init(&key);
    int rc = ensure_server_creds(tok, fp, &cert, &key);
    buf_free(&cert); buf_free(&key);
    if (rc != 0) { fprintf(stderr, "%s peerd-cred: credential error\n", BS_COMMAND); return 1; }
    printf("{\"token\":\"%s\",\"fingerprint\":\"%s\",\"version\":\"%s\",\"port\":%u}\n",
           tok, fp, BS_VERSION, (unsigned)(port ? port : BS_PEERD_DEFAULT_PORT));
    return 0;
}

/* ---------- HTTP Connection State Machine & Poll Loop ---------- */

void peerd_queue_resp(PeerdConn *c, int code, const char *reason, const char *ctype,
                      const void *body, size_t blen, bool close_c) {
    buf_printf(&c->out_buf, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n",
               code, reason, ctype, blen, close_c ? "close" : "keep-alive");
    if (blen > 0) buf_push(&c->out_buf, body, blen);
    c->st = ST_WRITE_RESP;
    c->close_after_write = close_c;
}

static void conn_close_slot(PeerdConn *c) {
    if (c->up_fd >= 0) { close(c->up_fd); c->up_fd = -1; }
    if (c->tls) { bs_tls_free(c->tls); c->tls = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
    buf_free(&c->in_buf); buf_free(&c->out_buf); buf_free(&c->up_out);
    c->st = ST_FREE;
}

static void consume_buf(Buf *b, size_t n) {
    if (n >= b->len) {
        b->len = 0; if (b->data) b->data[0] = '\0';
        if (b->cap > 65536) { buf_free(b); buf_init(b); }
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n; b->data[b->len] = '\0';
}

static void start_proxy(PeerdConn *c, const char *method, const char *target,
                        const char *hdrs, size_t hlen, size_t boff, uint64_t cl) {
    const char *rest = target + 10, *q = strchr(rest, '?'), *sl = strchr(rest, '/');
    size_t plen = sl && (!q || sl < q) ? (size_t)(sl - rest) : q ? (size_t)(q - rest) : strlen(rest);
    char pb[8] = {0}, *pe = NULL;
    if (!plen || plen > 5) { peerd_queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    memcpy(pb, rest, plen);
    long pv = strtol(pb, &pe, 10);
    if (!pe || *pe || pv <= 0 || pv > 65535) { peerd_queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    uint16_t port = (uint16_t)pv;
    peerd_refresh_live_servers(false);
    if (!peerd_is_port_allowed(port)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "port %u is not an allowlisted local model server", (unsigned)port);
        peerd_queue_err(c, 403, "Forbidden", msg, true);
        return;
    }
    int rc = 0, ufd = peerd_connect_loopback_nb(port, &rc);
    if (ufd < 0) { peerd_queue_err(c, 502, "Bad Gateway", "upstream connect failed", true); return; }

    const char *up_path = (sl && (!q || sl < q)) ? sl : "/";
    buf_clear(&c->up_out);
    buf_printf(&c->up_out, "%s %s%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n",
               method, up_path, (!(sl && (!q || sl < q)) && q) ? q : "", (unsigned)port);
    const char *p = hdrs, *end = hdrs + hlen, *eol = memchr(p, '\n', (size_t)(end - p));
    for (p = eol ? eol + 1 : end; p < end; p = eol ? eol + 1 : end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        size_t ll = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (!ll || !strncasecmp(p, "authorization:", 14) ||
            !strncasecmp(p, "host:", 5) || !strncasecmp(p, "connection:", 11)) continue;
        buf_push(&c->up_out, p, ll); buf_puts(&c->up_out, "\r\n");
    }
    buf_puts(&c->up_out, "\r\n");
    size_t avail = c->in_buf.len - boff, take = (avail > cl) ? (size_t)cl : avail;
    if (take > 0) buf_push(&c->up_out, c->in_buf.data + boff, take);
    consume_buf(&c->in_buf, boff + take);
    c->req_body_rem = cl - take; c->up_fd = ufd; c->up_eof = false;
    c->st = (rc == 0) ? ST_PROXY_STREAM : ST_PROXY_CONN;
}

static void try_dispatch(PeerdConn *c, const char *token, const char *fp, uint64_t start_ms) {
    if (c->st != ST_READ_REQ || !c->in_buf.len) return;
    size_t hend = SIZE_MAX, sep = 0;
    for (size_t i = 0; i + 1 < c->in_buf.len; i++) {
        if (i + 3 < c->in_buf.len && !memcmp(c->in_buf.data + i, "\r\n\r\n", 4)) { hend = i; sep = 4; break; }
        if (!memcmp(c->in_buf.data + i, "\n\n", 2)) { hend = i; sep = 2; break; }
    }
    if (hend == SIZE_MAX) {
        if (c->in_buf.len > 65536) peerd_queue_err(c, 431, "Request Header Fields Too Large", "headers too large", true);
        return;
    }
    const char *blk = c->in_buf.data, *eol = memchr(blk, '\n', hend);
    size_t rll = eol ? (size_t)(eol - blk) : hend;
    if (rll > 0 && blk[rll - 1] == '\r') rll--;
    const char *sp1 = memchr(blk, ' ', rll);
    const char *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(blk + rll - (sp1 + 1))) : NULL;
    if (!sp1 || !sp2) { peerd_queue_err(c, 400, "Bad Request", "bad request line", true); return; }
    char method[16] = {0}, target[4096] = {0};
    size_t ml = (size_t)(sp1 - blk), tl = (size_t)(sp2 - (sp1 + 1));
    if (ml >= sizeof(method) || tl >= sizeof(target)) { peerd_queue_err(c, 400, "Bad Request", "line too long", true); return; }
    memcpy(method, blk, ml); memcpy(target, sp1 + 1, tl);

    bool authed = false, want_close = (rll >= 8 && !strncmp(sp2 + 1, "HTTP/1.0", 8));
    uint64_t cl = 0;
    for (const char *p = eol ? eol + 1 : blk + hend; p < blk + hend; p = eol ? eol + 1 : blk + hend) {
        eol = memchr(p, '\n', (size_t)(blk + hend - p));
        size_t ll = eol ? (size_t)(eol - p) : (size_t)(blk + hend - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll > 14 && !strncasecmp(p, "authorization:", 14)) {
            const char *v = p + 14; size_t vl = ll - 14;
            while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
            if (vl > 7 && !strncmp(v, "Bearer ", 7)) {
                char tok[128] = {0}; size_t kl = vl - 7;
                while (kl > 0 && (v[7 + kl - 1] == ' ' || v[7 + kl - 1] == '\t')) kl--;
                if (kl < sizeof(tok)) { memcpy(tok, v + 7, kl); authed = ct_eq(tok, token); }
            }
        } else if (ll > 15 && !strncasecmp(p, "content-length:", 15)) {
            cl = (uint64_t)strtoull(p + 15, NULL, 10);
        } else if (ll > 11 && !strncasecmp(p, "connection:", 11)) {
            char cb[64] = {0}; size_t cn = (ll - 11 < 63) ? (ll - 11) : 63;
            memcpy(cb, p + 11, cn);
            if (strcasestr(cb, "close")) want_close = true;
            else if (strcasestr(cb, "keep-alive")) want_close = false;
        }
    }
    if (!authed) { peerd_queue_err(c, 401, "Unauthorized", "unauthorized", true); return; }
    bool is_proxy = !strncmp(target, "/v1/proxy/", 10);
    if (cl > (is_proxy ? PEERD_MAX_PROXY_BODY : PEERD_MAX_BODY)) {
        peerd_queue_err(c, 413, "Payload Too Large", "body too large", true); return;
    }
    if (is_proxy) { start_proxy(c, method, target, blk, hend, hend + sep, cl); return; }
    if (c->in_buf.len < hend + sep + cl) return;

    peerd_dispatch_route(c, method, target, c->in_buf.data + hend + sep, cl, want_close, fp, start_ms);
    consume_buf(&c->in_buf, hend + sep + (size_t)cl);
}

static int bind_listen_addr(const char *bind_addr, Buf *out_disp) {
    const char *spec = (bind_addr && *bind_addr) ? bind_addr : "0.0.0.0:7473", *col = strrchr(spec, ':');
    char host[128] = "0.0.0.0", port_s[16] = "7473", abuf[64] = "0.0.0.0", pbuf[16] = "7473";
    if (spec[0] == '[') {
        const char *rb = strchr(spec, ']');
        if (!rb || rb[1] != ':' || (size_t)(rb - spec - 1) >= sizeof(host)) return -1;
        memcpy(host, spec + 1, (size_t)(rb - spec - 1));
        host[rb - spec - 1] = '\0'; snprintf(port_s, sizeof(port_s), "%s", rb + 2);
    } else if (col) {
        size_t hl = (size_t)(col - spec); if (hl >= sizeof(host)) return -1;
        if (hl > 0) { memcpy(host, spec, hl); host[hl] = '\0'; }
        snprintf(port_s, sizeof(port_s), "%s", col + 1);
    } else snprintf(port_s, sizeof(port_s), "%s", spec);

    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE }, *res = NULL;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return -1;
    int lfd = -1, one = 1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) &&
            !bind(fd, rp->ai_addr, rp->ai_addrlen) && !listen(fd, 64) && !peerd_set_nb_cloexec(fd)) {
            lfd = fd; break;
        }
        if (fd >= 0) close(fd);
    }
    freeaddrinfo(res);
    if (lfd < 0) return -1;
    struct sockaddr_storage ss; socklen_t sl = sizeof(ss);
    if (!getsockname(lfd, (struct sockaddr *)&ss, &sl) &&
        !getnameinfo((struct sockaddr *)&ss, sl, abuf, sizeof(abuf), pbuf, sizeof(pbuf), NI_NUMERICHOST | NI_NUMERICSERV))
        buf_printf(out_disp, "%s:%s", abuf, pbuf);
    else buf_printf(out_disp, "%s:%s", host, port_s);
    return lfd;
}

static void step_conn_io(PeerdConn *c, bool is_up, short rev, const char *tok,
                         const char *fp, uint64_t start_ms, char *scratch) {
    if (!is_up) {
        if (rev & (POLLERR | POLLNVAL)) { conn_close_slot(c); return; }
        bool just_accepted = false;
        if (c->st == ST_TLS_ACCEPT) {
            if (rev & POLLHUP) { conn_close_slot(c); return; }
            int step = bs_tls_accept_step(c->tls);
            if (step < 0) { conn_close_slot(c); return; }
            if (step == 0) { if (now_ms() >= c->tls_dl) conn_close_slot(c); return; }
            c->st = ST_READ_REQ; just_accepted = true;
        }
        bool want_read = (c->st == ST_READ_REQ) || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536);
        if ((rev & POLLIN) || just_accepted || (want_read && bs_tls_pending(c->tls) > 0)) {
            ssize_t n = bs_tls_read(c->tls, scratch, PEERD_IO_BUF, 0);
            if (n > 0) {
                if (c->st == ST_READ_REQ) { buf_push(&c->in_buf, scratch, (size_t)n); try_dispatch(c, tok, fp, start_ms); }
                else if (c->st == ST_PROXY_STREAM) {
                    size_t tk = ((uint64_t)n > c->req_body_rem) ? (size_t)c->req_body_rem : (size_t)n;
                    buf_push(&c->up_out, scratch, tk); c->req_body_rem -= tk;
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                conn_close_slot(c); return;
            }
        } else if (rev & POLLHUP) { conn_close_slot(c); return; }

        if (c->st != ST_FREE && (rev & POLLOUT) && c->out_buf.len > 0) {
            size_t ch = (c->out_buf.len > PEERD_IO_BUF) ? PEERD_IO_BUF : c->out_buf.len;
            if (bs_tls_write(c->tls, c->out_buf.data, ch, 2000) < 0) { conn_close_slot(c); return; }
            consume_buf(&c->out_buf, ch);
            if (!c->out_buf.len) {
                if (c->st == ST_WRITE_RESP) {
                    if (c->close_after_write) conn_close_slot(c);
                    else { c->st = ST_READ_REQ; try_dispatch(c, tok, fp, start_ms); }
                } else if (c->st == ST_PROXY_STREAM && c->up_eof) conn_close_slot(c);
            }
        }
        return;
    }
    if (rev & POLLOUT) {
        if (c->st == ST_PROXY_CONN) {
            int err = 0; socklen_t el = sizeof(err);
            if (getsockopt(c->up_fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) {
                close(c->up_fd); c->up_fd = -1;
                peerd_queue_err(c, 502, "Bad Gateway", "upstream unreachable", true); return;
            }
            c->st = ST_PROXY_STREAM;
        }
        if (c->st == ST_PROXY_STREAM && c->up_out.len > 0) {
            size_t ch = (c->up_out.len > PEERD_IO_BUF) ? PEERD_IO_BUF : c->up_out.len;
            ssize_t wn = send(c->up_fd, c->up_out.data, ch, 0);
            if (wn > 0) consume_buf(&c->up_out, (size_t)wn);
            else if (wn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { close(c->up_fd); c->up_fd = -1; c->up_eof = true; }
        }
    }
    if (c->up_fd >= 0 && (rev & (POLLIN | POLLHUP | POLLERR))) {
        ssize_t rn = recv(c->up_fd, scratch, PEERD_IO_BUF, 0);
        if (rn > 0) buf_push(&c->out_buf, scratch, (size_t)rn);
        else if (!rn || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            close(c->up_fd); c->up_fd = -1; c->up_eof = true;
            if (!c->out_buf.len) conn_close_slot(c);
        }
    }
}

int peerd_run(const char *bind_addr) {
    signal(SIGPIPE, SIG_IGN); signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    char tok[65], fp[65]; Buf cert, key, disp; buf_init(&cert); buf_init(&key); buf_init(&disp);
    if (ensure_server_creds(tok, fp, &cert, &key)) {
        buf_free(&cert); buf_free(&key); buf_free(&disp);
        fprintf(stderr, "%s peerd: credential setup failed\n", BS_COMMAND); return 1;
    }
    BsTlsCtx *tls_ctx = bs_tls_server_ctx_new(cert.data, key.data);
    buf_free(&cert); buf_free(&key);
    int lfd = tls_ctx ? bind_listen_addr(bind_addr, &disp) : -1;
    if (!tls_ctx || lfd < 0) {
        if (tls_ctx) bs_tls_server_ctx_free(tls_ctx);
        buf_free(&disp); fprintf(stderr, "%s peerd: startup failed\n", BS_COMMAND); return 1;
    }
    uint64_t start_ms = now_ms(); peerd_refresh_live_servers(true);
    fprintf(stderr, "%s peerd v%s listening on https://%s · fingerprint %s\n",
            BS_COMMAND, BS_VERSION, disp.data, fp);
    buf_free(&disp);
    PeerdConn conns[PEERD_MAX_CONNS] = {0};
    for (int i = 0; i < PEERD_MAX_CONNS; i++) { conns[i].fd = -1; conns[i].up_fd = -1; }
    char scratch[PEERD_IO_BUF];

    while (!g_stop) {
        struct pollfd pfds[1 + PEERD_MAX_CONNS * 2];
        int midx[1 + PEERD_MAX_CONNS * 2], is_up[1 + PEERD_MAX_CONNS * 2], poll_to = 500;
        nfds_t nf = 0;
        pfds[nf] = (struct pollfd){ lfd, POLLIN, 0 }; midx[nf] = -1; is_up[nf++] = 0;
        for (int i = 0; i < PEERD_MAX_CONNS; i++) {
            PeerdConn *c = &conns[i]; if (c->st == ST_FREE) continue;
            short ev = 0;
            if (c->st == ST_TLS_ACCEPT) ev = POLLIN;
            else {
                if (c->out_buf.len) ev |= POLLOUT;
                if ((c->st == ST_READ_REQ) || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536)) {
                    ev |= POLLIN; if (bs_tls_pending(c->tls) > 0) poll_to = 0;
                }
            }
            pfds[nf] = (struct pollfd){ c->fd, ev, 0 }; midx[nf] = i; is_up[nf++] = 0;
            if (c->up_fd >= 0) {
                short uev = (c->st == ST_PROXY_CONN || c->up_out.len > 0) ? POLLOUT : 0;
                if (c->st == ST_PROXY_STREAM && !c->up_eof && c->out_buf.len < 65536) uev |= POLLIN;
                pfds[nf] = (struct pollfd){ c->up_fd, uev, 0 }; midx[nf] = i; is_up[nf++] = 1;
            }
        }
        if (poll(pfds, nf, poll_to) < 0) { if (errno == EINTR) continue; break; }
        if (pfds[0].revents & POLLIN) {
            for (int cfd; (cfd = accept(lfd, NULL, NULL)) >= 0;) {
                int slot = -1, one = 1;
                for (int i = 0; i < PEERD_MAX_CONNS; i++) if (conns[i].st == ST_FREE) { slot = i; break; }
                if (slot < 0) { close(cfd); continue; }
                (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                BsTlsConn *tls = bs_tls_server_conn_new(tls_ctx, cfd);
                if (!tls) { close(cfd); continue; }
                conns[slot] = (PeerdConn){ cfd, -1, tls, ST_TLS_ACCEPT, {0}, {0}, {0}, 0, false, false, now_ms() + 5000 };
                buf_init(&conns[slot].in_buf); buf_init(&conns[slot].out_buf); buf_init(&conns[slot].up_out);
            }
        }
        for (nfds_t j = 1; j < nf; j++)
            if (conns[midx[j]].st != ST_FREE)
                step_conn_io(&conns[midx[j]], is_up[j] != 0, pfds[j].revents, tok, fp, start_ms, scratch);
    }
    for (int i = 0; i < PEERD_MAX_CONNS; i++) conn_close_slot(&conns[i]);
    close(lfd); bs_tls_server_ctx_free(tls_ctx); peerd_free_live_servers(); peerd_free_hcache();
    return 0;
}
