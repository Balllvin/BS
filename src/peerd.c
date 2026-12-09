#include "bs.h"
#include <arpa/inet.h>
#include <sys/utsname.h>

#define PEERD_MAX_CONNS  32
#define PEERD_IO_BUF     16384
#define PEERD_MAX_BODY   (16U * 1024U * 1024U)
#define PEERD_CACHE_CAP  256

static const uint16_t k_scan_ports[] = {8080, 11434, 1234, 8000};

typedef struct { uint16_t port; char **models; size_t n_models; } LiveSrv;
typedef struct { char *path, *cwd; uint64_t mtime_ms, size, tick; char id[80]; bool is_sub; } HdrCacheEnt;
typedef struct { uint64_t mtime_ms, size; char *proj, *sid, *fname, *full; } InvCand;
typedef enum { ST_FREE = 0, ST_TLS_ACCEPT, ST_READ_REQ, ST_WRITE_RESP, ST_PROXY_CONN, ST_PROXY_STREAM } ConnState;
typedef struct { int fd, up_fd; BsTlsConn *tls; ConnState st; Buf in_buf, out_buf, up_out; uint64_t req_body_rem; bool close_after_write, up_eof; uint64_t tls_dl; } Conn;

static volatile sig_atomic_t g_stop = 0;
static LiveSrv g_live[32];
static size_t g_n_live = 0, g_n_allowed = 0;
static uint16_t g_allowed[64];
static uint64_t g_last_probe_ms = 0, g_htick = 1;
static HdrCacheEnt g_hcache[PEERD_CACHE_CAP];

static void on_sig(int sig) { (void)sig; g_stop = 1; }
static int set_nb_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0), fdfl = fcntl(fd, F_GETFD, 0);
    if (fl < 0 || (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)) return -1;
    if (fdfl >= 0 && !(fdfl & FD_CLOEXEC)) (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    return 0;
}
static uint64_t stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000ULL + (uint64_t)(st->st_mtimespec.tv_nsec / 1000000ULL);
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000ULL + (uint64_t)(st->st_mtim.tv_nsec / 1000000ULL);
#endif
}
static void buf_jstr(Buf *b, const char *s) { buf_push_c(b, '"'); json_escape_append(b, s ? s : "", s ? strlen(s) : 0); buf_push_c(b, '"'); }
static void buf_jkv(Buf *b, bool *c, const char *k, const char *v) { if (*c) buf_push_c(b, ','); *c = true; buf_jstr(b, k); buf_push_c(b, ':'); buf_jstr(b, v); }
static Json *read_json_obj(Arena *a, const char *path, size_t max_b) {
    Buf raw; buf_init(&raw); Json *res = NULL;
    if (!read_file_buf(path, max_b, &raw) && raw.len) { char err[64]; Json *j = json_parse(a, raw.data, raw.len, err, sizeof(err)); if (j && j->kind == J_OBJ) res = j; }
    buf_free(&raw); return res;
}
static int connect_loopback_nb(uint16_t port, int *out_rc) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0 || set_nb_cloexec(fd) != 0) { if (fd >= 0) close(fd); return -1; }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr = {htonl(INADDR_LOOPBACK)}};
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (out_rc) *out_rc = rc;
    return fd;
}

/* ---------- Credentials & Self-Signed EC P-256 Cert ---------- */

static int run_openssl_cert(const char *cert_tmp, const char *key_tmp, const char *san) {
    pid_t pid = fork(); if (pid < 0) return -1;
    if (!pid) {
        int dn = open("/dev/null", O_RDWR); if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        char *argv[] = {"openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-days", "3650", "-subj", "/CN=bscode-peer", "-addext", (char *)san, "-keyout", (char *)key_tmp, "-out", (char *)cert_tmp, NULL};
        execvp("openssl", argv); _exit(127);
    }
    int st = 0; while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int ensure_server_creds(char out_tok[65], char out_fp[65], Buf *cert_pem, Buf *key_pem) {
    bs_ensure_home(); BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 4096);
    Json *store = read_json_obj(&a, p.peer_tokens_file, 1024 * 1024); if (!store) store = json_new_obj(&a);
    const char *cur_tok = json_str(store, "serverToken", ""); bool dirty = strlen(cur_tok) < 32;
    if (dirty) { gen_random_hex(32, out_tok); json_obj_set(&a, store, "serverToken", json_new_str(&a, out_tok)); } else snprintf(out_tok, 65, "%s", cur_tok);
    buf_clear(cert_pem); buf_clear(key_pem);
    if (read_file_buf(p.peerd_cert, 256 * 1024, cert_pem) != 0 || !cert_pem->len || read_file_buf(p.peerd_key, 256 * 1024, key_pem) != 0 || !key_pem->len || bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp) != 0) {
        char hn[128] = "bscode-peer";
        if (!gethostname(hn, sizeof(hn) - 1) && hn[0]) { hn[sizeof(hn) - 1] = '\0'; for (char *c = hn; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '.') *c = '-'; }
        else snprintf(hn, sizeof(hn), "bscode-peer");
        Buf san, ct, kt; buf_init(&san); buf_init(&ct); buf_init(&kt);
        buf_printf(&san, "subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:%s,DNS:%s.local", hn, hn);
        buf_printf(&ct, "%s.tmp.%d", p.peerd_cert, (int)getpid()); buf_printf(&kt, "%s.tmp.%d", p.peerd_key, (int)getpid());
        int ok = (!run_openssl_cert(ct.data, kt.data, san.data) && !read_file_buf(ct.data, 256 * 1024, cert_pem) && !read_file_buf(kt.data, 256 * 1024, key_pem) &&
                  !bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp) && !write_atomic(p.peerd_cert, cert_pem->data, cert_pem->len, 0600) && !write_atomic(p.peerd_key, key_pem->data, key_pem->len, 0600)) ? 0 : -1;
        unlink(ct.data); unlink(kt.data); buf_free(&san); buf_free(&ct); buf_free(&kt);
        if (ok != 0) { arena_free(&a); return -1; }
    }
    if (strcmp(json_str(store, "fingerprint", ""), out_fp)) { json_obj_set(&a, store, "fingerprint", json_new_str(&a, out_fp)); dirty = true; }
    if (!json_get(store, "peers")) { json_obj_set(&a, store, "peers", json_new_obj(&a)); dirty = true; }
    if (dirty) { Buf out; buf_init(&out); json_write(&out, store); buf_push_c(&out, '\n'); int rc = write_atomic(p.peer_tokens_file, out.data, out.len, 0600); buf_free(&out); if (rc) { arena_free(&a); return -1; } }
    arena_free(&a); return 0;
}

int peerd_print_cred(uint16_t port) {
    char tok[65], fp[65]; Buf cert, key; buf_init(&cert); buf_init(&key);
    int rc = ensure_server_creds(tok, fp, &cert, &key); buf_free(&cert); buf_free(&key);
    if (rc != 0) { fprintf(stderr, "%s peerd-cred: credential error\n", BS_COMMAND); return 1; }
    printf("{\"token\":\"%s\",\"fingerprint\":\"%s\",\"version\":\"%s\",\"port\":%u}\n", tok, fp, BS_VERSION, (unsigned)(port ? port : BS_PEERD_DEFAULT_PORT)); return 0;
}

/* ---------- 5s-Cached Non-Blocking Local Port Probe ---------- */

static void free_live_servers(void) { for (size_t i = 0; i < g_n_live; i++) { str_list_free(g_live[i].models, g_live[i].n_models); g_live[i].models = NULL; } g_n_live = 0; }
static void add_u16_uniq(uint16_t *arr, size_t *n, uint16_t v) { for (size_t i = 0; i < *n; i++) if (arr[i] == v) return; if (*n < 64) arr[(*n)++] = v; }
static bool parse_loopback_port(const char *url, uint16_t *out_port) {
    if (!url || !is_loopback_url(url)) return false;
    const char *p = strstr(url, "://"); p = p ? p + 3 : url; const char *col = strchr(p, ':'), *sl = strchr(p, '/');
    if (col && (!sl || col < sl)) { long v = strtol(col + 1, NULL, 10); if (v > 0 && v <= 65535) { *out_port = (uint16_t)v; return true; } }
    *out_port = !strncmp(url, "https://", 8) ? 443 : 80; return true;
}

static void refresh_live_servers(bool force) {
    if (!force && g_last_probe_ms > 0 && now_ms() - g_last_probe_ms < 5000) return;
    uint16_t cands[64]; size_t nc = 0; g_n_allowed = 0;
    for (size_t i = 0; i < sizeof(k_scan_ports) / sizeof(k_scan_ports[0]); i++) add_u16_uniq(cands, &nc, k_scan_ports[i]);
    BsConfig cfg; config_init_defaults(&cfg);
    if (!config_load(&cfg, NULL, false)) for (size_t i = 0; i < cfg.n_providers; i++) {
        uint16_t pp = 0;
        if (!cfg.providers[i].has_tunnel && parse_loopback_port(cfg.providers[i].base_url, &pp)) { add_u16_uniq(cands, &nc, pp); add_u16_uniq(g_allowed, &g_n_allowed, pp); }
    }
    config_free(&cfg);
    int fds[64]; Buf bufs[64]; bool sent[64]; struct pollfd pfds[64];
    for (size_t i = 0; i < nc; i++) { sent[i] = false; buf_init(&bufs[i]); fds[i] = connect_loopback_nb(cands[i], NULL); }
    for (uint64_t dl = now_ms() + 350;;) {
        nfds_t nf = 0; size_t map[64];
        for (size_t i = 0; i < nc; i++) if (fds[i] >= 0) { pfds[nf] = (struct pollfd){fds[i], sent[i] ? POLLIN : POLLOUT, 0}; map[nf++] = i; }
        uint64_t t = now_ms(); if (!nf || t >= dl) break;
        int prc = poll(pfds, nf, (int)(dl - t)); if (prc <= 0) { if (prc < 0 && errno == EINTR) continue; break; }
        for (nfds_t j = 0; j < nf; j++) {
            size_t ix = map[j]; int err = 0; socklen_t el = sizeof(err);
            if (!sent[ix] && (pfds[j].revents & (POLLERR | POLLHUP | POLLNVAL))) { close(fds[ix]); fds[ix] = -1; continue; }
            if (!sent[ix] && (pfds[j].revents & POLLOUT)) {
                if (getsockopt(fds[ix], SOL_SOCKET, SO_ERROR, &err, &el) || err) { close(fds[ix]); fds[ix] = -1; continue; }
                char req[128]; int rn = snprintf(req, sizeof(req), "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", (unsigned)cands[ix]);
                (void)send(fds[ix], req, (size_t)rn, 0); sent[ix] = true;
            }
            if (sent[ix] && (pfds[j].revents & (POLLIN | POLLHUP))) {
                char tmp[4096]; ssize_t n = recv(fds[ix], tmp, sizeof(tmp), 0);
                if (n > 0 && bufs[ix].len < 256 * 1024) buf_push(&bufs[ix], tmp, (size_t)n);
                else if (!n || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { close(fds[ix]); fds[ix] = -1; }
            }
        }
    }
    free_live_servers();
    for (size_t i = 0; i < nc; i++) {
        if (fds[i] >= 0) close(fds[i]);
        const char *b = bufs[i].len ? strstr(bufs[i].data, "\r\n\r\n") : NULL; size_t sep = 4;
        if (!b && bufs[i].len) { b = strstr(bufs[i].data, "\n\n"); sep = 2; }
        if (b && g_n_live < 32) {
            b += sep; Arena a; arena_init(&a, 4096); char err[64];
            Json *v = json_parse(&a, b, bufs[i].len - (size_t)(b - bufs[i].data), err, sizeof(err)), *arr = v ? json_get(v, "data") : NULL;
            if (arr && arr->kind == J_ARR && arr->u.arr.len > 0) {
                char **mids = calloc(arr->u.arr.len, sizeof(char *)); size_t nm = 0;
                for (size_t k = 0; k < arr->u.arr.len && mids; k++) { const char *id = json_str(arr->u.arr.items[k], "id", ""); if (*id) mids[nm++] = bs_strdup(id); }
                if (nm > 0) { g_live[g_n_live++] = (LiveSrv){cands[i], mids, nm}; add_u16_uniq(g_allowed, &g_n_allowed, cands[i]); } else free(mids);
            }
            arena_free(&a);
        }
        buf_free(&bufs[i]);
    }
    g_last_probe_ms = now_ms();
}

static void append_servers_json(Buf *out) {
    buf_push_c(out, '[');
    for (size_t i = 0; i < g_n_live; i++) {
        if (i > 0) buf_push_c(out, ',');
        buf_printf(out, "{\"port\":%u,\"models\":[", (unsigned)g_live[i].port);
        for (size_t m = 0; m < g_live[i].n_models; m++) { if (m > 0) buf_push_c(out, ','); buf_jstr(out, g_live[i].models[m]); }
        buf_puts(out, "]}");
    }
    buf_push_c(out, ']');
}

/* ---------- 256-Entry LRU Header Cache & Session Endpoints ---------- */

static bool cached_hdr(const char *path, uint64_t ms, uint64_t sz, char id_o[80], char *cwd_o, size_t ccap, bool *sub_o) {
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) {
        if (g_hcache[i].path && !strcmp(g_hcache[i].path, path) && g_hcache[i].mtime_ms == ms && g_hcache[i].size == sz) {
            g_hcache[i].tick = ++g_htick;
            snprintf(id_o, 80, "%s", g_hcache[i].id); snprintf(cwd_o, ccap, "%s", g_hcache[i].cwd ? g_hcache[i].cwd : "");
            *sub_o = g_hcache[i].is_sub; return true;
        }
    }
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    if (session_read_header(path, &a, &hdr) != 0 || !hdr) { arena_free(&a); return false; }
    const char *id = json_str(hdr, "id", ""), *cwd = json_str(hdr, "cwd", "");
    if (!*id) { arena_free(&a); return false; }
    const Json *ps = json_get(hdr, "parentSession");
    bool is_sub = (!strcmp(json_str(hdr, "origin", ""), "subagent")) || (ps && ps->kind != J_NULL);
    size_t slot = 0; uint64_t mt = UINT64_MAX;
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) { if (!g_hcache[i].path) { slot = i; break; } if (g_hcache[i].tick < mt) { mt = g_hcache[i].tick; slot = i; } }
    free(g_hcache[slot].path); free(g_hcache[slot].cwd);
    g_hcache[slot] = (HdrCacheEnt){bs_strdup(path), bs_strdup(cwd), ms, sz, ++g_htick, {0}, is_sub};
    snprintf(g_hcache[slot].id, sizeof(g_hcache[slot].id), "%s", id);
    snprintf(id_o, 80, "%s", id); snprintf(cwd_o, ccap, "%s", cwd); *sub_o = is_sub;
    arena_free(&a); return true;
}

static bool safe_rel_parts(const char *rel, char proj[260], char sid[80], char fname[64]) {
    const char *s1 = rel ? strchr(rel, '/') : NULL, *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
    if (!s1 || !s2 || strchr(s2 + 1, '/')) return false;
    size_t pl = (size_t)(s1 - rel), sl = (size_t)(s2 - (s1 + 1)), fl = strlen(s2 + 1);
    if (!pl || pl >= 260 || !sl || sl >= 80 || !fl || fl >= 64) return false;
    memcpy(proj, rel, pl); proj[pl] = '\0'; memcpy(sid, s1 + 1, sl); sid[sl] = '\0'; memcpy(fname, s2 + 1, fl); fname[fl] = '\0';
    if (proj[0] == '.' || strchr(proj, '\\')) return false;
    for (size_t i = 0; i < sl; i++) if (!isalnum((unsigned char)sid[i]) && sid[i] != '_' && sid[i] != '-') return false;
    if (!strcmp(fname, "session.jsonl") || !strcmp(fname, "session.jsonl.zstd")) return true;
    return !strncmp(fname, "session.v", 9) && ((fl > 15 && !strcmp(fname + fl - 11, ".jsonl.zstd")) || (fl > 10 && !strcmp(fname + fl - 6, ".jsonl")));
}
static int parse_sess_ver(const char *fn) {
    if (!strcmp(fn, "session.jsonl") || !strcmp(fn, "session.jsonl.zstd")) return 0;
    if (!strncmp(fn, "session.v", 9)) { char *e = NULL; long v = strtol(fn + 9, &e, 10); if (e != fn + 9 && (!strcmp(e, ".jsonl") || !strcmp(e, ".jsonl.zstd"))) return (int)v; }
    return -1;
}
static int cmp_cand_desc(const void *a, const void *b) {
    const InvCand *x = a, *y = b; return (y->mtime_ms > x->mtime_ms) ? 1 : (y->mtime_ms < x->mtime_ms) ? -1 : 0;
}

static void handle_inventory(const char *body, size_t blen, Buf *out) {
    Arena a; arena_init(&a, 8192); char err[64], root[PATH_MAX];
    Json *req = blen ? json_parse(&a, body, blen, err, sizeof(err)) : NULL;
    uint64_t since_ms = req ? (uint64_t)json_i64(req, "sinceMs", 0) : 0;
    size_t limit = req ? (size_t)json_i64(req, "limit", 0) : 0; if (!limit) limit = 250;
    bool inc_tmp = req ? json_bool(req, "includeTmp", false) : false;
    const char *f_sid = req ? json_str(req, "sessionId", "") : "", *f_cwd = req ? json_str(req, "remoteCwd", "") : "", *f_proj = req ? json_str(req, "remoteProj", "") : "";
    sessions_root(root, sizeof(root)); InvCand *cands = NULL; size_t nc = 0, cap = 0; Buf pb; buf_init(&pb);
    DIR *rp = opendir(root), *sp, *fp; struct dirent *pe, *se, *fe;
    while (rp && (pe = readdir(rp))) {
        const char *proj = pe->d_name;
        if (proj[0] == '.' || (*f_proj && strcmp(proj, f_proj)) || (!inc_tmp && is_temp_project_key(proj))) continue;
        buf_clear(&pb); buf_printf(&pb, "%s/%s", root, proj); if (!(sp = opendir(pb.data))) continue;
        while ((se = readdir(sp))) {
            const char *sid = se->d_name; if (sid[0] == '.' || (*f_sid && strcmp(sid, f_sid) && strncmp(sid, f_sid, strlen(f_sid)))) continue;
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", root, proj, sid); if (!(fp = opendir(pb.data))) continue;
            int bv = -1; char *bfn = NULL;
            while ((fe = readdir(fp))) { int v = parse_sess_ver(fe->d_name); if (v > bv && strlen(fe->d_name) < 64) { bv = v; free(bfn); bfn = bs_strdup(fe->d_name); } }
            closedir(fp);
            if (bv >= 0 && bfn) {
                buf_clear(&pb); buf_printf(&pb, "%s/%s/%s/%s", root, proj, sid, bfn); struct stat st;
                if (!stat(pb.data, &st) && (!since_ms || stat_mtime_ms(&st) >= since_ms)) {
                    if (nc == cap) { cap = cap ? cap * 2 : 64; cands = realloc(cands, cap * sizeof(*cands)); }
                    cands[nc++] = (InvCand){stat_mtime_ms(&st), (uint64_t)st.st_size, bs_strdup(proj), bs_strdup(sid), bfn, bs_strdup(pb.data)}; bfn = NULL;
                }
            }
            free(bfn);
        }
        closedir(sp);
    }
    if (rp) closedir(rp);
    if (nc > 1) qsort(cands, nc, sizeof(*cands), cmp_cand_desc);
    BsPaths bp; bs_paths_get(&bp); buf_puts(out, "{\"home\":"); buf_jstr(out, bp.home); buf_puts(out, ",\"items\":[");
    for (size_t i = 0, kept = 0; i < nc; i++) {
        char id[80], cwd[PATH_MAX]; bool is_sub = false;
        if (kept < limit && cached_hdr(cands[i].full, cands[i].mtime_ms, cands[i].size, id, cwd, sizeof(cwd), &is_sub) && !is_sub && (!*f_cwd || !strcmp(cwd, f_cwd))) {
            if (kept++ > 0) buf_push_c(out, ',');
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", cands[i].proj, cands[i].sid, cands[i].fname); bool c1 = false; buf_push_c(out, '{');
            buf_jkv(out, &c1, "id", id); buf_jkv(out, &c1, "proj", cands[i].proj); buf_jkv(out, &c1, "fileName", cands[i].fname); buf_jkv(out, &c1, "fileRel", pb.data); buf_jkv(out, &c1, "cwd", cwd);
            buf_printf(out, ",\"mtimeMs\":%llu,\"size\":%llu}", (unsigned long long)cands[i].mtime_ms, (unsigned long long)cands[i].size);
        }
        free(cands[i].proj); free(cands[i].sid); free(cands[i].fname); free(cands[i].full);
    }
    free(cands); buf_free(&pb);
    Json *titles = read_json_obj(&a, bp.session_titles, 4 * 1024 * 1024);
    buf_puts(out, "],\"titles\":"); if (titles) json_write(out, titles); else buf_puts(out, "{}");
    buf_push_c(out, '}'); arena_free(&a);
}

static int handle_pull(const char *body, size_t blen, Buf *out_bin) {
    Arena a; arena_init(&a, 4096); char err[64];
    Json *req = json_parse(&a, body, blen, err, sizeof(err)), *files = req ? json_get(req, "files") : NULL;
    if (!files || files->kind != J_ARR) { arena_free(&a); return -1; }
    char root[PATH_MAX]; sessions_root(root, sizeof(root));
    Buf fdata, full; buf_init(&fdata); buf_init(&full);
    for (size_t i = 0; i < files->u.arr.len; i++) {
        Json *it = files->u.arr.items[i]; char proj[260], sid[80], fname[64]; struct stat st;
        if (!it || it->kind != J_STR || !safe_rel_parts(it->u.str.s, proj, sid, fname)) continue;
        buf_clear(&full); buf_printf(&full, "%s/%s/%s/%s", root, proj, sid, fname);
        if (stat(full.data, &st) != 0 || read_file_buf(full.data, 64 * 1024 * 1024, &fdata) != 0) continue;
        uint32_t rl = (uint32_t)strlen(it->u.str.s); uint64_t fl = fdata.len, ms = stat_mtime_ms(&st);
        unsigned char h[20] = {(unsigned char)rl, (unsigned char)(rl >> 8), (unsigned char)(rl >> 16), (unsigned char)(rl >> 24)};
        buf_push(out_bin, h, 4); buf_push(out_bin, it->u.str.s, rl);
        for (int k = 0; k < 8; k++) { h[k] = (unsigned char)(fl >> (k * 8)); h[8 + k] = (unsigned char)(ms >> (k * 8)); }
        buf_push(out_bin, h, 16); buf_push(out_bin, fdata.data, fdata.len); buf_clear(&fdata);
    }
    buf_free(&fdata); buf_free(&full); arena_free(&a); return 0;
}

static int handle_push(const char *body, size_t blen, Buf *out_json) {
    Arena a; arena_init(&a, 16384); char err[64];
    Json *req = json_parse(&a, body, blen, err, sizeof(err)), *entries = req ? json_get(req, "entries") : NULL;
    if (!entries || entries->kind != J_ARR) { arena_free(&a); return -1; }
    char root[PATH_MAX]; sessions_root(root, sizeof(root));
    size_t pushed = 0, merged = 0; Buf raw, ddir, dfile; buf_init(&raw); buf_init(&ddir); buf_init(&dfile);
    for (size_t i = 0; i < entries->u.arr.len; i++) {
        Json *ent = entries->u.arr.items[i]; const char *rel = json_str(ent, "fileRel", ""), *cwd = json_str(ent, "cwd", "");
        const Json *b64j = json_get(ent, "dataB64"); char proj[260], sid[80], fname[64], dp[260];
        if (!safe_rel_parts(rel, proj, sid, fname) || !b64j || b64j->kind != J_STR) continue;
        buf_clear(&raw); if (!b64_decode(b64j->u.str.s, b64j->u.str.len, &raw)) continue;
        if (*cwd) session_project_key(cwd, dp, sizeof(dp)); else snprintf(dp, sizeof(dp), "%s", proj);
        buf_clear(&ddir); buf_printf(&ddir, "%s/%s/%s", root, dp, sid);
        buf_clear(&dfile); buf_printf(&dfile, "%s/%s", ddir.data, fname);
        if (ensure_dir_p(ddir.data, 0700) != 0 || write_atomic(dfile.data, raw.data, raw.len, 0600) != 0) continue;
        if (*cwd) (void)session_reanchor_cwd(dfile.data, cwd, NULL);
        uint64_t ms = (uint64_t)json_i64(ent, "mtimeMs", 0); if (ms > 0) (void)set_file_mtime_ms(dfile.data, ms);
        pushed++;
    }
    buf_free(&raw); buf_free(&ddir); buf_free(&dfile);
    Json *titles = json_get(req, "titles");
    if (titles && titles->kind == J_OBJ) {
        BsPaths bp; bs_paths_get(&bp); Json *ex = read_json_obj(&a, bp.session_titles, 4 * 1024 * 1024);
        for (size_t i = 0; i < titles->u.obj.len; i++) {
            const char *sid = titles->u.obj.items[i].key; Json *tv = titles->u.obj.items[i].val;
            if (sid && tv && tv->kind == J_STR && tv->u.str.len && !(ex && json_get(ex, sid)) && !session_rename(sid, tv->u.str.s)) merged++;
        }
    }
    buf_printf(out_json, "{\"pushed\":%zu,\"titlesMerged\":%zu}", pushed, merged); arena_free(&a); return 0;
}

static void handle_import(const char *body, size_t blen, Buf *out) {
    Arena a; arena_init(&a, 8192); char err[64];
    Json *req = (blen > 0) ? json_parse(&a, body, blen, err, sizeof(err)) : NULL;
    bool with_keys = req ? json_bool(req, "withKeys", false) : false;
    refresh_live_servers(false); BsConfig cfg; config_init_defaults(&cfg); (void)config_load(&cfg, NULL, false);
    buf_puts(out, "{\"providers\":{");
    for (size_t i = 0, np = 0; i < cfg.n_providers; i++) {
        const ProviderConfig *pc = &cfg.providers[i]; if (pc->has_tunnel) continue;
        if (np++ > 0) buf_push_c(out, ',');
        buf_jstr(out, pc->name); buf_push_c(out, ':');
        Json *pv = pc->raw_json ? json_parse(&a, pc->raw_json, strlen(pc->raw_json), err, sizeof(err)) : NULL;
        if (pv && pv->kind == J_OBJ) {
            Json *ho = json_get(pv, "headers");
            if (ho && ho->kind == J_OBJ) for (size_t h = 0; h < ho->u.obj.len; h++) ho->u.obj.items[h].val = json_new_str(&a, "••••");
            json_write(out, pv);
        } else {
            bool c1 = false; buf_push_c(out, '{'); if (pc->base_url) buf_jkv(out, &c1, "baseURL", pc->base_url);
            buf_printf(out, "%s\"models\":[", c1 ? "," : ""); c1 = true;
            for (size_t m = 0; m < pc->n_models; m++) { if (m > 0) buf_push_c(out, ','); buf_jstr(out, pc->models[m]); }
            buf_push_c(out, ']');
            if (pc->preset) buf_jkv(out, &c1, "preset", pc->preset);
            if (pc->key_env) buf_jkv(out, &c1, "keyEnv", pc->key_env);
            if (pc->api) buf_jkv(out, &c1, "api", pc->api);
            if (pc->no_key) buf_puts(out, ",\"noKey\":true");
            if (pc->n_headers > 0) { buf_puts(out, ",\"headers\":{"); for (size_t h = 0; h < pc->n_headers; h++) { if (h > 0) buf_push_c(out, ','); buf_jstr(out, pc->headers[h].name); buf_puts(out, ":\"••••\""); } buf_push_c(out, '}'); }
            buf_push_c(out, '}');
        }
    }
    buf_puts(out, "},\"openrouterModels\":[");
    for (size_t i = 0; i < cfg.n_openrouter_models; i++) { if (i > 0) buf_push_c(out, ','); buf_jstr(out, cfg.openrouter_models[i]); }
    buf_puts(out, "],\"keys\":{");
    if (with_keys) {
        BsPaths bp; bs_paths_get(&bp); Json *ko = read_json_obj(&a, bp.keys_file, 1024 * 1024); bool ck = false;
        if (ko) for (size_t i = 0; i < ko->u.obj.len; i++) if (ko->u.obj.items[i].val && ko->u.obj.items[i].val->kind == J_STR) buf_jkv(out, &ck, ko->u.obj.items[i].key, ko->u.obj.items[i].val->u.str.s);
        for (size_t i = 0; i <= cfg.n_providers; i++) {
            const char *pn = (i == cfg.n_providers) ? "openrouter" : cfg.providers[i].name; if (ko && json_get(ko, pn)) continue;
            char *pk = get_api_key(&cfg, pn); if (pk) { buf_jkv(out, &ck, pn, pk); free(pk); }
        }
    }
    buf_puts(out, "},\"servers\":"); append_servers_json(out); buf_push_c(out, '}'); config_free(&cfg); arena_free(&a);
}

/* ---------- HTTP Connection State Machine & Poll Loop ---------- */

static void queue_resp(Conn *c, int code, const char *reason, const char *ctype, const void *body, size_t blen, bool close_c) {
    buf_printf(&c->out_buf, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n",
               code, reason, ctype, blen, close_c ? "close" : "keep-alive");
    if (blen > 0) buf_push(&c->out_buf, body, blen);
    c->st = ST_WRITE_RESP; c->close_after_write = close_c;
}
static void queue_err(Conn *c, int code, const char *reason, const char *msg, bool close_c) {
    Buf b; buf_init(&b); buf_puts(&b, "{\"error\":"); buf_jstr(&b, msg); buf_push_c(&b, '}');
    queue_resp(c, code, reason, "application/json", b.data, b.len, close_c); buf_free(&b);
}
static void conn_close_slot(Conn *c) {
    if (c->up_fd >= 0) { close(c->up_fd); c->up_fd = -1; }
    if (c->tls) { bs_tls_free(c->tls); c->tls = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
    buf_free(&c->in_buf); buf_free(&c->out_buf); buf_free(&c->up_out); c->st = ST_FREE;
}
static void consume_buf(Buf *b, size_t n) {
    if (n >= b->len) { b->len = 0; if (b->data) b->data[0] = '\0'; if (b->cap > 65536) { buf_free(b); buf_init(b); } return; }
    memmove(b->data, b->data + n, b->len - n); b->len -= n; b->data[b->len] = '\0';
}

static void start_proxy(Conn *c, const char *method, const char *target, const char *hdrs, size_t hlen, size_t boff, uint64_t cl) {
    const char *rest = target + 10, *q = strchr(rest, '?'), *sl = strchr(rest, '/');
    size_t plen = sl && (!q || sl < q) ? (size_t)(sl - rest) : q ? (size_t)(q - rest) : strlen(rest);
    char pb[8] = {0}, *pe = NULL; if (!plen || plen > 5) { queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    memcpy(pb, rest, plen); long pv = strtol(pb, &pe, 10);
    if (!pe || *pe || pv <= 0 || pv > 65535) { queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    uint16_t port = (uint16_t)pv; refresh_live_servers(false);
    bool ok = false; for (size_t i = 0; i < g_n_allowed; i++) if (g_allowed[i] == port) ok = true;
    if (!ok) { char msg[96]; snprintf(msg, sizeof(msg), "port %u is not an allowlisted local model server", (unsigned)port); queue_err(c, 403, "Forbidden", msg, true); return; }
    int rc = 0, ufd = connect_loopback_nb(port, &rc);
    if (ufd < 0) { queue_err(c, 502, "Bad Gateway", "upstream connect failed", true); return; }

    const char *up_path = (sl && (!q || sl < q)) ? sl : "/";
    buf_clear(&c->up_out);
    buf_printf(&c->up_out, "%s %s%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n",
               method, up_path, (!(sl && (!q || sl < q)) && q) ? q : "", (unsigned)port);
    const char *p = hdrs, *end = hdrs + hlen, *eol = memchr(p, '\n', (size_t)(end - p));
    for (p = eol ? eol + 1 : end; p < end; p = eol ? eol + 1 : end) {
        eol = memchr(p, '\n', (size_t)(end - p)); size_t ll = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (!ll || !strncasecmp(p, "authorization:", 14) || !strncasecmp(p, "host:", 5) || !strncasecmp(p, "connection:", 11)) continue;
        buf_push(&c->up_out, p, ll); buf_puts(&c->up_out, "\r\n");
    }
    buf_puts(&c->up_out, "\r\n");
    size_t avail = c->in_buf.len - boff, take = (avail > cl) ? (size_t)cl : avail;
    if (take > 0) buf_push(&c->up_out, c->in_buf.data + boff, take);
    consume_buf(&c->in_buf, boff + take);
    c->req_body_rem = cl - take; c->up_fd = ufd; c->up_eof = false; c->st = (rc == 0) ? ST_PROXY_STREAM : ST_PROXY_CONN;
}

static void try_dispatch(Conn *c, const char *token, const char *fp, uint64_t start_ms) {
    if (c->st != ST_READ_REQ || !c->in_buf.len) return;
    size_t hend = SIZE_MAX, sep = 0;
    for (size_t i = 0; i + 1 < c->in_buf.len; i++) {
        if (i + 3 < c->in_buf.len && !memcmp(c->in_buf.data + i, "\r\n\r\n", 4)) { hend = i; sep = 4; break; }
        if (!memcmp(c->in_buf.data + i, "\n\n", 2)) { hend = i; sep = 2; break; }
    }
    if (hend == SIZE_MAX) { if (c->in_buf.len > 65536) queue_err(c, 431, "Request Header Fields Too Large", "headers too large", true); return; }
    const char *blk = c->in_buf.data, *eol = memchr(blk, '\n', hend);
    size_t rll = eol ? (size_t)(eol - blk) : hend; if (rll > 0 && blk[rll - 1] == '\r') rll--;
    const char *sp1 = memchr(blk, ' ', rll), *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(blk + rll - (sp1 + 1))) : NULL;
    if (!sp1 || !sp2) { queue_err(c, 400, "Bad Request", "bad request line", true); return; }
    char method[16] = {0}, target[4096] = {0}; size_t ml = (size_t)(sp1 - blk), tl = (size_t)(sp2 - (sp1 + 1));
    if (ml >= sizeof(method) || tl >= sizeof(target)) { queue_err(c, 400, "Bad Request", "line too long", true); return; }
    memcpy(method, blk, ml); memcpy(target, sp1 + 1, tl);

    bool authed = false, want_close = (rll >= 8 && !strncmp(sp2 + 1, "HTTP/1.0", 8)); uint64_t cl = 0;
    for (const char *p = eol ? eol + 1 : blk + hend; p < blk + hend; p = eol ? eol + 1 : blk + hend) {
        eol = memchr(p, '\n', (size_t)(blk + hend - p));
        size_t ll = eol ? (size_t)(eol - p) : (size_t)(blk + hend - p); if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll > 14 && !strncasecmp(p, "authorization:", 14)) {
            const char *v = p + 14; size_t vl = ll - 14; while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
            if (vl > 7 && !strncmp(v, "Bearer ", 7)) {
                char tok[128] = {0}; size_t kl = vl - 7; while (kl > 0 && (v[7 + kl - 1] == ' ' || v[7 + kl - 1] == '\t')) kl--;
                if (kl < sizeof(tok)) { memcpy(tok, v + 7, kl); authed = ct_eq(tok, token); }
            }
        } else if (ll > 15 && !strncasecmp(p, "content-length:", 15)) cl = (uint64_t)strtoull(p + 15, NULL, 10);
        else if (ll > 11 && !strncasecmp(p, "connection:", 11)) {
            char cb[64] = {0}; size_t cn = (ll - 11 < 63) ? (ll - 11) : 63; memcpy(cb, p + 11, cn);
            if (strcasestr(cb, "close")) want_close = true; else if (strcasestr(cb, "keep-alive")) want_close = false;
        }
    }
    if (!authed) { queue_err(c, 401, "Unauthorized", "unauthorized", true); return; }
    if (cl > PEERD_MAX_BODY) { queue_err(c, 413, "Payload Too Large", "body too large", true); return; }
    if (!strncmp(target, "/v1/proxy/", 10)) { start_proxy(c, method, target, blk, hend, hend + sep, cl); return; }
    if (c->in_buf.len < hend + sep + cl) return;

    char path[1024] = {0}; const char *q = strchr(target, '?'), *body = c->in_buf.data + hend + sep;
    size_t plen = q ? (size_t)(q - target) : strlen(target); if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, target, plen);
    Buf resp; buf_init(&resp);
    if (!strcmp(path, "/v1/status") && !strcmp(method, "GET")) {
        refresh_live_servers(false); struct utsname un = {0}; (void)uname(&un); BsPaths bp; bs_paths_get(&bp); bool c1 = true;
        buf_puts(&resp, "{\"ok\":true"); buf_jkv(&resp, &c1, "os",
#if defined(__APPLE__)
            "macos"
#else
            "linux"
#endif
        ); buf_jkv(&resp, &c1, "arch", un.machine[0] ? un.machine : "unknown");
        buf_jkv(&resp, &c1, "version", BS_VERSION); buf_jkv(&resp, &c1, "home", bp.home); buf_jkv(&resp, &c1, "fingerprint", fp);
        buf_printf(&resp, ",\"uptimeSec\":%llu,\"servers\":", (unsigned long long)((now_ms() - start_ms) / 1000ULL));
        append_servers_json(&resp); buf_push_c(&resp, '}'); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close);
    } else if (!strcmp(path, "/v1/sessions/inventory") && !strcmp(method, "POST")) { handle_inventory(body, (size_t)cl, &resp); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); }
    else if (!strcmp(path, "/v1/sessions/pull") && !strcmp(method, "POST")) { if (!handle_pull(body, (size_t)cl, &resp)) queue_resp(c, 200, "OK", "application/octet-stream", resp.data, resp.len, want_close); else queue_err(c, 400, "Bad Request", "missing files array", want_close); }
    else if (!strcmp(path, "/v1/sessions/push") && !strcmp(method, "POST")) { if (!handle_push(body, (size_t)cl, &resp)) queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); else queue_err(c, 400, "Bad Request", "missing entries array", want_close); }
    else if (!strcmp(path, "/v1/import") && !strcmp(method, "POST")) { handle_import(body, (size_t)cl, &resp); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); }
    else queue_err(c, 404, "Not Found", "not found", want_close);
    buf_free(&resp); consume_buf(&c->in_buf, hend + sep + (size_t)cl);
}

static int bind_listen_addr(const char *bind_addr, Buf *out_disp) {
    const char *spec = (bind_addr && *bind_addr) ? bind_addr : "0.0.0.0:7473", *col = strrchr(spec, ':');
    char host[128] = "0.0.0.0", port_s[16] = "7473", abuf[64] = "0.0.0.0", pbuf[16] = "7473";
    if (spec[0] == '[') {
        const char *rb = strchr(spec, ']'); if (!rb || rb[1] != ':' || (size_t)(rb - spec - 1) >= sizeof(host)) return -1;
        memcpy(host, spec + 1, (size_t)(rb - spec - 1)); host[rb - spec - 1] = '\0'; snprintf(port_s, sizeof(port_s), "%s", rb + 2);
    } else if (col) {
        size_t hl = (size_t)(col - spec); if (hl >= sizeof(host)) return -1;
        if (hl > 0) { memcpy(host, spec, hl); host[hl] = '\0'; }
        snprintf(port_s, sizeof(port_s), "%s", col + 1);
    } else snprintf(port_s, sizeof(port_s), "%s", spec);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE}, *res = NULL;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return -1;
    int lfd = -1, one = 1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) && !bind(fd, rp->ai_addr, rp->ai_addrlen) && !listen(fd, 64) && !set_nb_cloexec(fd)) { lfd = fd; break; }
        if (fd >= 0) close(fd);
    }
    freeaddrinfo(res); if (lfd < 0) return -1;
    struct sockaddr_storage ss; socklen_t sl = sizeof(ss);
    if (!getsockname(lfd, (struct sockaddr *)&ss, &sl) && !getnameinfo((struct sockaddr *)&ss, sl, abuf, sizeof(abuf), pbuf, sizeof(pbuf), NI_NUMERICHOST | NI_NUMERICSERV)) buf_printf(out_disp, "%s:%s", abuf, pbuf);
    else buf_printf(out_disp, "%s:%s", host, port_s);
    return lfd;
}

static void step_conn_io(Conn *c, bool is_up, short rev, const char *tok, const char *fp, uint64_t start_ms, char *scratch) {
    if (!is_up) {
        if (rev & (POLLERR | POLLNVAL)) { conn_close_slot(c); return; }
        bool just_accepted = false;
        if (c->st == ST_TLS_ACCEPT) {
            if (rev & POLLHUP) { conn_close_slot(c); return; }
            int step = bs_tls_accept_step(c->tls);
            if (step < 0) { conn_close_slot(c); return; }
            if (step == 0) {
                if (now_ms() >= c->tls_dl) conn_close_slot(c);
                return;
            }
            c->st = ST_READ_REQ;
            just_accepted = true;
        }
        bool want_read = (c->st == ST_READ_REQ) || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536);
        if ((rev & POLLIN) || just_accepted || (want_read && bs_tls_pending(c->tls) > 0)) {
            ssize_t n = bs_tls_read(c->tls, scratch, PEERD_IO_BUF, 0);
            if (n > 0) {
                if (c->st == ST_READ_REQ) { buf_push(&c->in_buf, scratch, (size_t)n); try_dispatch(c, tok, fp, start_ms); }
                else if (c->st == ST_PROXY_STREAM) { size_t tk = ((uint64_t)n > c->req_body_rem) ? (size_t)c->req_body_rem : (size_t)n; buf_push(&c->up_out, scratch, tk); c->req_body_rem -= tk; }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                conn_close_slot(c); return;
            }
        } else if (rev & POLLHUP) { conn_close_slot(c); return; }
        if (c->st != ST_FREE && (rev & POLLOUT) && c->out_buf.len > 0) {
            size_t ch = (c->out_buf.len > PEERD_IO_BUF) ? PEERD_IO_BUF : c->out_buf.len;
            if (bs_tls_write(c->tls, c->out_buf.data, ch, 2000) < 0) { conn_close_slot(c); return; }
            consume_buf(&c->out_buf, ch);
            if (!c->out_buf.len) {
                if (c->st == ST_WRITE_RESP) { if (c->close_after_write) conn_close_slot(c); else { c->st = ST_READ_REQ; try_dispatch(c, tok, fp, start_ms); } }
                else if (c->st == ST_PROXY_STREAM && c->up_eof) conn_close_slot(c);
            }
        }
        return;
    }
    if (rev & POLLOUT) {
        if (c->st == ST_PROXY_CONN) {
            int err = 0; socklen_t el = sizeof(err);
            if (getsockopt(c->up_fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) { close(c->up_fd); c->up_fd = -1; queue_err(c, 502, "Bad Gateway", "upstream unreachable", true); return; }
            c->st = ST_PROXY_STREAM;
        }
        if (c->st == ST_PROXY_STREAM && c->up_out.len > 0) {
            size_t ch = (c->up_out.len > PEERD_IO_BUF) ? PEERD_IO_BUF : c->up_out.len;
            ssize_t wn = send(c->up_fd, c->up_out.data, ch, 0);
            if (wn > 0) consume_buf(&c->up_out, (size_t)wn); else if (wn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { close(c->up_fd); c->up_fd = -1; c->up_eof = true; }
        }
    }
    if (c->up_fd >= 0 && (rev & (POLLIN | POLLHUP | POLLERR))) {
        ssize_t rn = recv(c->up_fd, scratch, PEERD_IO_BUF, 0);
        if (rn > 0) buf_push(&c->out_buf, scratch, (size_t)rn);
        else if (!rn || (errno != EAGAIN && errno != EWOULDBLOCK)) { close(c->up_fd); c->up_fd = -1; c->up_eof = true; if (!c->out_buf.len) conn_close_slot(c); }
    }
}

int peerd_run(const char *bind_addr) {
    signal(SIGPIPE, SIG_IGN); signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    char tok[65], fp[65]; Buf cert, key, disp; buf_init(&cert); buf_init(&key); buf_init(&disp);
    if (ensure_server_creds(tok, fp, &cert, &key)) { buf_free(&cert); buf_free(&key); buf_free(&disp); fprintf(stderr, "%s peerd: credential setup failed\n", BS_COMMAND); return 1; }
    BsTlsCtx *tls_ctx = bs_tls_server_ctx_new(cert.data, key.data); buf_free(&cert); buf_free(&key);
    int lfd = tls_ctx ? bind_listen_addr(bind_addr, &disp) : -1;
    if (!tls_ctx || lfd < 0) { if (tls_ctx) bs_tls_server_ctx_free(tls_ctx); buf_free(&disp); fprintf(stderr, "%s peerd: startup failed\n", BS_COMMAND); return 1; }
    uint64_t start_ms = now_ms(); refresh_live_servers(true);
    fprintf(stderr, "%s peerd v%s listening on https://%s · fingerprint %s\n", BS_COMMAND, BS_VERSION, disp.data, fp); buf_free(&disp);
    Conn conns[PEERD_MAX_CONNS] = {0}; for (int i = 0; i < PEERD_MAX_CONNS; i++) { conns[i].fd = -1; conns[i].up_fd = -1; }
    char scratch[PEERD_IO_BUF];
    while (!g_stop) {
        struct pollfd pfds[1 + PEERD_MAX_CONNS * 2]; int midx[1 + PEERD_MAX_CONNS * 2], is_up[1 + PEERD_MAX_CONNS * 2], poll_to = 500;
        nfds_t nf = 0; pfds[nf] = (struct pollfd){lfd, POLLIN, 0}; midx[nf] = -1; is_up[nf++] = 0;
        for (int i = 0; i < PEERD_MAX_CONNS; i++) {
            Conn *c = &conns[i]; if (c->st == ST_FREE) continue;
            short ev = 0;
            if (c->st == ST_TLS_ACCEPT) {
                ev = POLLIN;
            } else {
                if (c->out_buf.len) ev |= POLLOUT;
                if ((c->st == ST_READ_REQ) || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536)) { ev |= POLLIN; if (bs_tls_pending(c->tls) > 0) poll_to = 0; }
            }
            pfds[nf] = (struct pollfd){c->fd, ev, 0}; midx[nf] = i; is_up[nf++] = 0;
            if (c->up_fd >= 0) {
                short uev = (c->st == ST_PROXY_CONN || c->up_out.len > 0) ? POLLOUT : 0;
                if (c->st == ST_PROXY_STREAM && !c->up_eof && c->out_buf.len < 65536) uev |= POLLIN;
                pfds[nf] = (struct pollfd){c->up_fd, uev, 0}; midx[nf] = i; is_up[nf++] = 1;
            }
        }
        if (poll(pfds, nf, poll_to) < 0) { if (errno == EINTR) continue; break; }
        if (pfds[0].revents & POLLIN) for (int cfd; (cfd = accept(lfd, NULL, NULL)) >= 0;) {
            int slot = -1, one = 1; for (int i = 0; i < PEERD_MAX_CONNS; i++) if (conns[i].st == ST_FREE) { slot = i; break; }
            if (slot < 0) { close(cfd); continue; }
            (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            BsTlsConn *tls = bs_tls_server_conn_new(tls_ctx, cfd); if (!tls) { close(cfd); continue; }
            conns[slot] = (Conn){cfd, -1, tls, ST_TLS_ACCEPT, {0}, {0}, {0}, 0, false, false, now_ms() + 5000};
            buf_init(&conns[slot].in_buf); buf_init(&conns[slot].out_buf); buf_init(&conns[slot].up_out);
        }
        for (nfds_t j = 1; j < nf; j++) if (conns[midx[j]].st != ST_FREE) step_conn_io(&conns[midx[j]], is_up[j] != 0, pfds[j].revents, tok, fp, start_ms, scratch);
    }
    for (int i = 0; i < PEERD_MAX_CONNS; i++) conn_close_slot(&conns[i]);
    close(lfd); bs_tls_server_ctx_free(tls_ctx); free_live_servers();
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) { free(g_hcache[i].path); free(g_hcache[i].cwd); }
    return 0;
}
